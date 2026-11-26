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

#endif

// 四个引擎共用的进程级命令日志。fd 为 -1 时，在线写入只更新内存。
static kvs_persistence_t command_log = {.fd = -1};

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



// 用非空命令名查找 command[] 中对应的枚举值，未命中返回 KVS_CMD_COUNT。
// TCP 请求和日志回放使用同一份命令表。
static int find_command(const char *name) {
	for (int cmd = KVS_CMD_START; cmd < KVS_CMD_COUNT; ++cmd) {
		if (strcmp(name, command[cmd]) == 0) return cmd;
	}
	return KVS_CMD_COUNT;
}

// 区分日志回放中的数据冲突、引擎失败和分发校验失败。
enum kvs_write_result {
	KVS_WRITE_OK = 0,
	KVS_WRITE_ALREADY_EXISTS = 1,
	KVS_WRITE_NOT_FOUND = 2,
	KVS_WRITE_FAILED = -1,
	KVS_WRITE_UNSUPPORTED = -2,
	KVS_WRITE_MISSING_VALUE = -3,
	KVS_WRITE_EXTRA_VALUE = -4,
};

// 用已识别的命令编号调用对应引擎。插入和修改须提供 value，删除时传 NULL。
// 返回统一的结果供日志回放诊断使用。
static enum kvs_write_result execute_write_command(int cmd, char *key, char *value) {
#if ENABLE_ARRAY || ENABLE_RBTREE || ENABLE_HASH || ENABLE_SKIPTABLE
	int result;
	enum kvs_write_result conflict;
	switch (cmd) {
#if ENABLE_ARRAY
	case KVS_CMD_SET:
		if (!value) return KVS_WRITE_MISSING_VALUE;
		result = kvs_array_set(&global_array, key, value);
		conflict = KVS_WRITE_ALREADY_EXISTS;
		break;
	case KVS_CMD_MOD:
		if (!value) return KVS_WRITE_MISSING_VALUE;
		result = kvs_array_mod(&global_array, key, value);
		conflict = KVS_WRITE_NOT_FOUND;
		break;
	case KVS_CMD_DEL:
		if (value) return KVS_WRITE_EXTRA_VALUE;
		result = kvs_array_del(&global_array, key);
		conflict = KVS_WRITE_NOT_FOUND;
		break;
#endif
#if ENABLE_RBTREE
	case KVS_CMD_RSET:
		if (!value) return KVS_WRITE_MISSING_VALUE;
		result = kvs_rbtree_set(&global_rbtree, key, value);
		conflict = KVS_WRITE_ALREADY_EXISTS;
		break;
	case KVS_CMD_RMOD:
		if (!value) return KVS_WRITE_MISSING_VALUE;
		result = kvs_rbtree_mod(&global_rbtree, key, value);
		conflict = KVS_WRITE_NOT_FOUND;
		break;
	case KVS_CMD_RDEL:
		if (value) return KVS_WRITE_EXTRA_VALUE;
		result = kvs_rbtree_del(&global_rbtree, key);
		conflict = KVS_WRITE_NOT_FOUND;
		break;
#endif
#if ENABLE_HASH
	case KVS_CMD_HSET:
		if (!value) return KVS_WRITE_MISSING_VALUE;
		result = kvs_hash_set(&global_hash, key, value);
		conflict = KVS_WRITE_ALREADY_EXISTS;
		break;
	case KVS_CMD_HMOD:
		if (!value) return KVS_WRITE_MISSING_VALUE;
		result = kvs_hash_mod(&global_hash, key, value);
		conflict = KVS_WRITE_NOT_FOUND;
		break;
	case KVS_CMD_HDEL:
		if (value) return KVS_WRITE_EXTRA_VALUE;
		result = kvs_hash_del(&global_hash, key);
		// 哈希表的删除接口用 -1 表示未命中，其他负值才是执行失败。
		if (result == -1) return KVS_WRITE_NOT_FOUND;
		conflict = KVS_WRITE_NOT_FOUND;
		break;
#endif
#if ENABLE_SKIPTABLE
	case KVS_CMD_SSET:
		if (!value) return KVS_WRITE_MISSING_VALUE;
		result = kvs_skiptable_set(&global_skiptable, key, value);
		conflict = KVS_WRITE_ALREADY_EXISTS;
		break;
	case KVS_CMD_SMOD:
		if (!value) return KVS_WRITE_MISSING_VALUE;
		result = kvs_skiptable_mod(&global_skiptable, key, value);
		conflict = KVS_WRITE_NOT_FOUND;
		break;
	case KVS_CMD_SDEL:
		if (value) return KVS_WRITE_EXTRA_VALUE;
		result = kvs_skiptable_del(&global_skiptable, key);
		conflict = KVS_WRITE_NOT_FOUND;
		break;
#endif
	default:
		return KVS_WRITE_UNSUPPORTED;
	}
	if (result < 0) return KVS_WRITE_FAILED;
	return result > 0 ? conflict : KVS_WRITE_OK;
#else
	(void)cmd;
	(void)key;
	(void)value;
	return KVS_WRITE_UNSUPPORTED;
#endif
}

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
	//根据命令字符串找到对应的枚举变量
	int cmd = find_command(tokens[0]);

	int length = 0;
	int ret = 0;
	char *key = tokens[1];
	char *value = tokens[2];

	/* 命令编号按引擎分段，分支中只做业务分发和响应格式化。 */
	switch(cmd) {
#if ENABLE_ARRAY
	case KVS_CMD_SET:
		ret = kvs_array_set(&global_array, key, value);
		if (ret < 0) {
			length = sprintf(response, "ERROR\r\n");
		} else if (ret == 0) {
			kvs_persistence_append(&command_log, command[cmd], key, value);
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
		ret = kvs_array_del(&global_array, key);
		if (ret < 0) {
			length = sprintf(response, "ERROR\r\n");
		} else if (ret == 0) {
			kvs_persistence_append(&command_log, command[cmd], key, NULL);
			length = sprintf(response, "OK\r\n");
		} else {
			length = sprintf(response, "NO EXIST\r\n");
		}
		break;
	case KVS_CMD_MOD:
		ret = kvs_array_mod(&global_array, key, value);
		if (ret < 0) {
			length = sprintf(response, "ERROR\r\n");
		} else if (ret == 0) {
			kvs_persistence_append(&command_log, command[cmd], key, value);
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
		ret = kvs_rbtree_set(&global_rbtree, key, value);
		if (ret < 0) {
			length = sprintf(response, "ERROR\r\n");
		} else if (ret == 0) {
			kvs_persistence_append(&command_log, command[cmd], key, value);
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
		ret = kvs_rbtree_del(&global_rbtree, key);
		if (ret < 0) {
			length = sprintf(response, "ERROR\r\n");
		} else if (ret == 0) {
			kvs_persistence_append(&command_log, command[cmd], key, NULL);
			length = sprintf(response, "OK\r\n");
		} else {
			length = sprintf(response, "NO EXIST\r\n");
		}
		break;
	case KVS_CMD_RMOD:
		ret = kvs_rbtree_mod(&global_rbtree, key, value);
		if (ret < 0) {
			length = sprintf(response, "ERROR\r\n");
		} else if (ret == 0) {
			kvs_persistence_append(&command_log, command[cmd], key, value);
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
		ret = kvs_skiptable_set(&global_skiptable, key, value);
		if (ret < 0) {
			length = sprintf(response, "ERROR\r\n");
		} else if (ret == 0) {
			kvs_persistence_append(&command_log, command[cmd], key, value);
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
		ret = kvs_skiptable_del(&global_skiptable, key);
		if (ret < 0) {
			length = sprintf(response, "ERROR\r\n");
		} else if (ret == 0) {
			kvs_persistence_append(&command_log, command[cmd], key, NULL);
			length = sprintf(response, "OK\r\n");
		} else {
			length = sprintf(response, "NO EXIST\r\n");
		}
		break;
	case KVS_CMD_SMOD:
		ret = kvs_skiptable_mod(&global_skiptable, key, value);
		if (ret < 0) {
			length = sprintf(response, "ERROR\r\n");
		} else if (ret == 0) {
			kvs_persistence_append(&command_log, command[cmd], key, value);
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
		ret = kvs_hash_set(&global_hash, key, value);
		if (ret < 0) {
			length = sprintf(response, "ERROR\r\n");
		} else if (ret == 0) {
			kvs_persistence_append(&command_log, command[cmd], key, value);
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
		ret = kvs_hash_del(&global_hash, key);
		if (ret < 0) {
			length = sprintf(response, "ERROR\r\n");
		} else if (ret == 0) {
			kvs_persistence_append(&command_log, command[cmd], key, NULL);
			length = sprintf(response, "OK\r\n");
		} else {
			length = sprintf(response, "NO EXIST\r\n");
		}
		break;
	case KVS_CMD_HMOD:
		ret = kvs_hash_mod(&global_hash, key, value);
		if (ret < 0) {
			length = sprintf(response, "ERROR\r\n");
		} else if (ret == 0) {
			kvs_persistence_append(&command_log, command[cmd], key, value);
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


// 初始化各个已启用的引擎。成功返回 0；部分初始化失败时，调用方调用
// dest_kvengine() 清理已创建的实例，再退出启动流程。
int init_kvengine(void) {

#if ENABLE_SKIPTABLE
	if (kvs_skiptable_create(&global_skiptable) != 0) return -1;
#endif

#if ENABLE_ARRAY
	memset(&global_array, 0, sizeof(kvs_array_t));
	if (kvs_array_create(&global_array) != 0) return -1;
#endif

#if ENABLE_RBTREE
	memset(&global_rbtree, 0, sizeof(kvs_rbtree_t));
	if (kvs_rbtree_create(&global_rbtree) != 0) return -1;
#endif

#if ENABLE_HASH
	memset(&global_hash, 0, sizeof(kvs_hash_t));
	if (kvs_hash_create(&global_hash) != 0) return -1;
#endif

	return 0;
}

// 释放已启用引擎的资源。启动中途失败或网络循环返回后都可调用。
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



// 处理解析器交付的一条记录。回放直接更新引擎，因此不会再次追加日志。
// 成功返回 NULL，失败返回供解析器附上路径和行号的诊断说明。context 未使用。
static const char *apply_command_record(const char *command, char *key,
                                        char *value, void *context) {
	(void)context;
	//通过字符串找到对应的那个操作的枚举变量
	int cmd = find_command(command);
	if (cmd == KVS_CMD_COUNT) return "unknown command";

	switch (execute_write_command(cmd, key, value)) {
		case KVS_WRITE_OK:
			return NULL;
		case KVS_WRITE_ALREADY_EXISTS:
			return "key already exists";
		case KVS_WRITE_NOT_FOUND:
			return "key does not exist";
		case KVS_WRITE_UNSUPPORTED:
			return "command is not enabled for replay";
		case KVS_WRITE_MISSING_VALUE:
			return "missing value";
		case KVS_WRITE_EXTRA_VALUE:
			return "too many fields";
		default:
			return "storage engine operation failed";
		}
}

// 在引擎初始化后打开并回放 path 指向的共享日志。成功返回 0，并保留已加锁的
// 原描述符供在线追加。失败返回 -1，调用方负责清理可能只回放了一部分的内存数据。
static int restore_command_log(const char *path) {
	if (kvs_persistence_open(&command_log, path) < 0) {
		fprintf(stderr, "Failed to open command log '%s': %s\n", path, strerror(errno));
		return -1;
	}

	// 读取器复制描述符来建立读取流。原描述符持锁，防止回放期间有其他实例追加。
	enum kvs_log_result result = kvs_log_read_fd(
		command_log.fd, path, apply_command_record, NULL);
	// 即使 stdout 被重定向，也在开始监听之前显示已加载的记录。
	fflush(stdout);
	if (result == KVS_LOG_OK) return 0;
	kvs_persistence_close(&command_log);
	return -1;
}

// 启动 KVStore，参数为监听端口和可选的命令日志路径。引擎初始化和日志回放
// 全部成功后才开始监听，让客户端看到完整恢复后的状态。
int main(int argc, char *argv[]) {

	if (argc != 2 && argc != 3) {
		fprintf(stderr, "Usage: %s <port> [command-log]\n", argv[0]);
		return EXIT_FAILURE;
	}

	int port = atoi(argv[1]);

	if (init_kvengine() != 0) {
		fprintf(stderr, "Failed to initialize KV engines\n");
		dest_kvengine();
		return EXIT_FAILURE;
	}
	
	if (argc == 3 && restore_command_log(argv[2]) < 0) {
		dest_kvengine();
		return EXIT_FAILURE;
	}

#if (NETWORK_SELECT == NETWORK_REACTOR)
	reactor_start(port, kvs_protocol);  //
#elif (NETWORK_SELECT == NETWORK_PROACTOR)
	proactor_start(port, kvs_protocol);
#elif (NETWORK_SELECT == NETWORK_NTYCO)
	ntyco_start(port, kvs_protocol);
#endif

	//关闭已经打开的日志
	if (command_log.fd >= 0) kvs_persistence_close(&command_log);
	dest_kvengine();

}


