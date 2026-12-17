// 会话层提交已分帧的客户端命令。回放和复制通过 kvs_dataset_write 复用写入逻辑。
// 无前缀、R、H、S 分别访问数组、红黑树、哈希表和跳表中的独立数据。
#include "kvstore.h"
#include "storage/kvs_dataset.h"
#include "storage/kvs_storage.h"
#include "replication/kvs_replication.h"
#include "kvs_resp.h"

#include <string.h>

// 命令名决定路由。即使引擎被禁用也保留表项，以区分未知命令和未启用的命令。
enum kvs_engine {
    ENGINE_ARRAY, ENGINE_RBTREE, ENGINE_HASH, ENGINE_SKIPTABLE, ENGINE_NONE
};

enum kvs_operation {
    OP_SET, OP_GET, OP_DEL, OP_MOD, OP_EXIST, OP_SAVE
};

// RESP 字段数包含命令名，空字符串也占一个字段。
enum kvs_arg_format {
    ARGS_COMMAND_ONLY = 1,
    ARGS_KEY = 2,
    ARGS_KEY_VALUE = 3,
};
// 访问类型决定从节点能否执行外部请求，以及成功后是否需要记录和传播。
enum kvs_access {
    ACCESS_READ,
    ACCESS_WRITE,
    ACCESS_CONTROL,
};

// 同一种操作跨引擎共享参数格式和权限，避免为每个命令单独维护规则。
struct kvs_operation_info {
    enum kvs_arg_format args;
    enum kvs_access access;
};

// SAVE 可在从节点执行，但不能作为写命令回放。
static const struct kvs_operation_info operations[] = {
    [OP_SET]   = {ARGS_KEY_VALUE,    ACCESS_WRITE},
    [OP_GET]   = {ARGS_KEY,          ACCESS_READ},
    [OP_DEL]   = {ARGS_KEY,          ACCESS_WRITE},
    [OP_MOD]   = {ARGS_KEY_VALUE,    ACCESS_WRITE},
    [OP_EXIST] = {ARGS_KEY,          ACCESS_READ},
    [OP_SAVE]  = {ARGS_COMMAND_ONLY, ACCESS_CONTROL},
};

struct kvs_command {
    const char *name;
    enum kvs_engine engine;
    enum kvs_operation op;
};

// 例如 HSET 路由到哈希表，参数和权限仍通过 OP_SET 查询 operations。
static const struct kvs_command commands[] = {
    {"SET",    ENGINE_ARRAY,     OP_SET},
    {"GET",    ENGINE_ARRAY,     OP_GET},
    {"DEL",    ENGINE_ARRAY,     OP_DEL},
    {"MOD",    ENGINE_ARRAY,     OP_MOD},
    {"EXIST",  ENGINE_ARRAY,     OP_EXIST},

    {"RSET",   ENGINE_RBTREE,    OP_SET},
    {"RGET",   ENGINE_RBTREE,    OP_GET},
    {"RDEL",   ENGINE_RBTREE,    OP_DEL},
    {"RMOD",   ENGINE_RBTREE,    OP_MOD},
    {"REXIST", ENGINE_RBTREE,    OP_EXIST},

    {"HSET",   ENGINE_HASH,      OP_SET},
    {"HGET",   ENGINE_HASH,      OP_GET},
    {"HDEL",   ENGINE_HASH,      OP_DEL},
    {"HMOD",   ENGINE_HASH,      OP_MOD},
    {"HEXIST", ENGINE_HASH,      OP_EXIST},

    {"SSET",   ENGINE_SKIPTABLE, OP_SET},
    {"SGET",   ENGINE_SKIPTABLE, OP_GET},
    {"SDEL",   ENGINE_SKIPTABLE, OP_DEL},
    {"SMOD",   ENGINE_SKIPTABLE, OP_MOD},
    {"SEXIST", ENGINE_SKIPTABLE, OP_EXIST},

    {"SAVE",   ENGINE_NONE,      OP_SAVE},
};

// 三个入口共享精确匹配规则。返回静态表项，未知命令返回 NULL。
static const struct kvs_command *find_command(const char *name) {
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); ++i) {
        if (strcmp(name, commands[i].name) == 0) return &commands[i];
    }
    return NULL;
}
// 调用方已经知道操作类型，结果只携带状态和可选的查询值。
struct kvs_command_result {
    enum kvs_status status;

    // 仅 GET 命中时借用引擎中的值，必须在该键被修改或删除前使用。
    const char *value;
};

#if ENABLE_ARRAY
// 把通用操作映射到数组接口。只有 GET 会写 out，SET 和 MOD 才使用 value。
static enum kvs_status execute_array(kvs_array_t *engine, enum kvs_operation op,
                                     const char *key, const char *value, const char **out) {
    switch (op) {
    case OP_GET: return kvs_array_get(engine, key, out);
    case OP_EXIST: return kvs_array_exist(engine, key);
    case OP_SET: return kvs_array_set(engine, key, value);
    case OP_MOD: return kvs_array_mod(engine, key, value);
    case OP_DEL: return kvs_array_del(engine, key);
    default: return KVS_UNSUPPORTED;
    }
}
#endif

#if ENABLE_RBTREE
// 在指定红黑树上执行操作。树节点和哨兵由引擎管理，GET 只借出值。
static enum kvs_status execute_rbtree(kvs_rbtree_t *engine, enum kvs_operation op,
                                     const char *key, const char *value, const char **out) {
    switch (op) {
    case OP_GET: return kvs_rbtree_get(engine, key, out);
    case OP_EXIST: return kvs_rbtree_exist(engine, key);
    case OP_SET: return kvs_rbtree_set(engine, key, value);
    case OP_MOD: return kvs_rbtree_mod(engine, key, value);
    case OP_DEL: return kvs_rbtree_del(engine, key);
    default: return KVS_UNSUPPORTED;
    }
}
#endif

#if ENABLE_HASH
// 将 H 系列命令对应的操作交给哈希表，直接返回引擎状态供回放和响应共用。
static enum kvs_status execute_hash(kvs_hash_t *engine, enum kvs_operation op,
                                     const char *key, const char *value, const char **out) {
    switch (op) {
    case OP_GET: return kvs_hash_get(engine, key, out);
    case OP_EXIST: return kvs_hash_exist(engine, key);
    case OP_SET: return kvs_hash_set(engine, key, value);
    case OP_MOD: return kvs_hash_mod(engine, key, value);
    case OP_DEL: return kvs_hash_del(engine, key);
    default: return KVS_UNSUPPORTED;
    }
}
#endif

#if ENABLE_SKIPTABLE
// 在指定跳表上执行操作。未映射的操作返回 KVS_UNSUPPORTED，不触碰数据。
static enum kvs_status execute_skiptable(kvs_skiptable_t *engine, enum kvs_operation op,
                                     const char *key, const char *value, const char **out) {
    switch (op) {
    case OP_GET: return kvs_skiptable_get(engine, key, out);
    case OP_EXIST: return kvs_skiptable_exist(engine, key);
    case OP_SET: return kvs_skiptable_set(engine, key, value);
    case OP_MOD: return kvs_skiptable_mod(engine, key, value);
    case OP_DEL: return kvs_skiptable_del(engine, key);
    default: return KVS_UNSUPPORTED;
    }
}
#endif

// 只接收校验过的数据命令。禁用的引擎仍保留命令名，以便返回明确的错误。
static struct kvs_command_result execute_command(struct kvs_dataset *dataset,
                                                 const struct kvs_command *cmd,
                                                 const char *key, const char *value) {
    struct kvs_command_result result = {.status = KVS_UNSUPPORTED};
    // 先按命令选中这份数据集中的引擎，再由适配函数选择操作。
    // 在线请求和临时快照回放走同一条路径，区别仅在传入的数据集。
    switch (cmd->engine) {
#if ENABLE_ARRAY
    case ENGINE_ARRAY:
        result.status = execute_array(&dataset->array, cmd->op, key, value, &result.value);
        break;
#endif
#if ENABLE_RBTREE
    case ENGINE_RBTREE:
        result.status = execute_rbtree(&dataset->rbtree, cmd->op, key, value, &result.value);
        break;
#endif
#if ENABLE_HASH
    case ENGINE_HASH:
        result.status = execute_hash(&dataset->hash, cmd->op, key, value, &result.value);
        break;
#endif
#if ENABLE_SKIPTABLE
    case ENGINE_SKIPTABLE:
        result.status = execute_skiptable(&dataset->skiptable, cmd->op, key, value, &result.value);
        break;
#endif
    default:
        break;
    }
    return result;
}

// 回放和复制共用的内存写入入口。调用方决定是否追加日志，空串和缺失值须区分。
enum kvs_status kvs_dataset_write(struct kvs_dataset *dataset, const char *name,
                                  const char *key, const char *value) {
    if (!dataset || !name || !key) return KVS_INVALID_ARGUMENT;
    const struct kvs_command *cmd = find_command(name);
    if (!cmd) return KVS_UNKNOWN_COMMAND;

    // 从字段是否存在推导参数格式。空字符串有地址，因此不会被当作缺少 value。
    const struct kvs_operation_info *info = &operations[cmd->op];
    enum kvs_arg_format fields = value ? ARGS_KEY_VALUE : ARGS_KEY;
    if (fields != info->args) return KVS_INVALID_ARGUMENT;
    if (info->access != ACCESS_WRITE) return KVS_NOT_WRITE;
    return execute_command(dataset, cmd, key, value).status;
}

// 按执行状态编码响应。同样是未命中，GET、EXIST 和写命令的协议语义不同。
static int encode_command_reply(enum kvs_operation op, struct kvs_command_result result,
                                char **output, size_t *length) {
    switch (result.status) {
    case KVS_OK:
        switch (op) {
        case OP_GET:
            return kvs_resp_encode_bulk(result.value, strlen(result.value), output, length);
        case OP_EXIST:
            return kvs_resp_encode_simple("EXIST", output, length);
        case OP_SET:
        case OP_MOD:
        case OP_DEL:
        case OP_SAVE:
            return kvs_resp_encode_simple("OK", output, length);
        }
        break;

    // 未命中对 GET 和 EXIST 是正常查询结果，对 MOD 和 DEL 则意味着写入失败。
    case KVS_NOT_FOUND:
        if (op == OP_GET) return kvs_resp_encode_null(output, length);
        if (op == OP_EXIST) return kvs_resp_encode_simple("NO EXIST", output, length);
        return kvs_resp_encode_error("ERR key does not exist", output, length);

    case KVS_ALREADY_EXISTS:
        return kvs_resp_encode_error("ERR key already exists", output, length);

    case KVS_UNSUPPORTED:
        return kvs_resp_encode_error("ERR command is not enabled", output, length);

    default:
        break;
    }
    return kvs_resp_encode_error("ERR storage operation failed", output, length);
}

// 客户端请求入口。成功的写命令先追加日志，再传播给从节点，最后编码响应。
int kvs_resp_protocol(char **tokens, size_t count, char **output, size_t *length) {
    *output = NULL;
    *length = 0;

    // 1. 从节点仍在加载全量快照期间，拒绝外部客户端的一切读写请求。
    if (kvs_repl_is_replica() && !kvs_repl_is_ready()) {
        return kvs_resp_encode_error("LOADING KVStore is loading the dataset in memory",
                                     output, length);
    }

    // 2. 校验命令非空、命令名合法且参数个数与操作元信息匹配。
    if (count == 0) return kvs_resp_encode_error("ERR empty command", output, length);

    const struct kvs_command *cmd = find_command(tokens[0]);
    if (!cmd || count != operations[cmd->op].args)
        return kvs_resp_encode_error("ERR unknown command or wrong argument count", output, length);

    // 3. 拦截控制命令 SAVE：主从节点均可手动触发同步快照，但不写入增量日志。
    if (cmd->op == OP_SAVE) {
        if (kvs_storage_save_snapshot() < 0)
            return kvs_resp_encode_error("ERR snapshot failed", output, length);
        return kvs_resp_encode_simple("OK", output, length);
    }

    // 4. 从节点只读隔离：仅放行外部客户端的读命令，拦截所有写命令。
    if (kvs_repl_is_replica() && operations[cmd->op].access != ACCESS_READ) {
        return kvs_resp_encode_error(
            "ERR READONLY You can't write against a read only replica.",
            output, length);
    }

    // 5. 分发到在线数据集的对应存储引擎执行操作。
    char *key = tokens[1];
    char *value = count == ARGS_KEY_VALUE ? tokens[2] : NULL;
    struct kvs_command_result result = execute_command(kvs_active_dataset(), cmd, key, value);

    // 6. 仅成功的写命令需要落盘增量日志并向从节点传播（日志失败直接退出，避免内存与磁盘分裂）。
    if (result.status == KVS_OK && operations[cmd->op].access == ACCESS_WRITE) {
        kvs_storage_log_write(cmd->name, key, value);
        kvs_repl_feed(cmd->name, key, value);
    }

    return encode_command_reply(cmd->op, result, output, length);
}
