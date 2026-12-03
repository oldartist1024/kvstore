/*
 * 文件职责：KV 服务的 RESP 命令分发和存储引擎操作。
 *
 * 主流程：main -> 初始化四种 KV 引擎 -> 启动选定的网络模型；
 * 网络层完成 RESP 分帧后调用 kvs_resp_protocol；
 * execute_command 统一分发到数组、红黑树、哈希表或跳表引擎。
 *
 * 命令前缀约定：SET/GET/... 操作数组，RSET/RGET/... 操作红黑树，
 * HSET/HGET/... 操作哈希表，SSET/SGET/... 操作跳表。四套引擎分别保存数据，不是同一份数据的三种索引。
 */

#include "kvstore.h"
#include "kvs_persistence.h"
#include "kvs_resp.h"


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
kvs_persistence_t command_log = {.fd = -1};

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
	"SAVE",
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
	// persistence
	KVS_CMD_SAVE,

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

// 检查命令的字段数量（包含命令名）。SAVE 需要一个字段，SET/MOD 类需要三个字段，其余需要两个。
// cmd 由 find_command() 获取，数量正确返回 1，否则返回 0。
static int kvs_check_arguments(int cmd, int count) {
	int expected_count = 2;
	switch (cmd) {
	case KVS_CMD_SAVE:
		expected_count = 1;
		break;
	case KVS_CMD_SET:
	case KVS_CMD_MOD:

	case KVS_CMD_RSET:
	case KVS_CMD_RMOD:

	case KVS_CMD_HSET:
	case KVS_CMD_HMOD:
	
	case KVS_CMD_SSET:
	case KVS_CMD_SMOD:
		expected_count = 3;
		break;
	}
	return count == expected_count;
}

// 表示命令执行状态，供网络响应和日志回放区分成功、数据冲突及执行失败。
enum kvs_command_status {
	KVS_COMMAND_OK = 0,
	KVS_COMMAND_ALREADY_EXISTS = 1,
	KVS_COMMAND_NOT_FOUND = 2,
	KVS_COMMAND_FAILED = -1,
	KVS_COMMAND_UNSUPPORTED = -2,
	KVS_COMMAND_MISSING_VALUE = -3,
	KVS_COMMAND_EXTRA_VALUE = -4,
};

enum kvs_command_type {
	KVS_COMMAND_WRITE,
	KVS_COMMAND_GET,
	KVS_COMMAND_EXIST,
};

// value 借用引擎内存，调用方须在下一次修改或删除该键前完成响应编码。
struct kvs_command_result {
	enum kvs_command_status status;
	enum kvs_command_type type;
	const char *value;
};

// 按命令编号执行四个引擎的操作，返回业务结果；响应编码和在线日志由调用方处理。
//统一使用该函数来操作底层的数据结构
static struct kvs_command_result execute_command(int cmd, char *key, char *value) {
	struct kvs_command_result reply = {.status = KVS_COMMAND_UNSUPPORTED, .type = KVS_COMMAND_WRITE};
	// 日志回放也使用此入口，须检查是否缺少或多传了 value。
	if (!kvs_check_arguments(cmd, value ? 3 : 2)) {
		reply.status = value ? KVS_COMMAND_EXTRA_VALUE : KVS_COMMAND_MISSING_VALUE;
		return reply;
	}
#if ENABLE_ARRAY || ENABLE_RBTREE || ENABLE_HASH || ENABLE_SKIPTABLE
	int result;
	enum kvs_command_status conflict;
	switch (cmd) {
#if ENABLE_ARRAY
	case KVS_CMD_GET:
		reply.type = KVS_COMMAND_GET;
		reply.value = kvs_array_get(&global_array, key);
		result = reply.value ? 0 : 1;
		conflict = KVS_COMMAND_NOT_FOUND;
		break;
	case KVS_CMD_EXIST:
		reply.type = KVS_COMMAND_EXIST;
		result = kvs_array_exist(&global_array, key);
		conflict = KVS_COMMAND_NOT_FOUND;
		break;
	case KVS_CMD_SET:
		result = kvs_array_set(&global_array, key, value);
		conflict = KVS_COMMAND_ALREADY_EXISTS;
		break;
	case KVS_CMD_MOD:
		result = kvs_array_mod(&global_array, key, value);
		conflict = KVS_COMMAND_NOT_FOUND;
		break;
	case KVS_CMD_DEL:
		result = kvs_array_del(&global_array, key);
		conflict = KVS_COMMAND_NOT_FOUND;
		break;
#endif
#if ENABLE_RBTREE
	case KVS_CMD_RGET:
		reply.type = KVS_COMMAND_GET;
		reply.value = kvs_rbtree_get(&global_rbtree, key);
		result = reply.value ? 0 : 1;
		conflict = KVS_COMMAND_NOT_FOUND;
		break;
	case KVS_CMD_REXIST:
		reply.type = KVS_COMMAND_EXIST;
		result = kvs_rbtree_exist(&global_rbtree, key);
		conflict = KVS_COMMAND_NOT_FOUND;
		break;
	case KVS_CMD_RSET:
		result = kvs_rbtree_set(&global_rbtree, key, value);
		conflict = KVS_COMMAND_ALREADY_EXISTS;
		break;
	case KVS_CMD_RMOD:
		result = kvs_rbtree_mod(&global_rbtree, key, value);
		conflict = KVS_COMMAND_NOT_FOUND;
		break;
	case KVS_CMD_RDEL:
		result = kvs_rbtree_del(&global_rbtree, key);
		conflict = KVS_COMMAND_NOT_FOUND;
		break;
#endif
#if ENABLE_HASH
	case KVS_CMD_HGET:
		reply.type = KVS_COMMAND_GET;
		reply.value = kvs_hash_get(&global_hash, key);
		result = reply.value ? 0 : 1;
		conflict = KVS_COMMAND_NOT_FOUND;
		break;
	case KVS_CMD_HEXIST:
		reply.type = KVS_COMMAND_EXIST;
		result = kvs_hash_exist(&global_hash, key);
		conflict = KVS_COMMAND_NOT_FOUND;
		break;
	case KVS_CMD_HSET:
		result = kvs_hash_set(&global_hash, key, value);
		conflict = KVS_COMMAND_ALREADY_EXISTS;
		break;
	case KVS_CMD_HMOD:
		result = kvs_hash_mod(&global_hash, key, value);
		conflict = KVS_COMMAND_NOT_FOUND;
		break;
	case KVS_CMD_HDEL:
		result = kvs_hash_del(&global_hash, key);
		// 哈希表的删除接口用 -1 表示未命中，其他负值才是执行失败。
		if (result == -1) result = 1;
		conflict = KVS_COMMAND_NOT_FOUND;
		break;
#endif
#if ENABLE_SKIPTABLE
	case KVS_CMD_SGET:
		reply.type = KVS_COMMAND_GET;
		reply.value = kvs_skiptable_get(&global_skiptable, key);
		result = reply.value ? 0 : 1;
		conflict = KVS_COMMAND_NOT_FOUND;
		break;
	case KVS_CMD_SEXIST:
		reply.type = KVS_COMMAND_EXIST;
		result = kvs_skiptable_exist(&global_skiptable, key);
		conflict = KVS_COMMAND_NOT_FOUND;
		break;
	case KVS_CMD_SSET:
		result = kvs_skiptable_set(&global_skiptable, key, value);
		conflict = KVS_COMMAND_ALREADY_EXISTS;
		break;
	case KVS_CMD_SMOD:
		result = kvs_skiptable_mod(&global_skiptable, key, value);
		conflict = KVS_COMMAND_NOT_FOUND;
		break;
	case KVS_CMD_SDEL:
		result = kvs_skiptable_del(&global_skiptable, key);
		conflict = KVS_COMMAND_NOT_FOUND;
		break;
#endif
	default:
		return reply;
	}
	if (result < 0) reply.status = KVS_COMMAND_FAILED;
	else reply.status = result > 0 ? conflict : KVS_COMMAND_OK;
	return reply;
#else
	(void)cmd;
	(void)key;
	(void)value;
	return reply;
#endif
}

/* 预留的响应字符串表，目前没有被实际分发逻辑使用。 */
const char *response[] = {

};


// 执行 RESP 命令并编码响应，只有成功的写操作才追加日志。
int kvs_resp_protocol(char **tokens, size_t count, char **output, size_t *length) {
    *output = NULL;
    *length = 0;
    // 空命令没有命令名，须在访问 tokens[0] 前返回协议错误。
    if (count == 0) return kvs_resp_encode_error("ERR empty command", output, length);
    int cmd = find_command(tokens[0]);
    // 未知命令或字段数量不符时直接拒绝，避免错误访问参数或调用引擎。
    if (cmd == KVS_CMD_COUNT || !kvs_check_arguments(cmd, (int)count))
        return kvs_resp_encode_error("ERR unknown command or wrong argument count", output, length);
    // SAVE 同步落盘全量快照，不追加到增量日志。
    if (cmd == KVS_CMD_SAVE) {
        if (save_snapshot() < 0)
            return kvs_resp_encode_error("ERR snapshot failed", output, length);
        return kvs_resp_encode_simple("OK", output, length);
    }

    char *key = tokens[1];
    char *value = count == 3 ? tokens[2] : NULL;
    struct kvs_command_result result = execute_command(cmd, key, value);
    // GET 的成功结果需要返回具体内容，不能与写命令一样只回复 OK。
    if (result.type == KVS_COMMAND_GET) {
        // 查询未命中返回 RESP null，用于区别键不存在和键对应的值为空字符串。
        if (result.status == KVS_COMMAND_NOT_FOUND) return kvs_resp_encode_null(output, length);
        // 查询成功时按字节长度编码 bulk string，值中的空格和换行不会成为分隔符。
        if (result.status == KVS_COMMAND_OK)
            return kvs_resp_encode_bulk(result.value, strlen(result.value), output, length);
    }
    // EXIST 的命中和未命中都是正常查询结果；其他失败状态留给后续错误分支处理。
    if (result.type == KVS_COMMAND_EXIST &&
        (result.status == KVS_COMMAND_OK || result.status == KVS_COMMAND_NOT_FOUND))
        return kvs_resp_encode_simple(result.status == KVS_COMMAND_OK ? "EXIST" : "NO EXIST",
                                      output, length);
    // SET 遇到已有键属于业务冲突，返回错误，不追加日志。
    if (result.status == KVS_COMMAND_ALREADY_EXISTS)
        return kvs_resp_encode_error("ERR key already exists", output, length);
    // GET 和 EXIST 的未命中已在上面返回；这里表示 MOD 或 DEL 的目标键不存在。
    if (result.status == KVS_COMMAND_NOT_FOUND)
        return kvs_resp_encode_error("ERR key does not exist", output, length);
    // 命令名有效但对应引擎未启用时，执行入口没有可用分支，返回明确的错误。
    if (result.status == KVS_COMMAND_UNSUPPORTED)
        return kvs_resp_encode_error("ERR command is not enabled", output, length);
    // 其余失败（如内存分配失败）统一返回操作错误，不能记录为成功写入。
    if (result.status != KVS_COMMAND_OK)
        return kvs_resp_encode_error("ERR storage operation failed", output, length);
    // 只有成功的写命令会走到这里；内存已更新，若日志追加失败就退出，不能回复 OK。
    if (kvs_persistence_append(command_log.fd, command[cmd], key, value) < 0) {
        perror("Failed to append command log");
        exit(EXIT_FAILURE);
    }
    return kvs_resp_encode_simple("OK", output, length);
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



// 处理解析器交付的一条记录。
//对于日志回放直接更新引擎，因此不会再次追加日志。
// 成功返回 NULL，失败返回供解析器附上路径和记录序号的诊断说明。context 未使用。
const char *apply_command_record(const char *command, char *key,
                                        char *value, void *context) {
	(void)context;
	//通过字符串找到对应的那个操作的枚举变量
	int cmd = find_command(command);
	if (cmd == KVS_CMD_COUNT) return "unknown command";

	struct kvs_command_result result = execute_command(cmd, key, value);
	if (result.type != KVS_COMMAND_WRITE) return "read command is not allowed in log";
	switch (result.status) {
		case KVS_COMMAND_OK:
			return NULL;
		case KVS_COMMAND_ALREADY_EXISTS:
			return "key already exists";
		case KVS_COMMAND_NOT_FOUND:
			return "key does not exist";
		case KVS_COMMAND_UNSUPPORTED:
			return "command is not enabled for replay";
		case KVS_COMMAND_MISSING_VALUE:
			return "missing value";
		case KVS_COMMAND_EXTRA_VALUE:
			return "too many fields";
		default:
			return "storage engine operation failed";
		}
}

// 将四个已启用引擎的当前键值写到已打开的 fd。Reactor 调用期间不处理其他请求。
int dump_snapshot(int fd) {
#if ENABLE_ARRAY
	if (kvs_array_foreach(&global_array, fd, kvs_persistence_append) != 0) return -1;
#endif
#if ENABLE_RBTREE
	if (kvs_rbtree_foreach(&global_rbtree, fd, kvs_persistence_append) != 0) return -1;
#endif
#if ENABLE_HASH
	if (kvs_hash_foreach(&global_hash, fd, kvs_persistence_append) != 0) return -1;
#endif
#if ENABLE_SKIPTABLE
	if (kvs_skiptable_foreach(&global_skiptable, fd, kvs_persistence_append) != 0) return -1;
#endif
	return 0;
}
