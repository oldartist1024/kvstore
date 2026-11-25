/*
 * 文件职责：KV 服务的业务入口与文本协议分发层。
 *
 * 主流程：main -> 初始化四种 KV 引擎 -> 启动选定的网络模型；
 * 网络层收到字节后调用 kvs_protocol；kvs_protocol 分词并识别命令；
 * kvs_filter_protocol 再把命令分发给数组、红黑树、哈希表或跳表引擎。
 *
 * 命令前缀约定：SET/GET/... 操作数组，RSET/RGET/... 操作红黑树，
 * HSET/HGET/... 操作哈希表，SSET/SGET/... 操作跳表。四套引擎分别保存数据，不是同一份数据的三种索引。
 */

#include <errno.h>

#include "kvstore.h"
#include "kvs_log_parse.h"
#include "kvs_persistence.h"


#if ENABLE_ARRAY
extern kvs_array_t global_array;
#endif

#if ENABLE_RBTREE
extern kvs_rbtree_t global_rbtree;
#endif

#if ENABLE_HASH
extern kvs_hash_t global_hash;
#endif

#if ENABLE_SKIPTABLE
extern kvs_skiptable_t global_skiptable;

static kvs_persistence_t skiptable_log = {.fd = -1};

// 写命令已经更新内存。日志失败时终止进程，避免接收后续请求或回复 OK。
static void append_log_or_exit(kvs_persistence_t *log, const char *command,
                               const char *key, const char *value) {
	if (kvs_persistence_append_if_enabled(log, command, key, value) < 0) {
		perror("Failed to append command log");
		exit(EXIT_FAILURE);
	}
}
#endif

/* 当前只是统一封装 libc 分配器；它没有预分配内存块、空闲链表或对象复用机制。 */
void *kvs_malloc(size_t size) {
	return malloc(size);
}

void kvs_free(void *ptr) {
	return free(ptr);
}


/* 命令字符串数组的下标与下面 KVS_CMD_* 枚举值一一对应。 */
const char *command[] = {
	"SET", "GET", "DEL", "MOD", "EXIST",
	"RSET", "RGET", "RDEL", "RMOD", "REXIST",
	"HSET", "HGET", "HDEL", "HMOD", "HEXIST",
	"SSET", "SGET", "SDEL", "SMOD", "SEXIST",
};

enum {
	KVS_CMD_START = 0,
	// array
	KVS_CMD_SET = KVS_CMD_START,
	KVS_CMD_GET,
	KVS_CMD_DEL,
	KVS_CMD_MOD,
	KVS_CMD_EXIST,
	// rbtree
	KVS_CMD_RSET,
	KVS_CMD_RGET,
	KVS_CMD_RDEL,
	KVS_CMD_RMOD,
	KVS_CMD_REXIST,
	// hash
	KVS_CMD_HSET,
	KVS_CMD_HGET,
	KVS_CMD_HDEL,
	KVS_CMD_HMOD,
	KVS_CMD_HEXIST,
	// skiptable
	KVS_CMD_SSET,
	KVS_CMD_SGET,
	KVS_CMD_SDEL,
	KVS_CMD_SMOD,
	KVS_CMD_SEXIST,

	KVS_CMD_COUNT,
};



/* 预留的响应字符串表，目前没有被实际分发逻辑使用。 */
const char *response[] = {

};


/*
 * 将一条命令按空格切成 token，并把 token 指针写入 tokens。
 * 例如 "SET name King" -> ["SET", "name", "King"]。
 * strtok 会直接改写 msg 中的空格为 '\0'；它不是可重入接口，且这里没有检查 token 数组容量。
 */
int kvs_split_token(char *msg, char *tokens[]) {

	if (msg == NULL || tokens == NULL) return -1;

	int idx = 0;
	char *token = strtok(msg, " ");
	
	while (token != NULL) {
		//printf("idx: %d, %s\n", idx, token);
		
		tokens[idx ++] = token;
		token = strtok(NULL, " ");
	}

	return idx;
}


// SET Key Value
// tokens[0] : SET
// tokens[1] : Key
// tokens[2] : Value

/*
 * 根据 tokens[0] 找到命令编号，再调用对应引擎的 set/get/del/mod/exist。
 * ret 的约定由各引擎函数决定，随后统一转换为 OK、EXIST、NO EXIST 或 ERROR 文本响应。
 * 注意：当前没有充分校验 count；例如 GET 缺少 key 时，tokens[1] 可能为空。
 */
int kvs_filter_protocol(char **tokens, int count, char *response) {

	if (tokens[0] == NULL || count == 0 || response == NULL) return -1;

	int cmd = KVS_CMD_START;
	for (cmd = KVS_CMD_START;cmd < KVS_CMD_COUNT;cmd ++) {
		if (strcmp(tokens[0], command[cmd]) == 0) {
			break;
		} 
	}

	int length = 0;
	int ret = 0;
	char *key = tokens[1];
	char *value = tokens[2];

	/* 命令编号按引擎分段，分支中只做业务分发和响应格式化。 */
	switch(cmd) {
#if ENABLE_ARRAY
	case KVS_CMD_SET:
		ret = kvs_array_set(&global_array ,key, value);
		if (ret < 0) {
			length = sprintf(response, "ERROR\r\n");
		} else if (ret == 0) {
			length = sprintf(response, "OK\r\n");
		} else {
			length = sprintf(response, "EXIST\r\n");
		} 
		
		break;
	case KVS_CMD_GET: {
		char *result = kvs_array_get(&global_array, key);
		if (result == NULL) {
			length = sprintf(response, "NO EXIST\r\n");
		} else {
			length = sprintf(response, "%s\r\n", result);
		}
		break;
	}
	case KVS_CMD_DEL:
		ret = kvs_array_del(&global_array ,key);
		if (ret < 0) {
			length = sprintf(response, "ERROR\r\n");
 		} else if (ret == 0) {
			length = sprintf(response, "OK\r\n");
		} else {
			length = sprintf(response, "NO EXIST\r\n");
		}
		break;
	case KVS_CMD_MOD:
		ret = kvs_array_mod(&global_array ,key, value);
		if (ret < 0) {
			length = sprintf(response, "ERROR\r\n");
 		} else if (ret == 0) {
			length = sprintf(response, "OK\r\n");
		} else {
			length = sprintf(response, "NO EXIST\r\n");
		}
		break;
	case KVS_CMD_EXIST:
		ret = kvs_array_exist(&global_array ,key);
		if (ret == 0) {
			length = sprintf(response, "EXIST\r\n");
		} else {
			length = sprintf(response, "NO EXIST\r\n");
		}
		break;
#endif
	// rbtree
#if ENABLE_RBTREE
	case KVS_CMD_RSET:
		ret = kvs_rbtree_set(&global_rbtree ,key, value);
		if (ret < 0) {
			length = sprintf(response, "ERROR\r\n");
		} else if (ret == 0) {
			length = sprintf(response, "OK\r\n");
		} else {
			length = sprintf(response, "EXIST\r\n");
		} 
		
		break;
	case KVS_CMD_RGET: {
		char *result = kvs_rbtree_get(&global_rbtree, key);
		if (result == NULL) {
			length = sprintf(response, "NO EXIST\r\n");
		} else {
			length = sprintf(response, "%s\r\n", result);
		}
		break;
	}
	case KVS_CMD_RDEL:
		ret = kvs_rbtree_del(&global_rbtree ,key);
		if (ret < 0) {
			length = sprintf(response, "ERROR\r\n");
 		} else if (ret == 0) {
			length = sprintf(response, "OK\r\n");
		} else {
			length = sprintf(response, "NO EXIST\r\n");
		}
		break;
	case KVS_CMD_RMOD:
		ret = kvs_rbtree_mod(&global_rbtree ,key, value);
		if (ret < 0) {
			length = sprintf(response, "ERROR\r\n");
 		} else if (ret == 0) {
			length = sprintf(response, "OK\r\n");
		} else {
			length = sprintf(response, "NO EXIST\r\n");
		}
		break;
	case KVS_CMD_REXIST:
		ret = kvs_rbtree_exist(&global_rbtree ,key);
		if (ret == 0) {
			length = sprintf(response, "EXIST\r\n");
		} else {
			length = sprintf(response, "NO EXIST\r\n");
		}
		break;
#endif
//skiptable
#if ENABLE_SKIPTABLE
	case KVS_CMD_SSET:
		ret = kvs_skiptable_set(&global_skiptable ,key, value);
		if (ret < 0) {
			length = sprintf(response, "ERROR\r\n");
		} else if (ret == 0) {
			append_log_or_exit(&skiptable_log, command[KVS_CMD_SSET], key, value);
			length = sprintf(response, "OK\r\n");
		} else {
			length = sprintf(response, "EXIST\r\n");
		}

		break;
	case KVS_CMD_SGET: {
		char *result = kvs_skiptable_get(&global_skiptable, key);
		if (result == NULL) {
			length = sprintf(response, "NO EXIST\r\n");
		} else {
			length = sprintf(response, "%s\r\n", result);
		}
		break;
	}
	case KVS_CMD_SDEL:
		ret = kvs_skiptable_del(&global_skiptable ,key);
		if (ret < 0) {
			length = sprintf(response, "ERROR\r\n");
		} else if (ret == 0) {
			append_log_or_exit(&skiptable_log, command[KVS_CMD_SDEL], key, NULL);
			length = sprintf(response, "OK\r\n");
		} else {
			length = sprintf(response, "NO EXIST\r\n");
		}
		break;
	case KVS_CMD_SMOD:
		ret = kvs_skiptable_mod(&global_skiptable ,key, value);
		if (ret < 0) {
			length = sprintf(response, "ERROR\r\n");
		} else if (ret == 0) {
			append_log_or_exit(&skiptable_log, command[KVS_CMD_SMOD], key, value);
			length = sprintf(response, "OK\r\n");
		} else {
			length = sprintf(response, "NO EXIST\r\n");
		}
		break;
	case KVS_CMD_SEXIST:
		ret = kvs_skiptable_exist(&global_skiptable ,key);
		if (ret == 0) {
			length = sprintf(response, "EXIST\r\n");
		} else {
			length = sprintf(response, "NO EXIST\r\n");
		}
		break;
#endif

#if ENABLE_HASH
	case KVS_CMD_HSET:
		ret = kvs_hash_set(&global_hash ,key, value);
		if (ret < 0) {
			length = sprintf(response, "ERROR\r\n");
		} else if (ret == 0) {
			length = sprintf(response, "OK\r\n");
		} else {
			length = sprintf(response, "EXIST\r\n");
		} 
		
		break;
	case KVS_CMD_HGET: {
		char *result = kvs_hash_get(&global_hash, key);
		if (result == NULL) {
			length = sprintf(response, "NO EXIST\r\n");
		} else {
			length = sprintf(response, "%s\r\n", result);
		}
		break;
	}
	case KVS_CMD_HDEL:
		ret = kvs_hash_del(&global_hash ,key);
		if (ret < 0) {
			length = sprintf(response, "ERROR\r\n");
 		} else if (ret == 0) {
			length = sprintf(response, "OK\r\n");
		} else {
			length = sprintf(response, "NO EXIST\r\n");
		}
		break;
	case KVS_CMD_HMOD:
		ret = kvs_hash_mod(&global_hash ,key, value);
		if (ret < 0) {
			length = sprintf(response, "ERROR\r\n");
 		} else if (ret == 0) {
			length = sprintf(response, "OK\r\n");
		} else {
			length = sprintf(response, "NO EXIST\r\n");
		}
		break;
	case KVS_CMD_HEXIST:
		ret = kvs_hash_exist(&global_hash ,key);
		if (ret == 0) {
			length = sprintf(response, "EXIST\r\n");
		} else {
			length = sprintf(response, "NO EXIST\r\n");
		}
		break;
#endif
	/* 未识别的命令会触发断言；当前没有返回统一的 UNKNOWN COMMAND 响应。 */
	default: 
		assert(0);
	}

	return length;
}


/*
 * msg: request message
 * length: length of request message
 * response: need to send
 * @return : length of response
 */

/* 网络层调用的统一协议入口：输入原始请求字节，输出响应文本长度。 */
int kvs_protocol(char *msg, int length, char *response) {  //
	
// SET Key Value
// GET Key
// DEL Key
	if (msg == NULL || length <= 0 || response == NULL) return -1;

	//printf("recv %d : %s\n", length, msg);

	char *tokens[KVS_MAX_TOKENS] = {0};

	int count = kvs_split_token(msg, tokens);
	if (count == -1) return -1;

	//memcpy(response, msg, length);

	return kvs_filter_protocol(tokens, count, response);
}


/* 启动网络服务前分别创建四套独立的内存 KV 引擎。 */
int init_kvengine(void) {

#if ENABLE_SKIPTABLE
	if (kvs_skiptable_create(&global_skiptable) != 0) return -1;
#endif

#if ENABLE_ARRAY
	memset(&global_array, 0, sizeof(kvs_array_t));
	kvs_array_create(&global_array);
#endif

#if ENABLE_RBTREE
	memset(&global_rbtree, 0, sizeof(kvs_rbtree_t));
	kvs_rbtree_create(&global_rbtree);
#endif

#if ENABLE_HASH
	memset(&global_hash, 0, sizeof(kvs_hash_t));
	kvs_hash_create(&global_hash);
#endif

	return 0;
}

/* 网络服务退出时释放各引擎资源；当前进程通常在无限事件循环中不会走到这里。 */
void dest_kvengine(void) {
#if ENABLE_ARRAY
	kvs_array_destory(&global_array);
#endif
#if ENABLE_RBTREE
	kvs_rbtree_destory(&global_rbtree);
#endif
#if ENABLE_HASH
	kvs_hash_destory(&global_hash);
#endif
#if ENABLE_SKIPTABLE
	kvs_skiptable_destory(&global_skiptable);
#endif

}



#if ENABLE_SKIPTABLE
// 严格按日志中的原始命令回放。直接调用引擎，避开会追加日志的协议分发路径。
static const char *apply_skiptable_record(const char *name, char *key,
                                          char *value, void *context) {
	kvs_skiptable_t *table = context;
	int result;
	const char *conflict;
	if (strcmp(name, command[KVS_CMD_SSET]) == 0) {
		result = kvs_skiptable_set(table, key, value);
		conflict = "SSET key already exists";
	} else if (strcmp(name, command[KVS_CMD_SMOD]) == 0) {
		result = kvs_skiptable_mod(table, key, value);
		conflict = "SMOD key does not exist";
	} else if (strcmp(name, command[KVS_CMD_SDEL]) == 0) {
		result = kvs_skiptable_del(table, key);
		conflict = "SDEL key does not exist";
	} else {
		return "unsupported skiptable command";
	}

	if (result == 0) return NULL;
	return result > 0 ? conflict : "skiptable operation failed";
}
#endif

/* 初始化引擎并回放可选的跳表日志，全部成功后才开始监听。 */
int main(int argc, char *argv[]) {

	if (argc != 2 && argc != 3) {
		fprintf(stderr, "Usage: %s <port> [skiptable-log]\n", argv[0]);
		return EXIT_FAILURE;
	}

	int port = atoi(argv[1]);

	if (init_kvengine() != 0) {
		fprintf(stderr, "Failed to initialize KV engines\n");
		return -1;
	}
	
	
	if (argc == 3) {
#if ENABLE_SKIPTABLE
		if (kvs_persistence_open(&skiptable_log, argv[2]) < 0) {
			fprintf(stderr, "Failed to open skiptable log '%s': %s\n",
				argv[2], strerror(errno));
			dest_kvengine();
			return EXIT_FAILURE;
		}
		enum kvs_log_result log_result = kvs_log_read_fd(
			skiptable_log.fd, argv[2], apply_skiptable_record, &global_skiptable);
		fflush(stdout);
		if (log_result != KVS_LOG_OK) {
			kvs_persistence_close(&skiptable_log);
			dest_kvengine();
			return EXIT_FAILURE;
		}
#else
		fprintf(stderr, "Skiptable persistence requires ENABLE_SKIPTABLE\n");
		return EXIT_FAILURE;
#endif
	}

#if (NETWORK_SELECT == NETWORK_REACTOR)
	reactor_start(port, kvs_protocol);  //
#elif (NETWORK_SELECT == NETWORK_PROACTOR)
	proactor_start(port, kvs_protocol);
#elif (NETWORK_SELECT == NETWORK_NTYCO)
	ntyco_start(port, kvs_protocol);
#endif

#if ENABLE_SKIPTABLE
	if (skiptable_log.fd >= 0) kvs_persistence_close(&skiptable_log);
#endif
	dest_kvengine();

}


