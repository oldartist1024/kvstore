#pragma once

// 四种引擎共用的编译开关、操作结果和遍历约定。
#define ENABLE_ARRAY 1
#define ENABLE_RBTREE 1
#define ENABLE_HASH 1
#define ENABLE_SKIPTABLE 1

// 四个引擎的 SET、GET、MOD、DEL、EXIST 共用这些状态。调用方按名称判断。
enum kvs_status {
    KVS_OK,                // 操作成功
    KVS_ALREADY_EXISTS,    // SET 插入时键已存在（保持原值不变）
    KVS_NOT_FOUND,         // GET/MOD/DEL/EXIST 查找时键不存在
    KVS_INVALID_ARGUMENT,  // 参数为空、缺少字段或字段过多
    KVS_NOMEM,             // 内存分配失败
    KVS_FULL,              // 定长数组引擎已满
    KVS_UNSUPPORTED,       // 命令所属引擎被宏禁用或操作不支持
    KVS_UNKNOWN_COMMAND,   // 未识别的命令名
    KVS_NOT_WRITE,         // 回放/写入口收到了非写命令（如 GET/SAVE）
};

// SET 只插入，重复时保持原值。MOD 只更新已有键，分配失败时保留原值。
// GET 成功时 *out 借用引擎数据，修改、删除该键或销毁引擎后失效。
// GET 失败时将有效的 *out 清空。EXIST 直接返回 GET 的状态。
// GET、MOD、DEL、EXIST 对缺失的键统一返回 KVS_NOT_FOUND。
// SET 和 MOD 复制输入，调用方保留原始字符串的所有权。

// 字段只在回调中借用。遍历期间不得修改引擎，非零返回值中止遍历并原样传回。
typedef int (*kvs_visit_fn)(const char *key, const char *value, void *context);
