// 在引擎数据集与持久化记录之间转换。只有这里同时了解两边的接口。
#include "kvs_storage.h"
#include "kvs_dataset.h"
#include "persistence/kvs_persistence.h"

#include <stdio.h>
#include <stdlib.h>

static struct kvs_dataset active;

// 借出当前在线数据集。调用方不得释放它，也不能跨全量切换保存其中的节点指针。
struct kvs_dataset *kvs_active_dataset(void) {
    return &active;
}

// 释放已启用引擎拥有的内存并清零容器。也用于丢弃只恢复了部分记录的数据集。
static void destroy_dataset(struct kvs_dataset *set) {
#if ENABLE_ARRAY
    kvs_array_destory(&set->array);
#endif
#if ENABLE_RBTREE
    kvs_rbtree_destory(&set->rbtree);
#endif
#if ENABLE_HASH
    kvs_hash_destory(&set->hash);
#endif
#if ENABLE_SKIPTABLE
    kvs_skiptable_destory(&set->skiptable);
#endif
    *set = (struct kvs_dataset){0};
}

// 传入空数据集。部分初始化失败时，未创建的引擎仍保持零值，可统一释放。
static int init_dataset(struct kvs_dataset *set) {
#if ENABLE_ARRAY
    if (kvs_array_create(&set->array) != 0) goto fail;
#endif
#if ENABLE_RBTREE
    if (kvs_rbtree_create(&set->rbtree) != 0) goto fail;
#endif
#if ENABLE_HASH
    if (kvs_hash_create(&set->hash) != 0) goto fail;
#endif
#if ENABLE_SKIPTABLE
    if (kvs_skiptable_create(&set->skiptable) != 0) goto fail;
#endif
    return 0;
fail:
    destroy_dataset(set);
    return -1;
}

// 引擎只遍历键值，导出时补上对应的写命令。
struct export_context {
    struct kvs_snapshot_writer *writer;
    const char *command;  // 当前正在导出的引擎对应的写命令名（SET/RSET/HSET/SSET）
};

// 将一个键值对包装成可回放记录。字段借自引擎，写入时同步编码。
static int emit_item(const char *key, const char *value, void *context) {
    struct export_context *sink = context;
    kvs_record_t record = {sink->command, key, value};
    return kvs_snapshot_write(sink->writer, &record);
}

// 保持旧快照的引擎遍历顺序和命令名。引擎的遍历接口只交付键值。
static int export_records(struct kvs_snapshot_writer *writer, void *context) {
    const struct kvs_dataset *set = context;
    // 每次遍历前只更换命令名。任一引擎导出失败就停止，防止提交缺少部分引擎的快照。
    struct export_context sink = {.writer = writer};
#if ENABLE_ARRAY
    sink.command = "SET";
    if (kvs_array_foreach(&set->array, emit_item, &sink) != 0) return -1;
#endif
#if ENABLE_RBTREE
    sink.command = "RSET";
    if (kvs_rbtree_foreach(&set->rbtree, emit_item, &sink) != 0) return -1;
#endif
#if ENABLE_HASH
    sink.command = "HSET";
    if (kvs_hash_foreach(&set->hash, emit_item, &sink) != 0) return -1;
#endif
#if ENABLE_SKIPTABLE
    sink.command = "SSET";
    if (kvs_skiptable_foreach(&set->skiptable, emit_item, &sink) != 0) return -1;
#endif
    return 0;
}

// 回放不传播命令，也不再次写入增量日志。
static const char *apply_record(const kvs_record_t *record, void *dataset) {
    // dataset 既可能是启动时的在线容器，也可能是全量同步的临时容器。
    // 返回静态错误说明，由日志解析器补上文件名和记录序号。
    switch (kvs_dataset_write(dataset, record->command, record->key, record->value)) {
    case KVS_OK: return NULL;
    case KVS_UNKNOWN_COMMAND: return "unknown command";
    case KVS_NOT_WRITE: return "read command is not allowed in log";
    case KVS_INVALID_ARGUMENT: return record->value ? "too many fields" : "missing value";
    case KVS_ALREADY_EXISTS: return "key already exists";
    case KVS_NOT_FOUND: return "key does not exist";
    case KVS_UNSUPPORTED: return "command is not enabled for replay";
    default: return "storage engine operation failed";
    }
}

// rename 后失败时，磁盘可能已经切换到新快照，继续处理请求将破坏恢复边界。
// 把可恢复的失败交给上层处理，无法继续写入时在这里结束进程。
static int check_snapshot(enum kvs_snapshot_result result) {
    if (result == KVS_SNAPSHOT_RESTART_REQUIRED) {
        perror("Snapshot published but log rotation failed, restart required");
        exit(EXIT_FAILURE);
    }
    return result == KVS_SNAPSHOT_OK ? 0 : -1;
}

// 注册导出和回放回调，取得目录锁后再创建引擎。只有完整恢复成功才允许启动网络服务。
int kvs_storage_start(const char *directory) {
    // 1. 注册导出/回放回调并独占锁定持久化目录与增量日志。
    const kvs_persistence_callbacks_t callbacks = {
        .export_records = export_records,
        .apply_record = apply_record,
        .dataset = &active,
    };
    if (kvs_persistence_init(directory, &callbacks) < 0) {
        perror("Cannot open persistence directory or log");
        return -1;
    }

    // 2. 初始化在线内存引擎并顺序回放快照与增量；中途失败则销毁部分数据并释放目录锁。
    if (init_dataset(&active) < 0 || kvs_persistence_restore() < 0) {
        fprintf(stderr, "Cannot initialize or restore dataset\n");
        kvs_storage_stop();
        return -1;
    }

    // 3. 尝试将恢复出的增量整理进快照；整理失败不影响已恢复的内存数据，增量留待后续保存。
    if (kvs_storage_save_snapshot() < 0)
        fprintf(stderr, "Startup snapshot failed, keeping incremental log\n");
    return 0;
}

// 先断开持久化回调与 active 的联系，再释放数据集。退出前是否保存由调用者决定。
void kvs_storage_stop(void) {
    kvs_persistence_shutdown();
    destroy_dataset(&active);
}

// 记录已生效的内存写入。追加失败时没有通用回滚操作，必须停止服务。
void kvs_storage_log_write(const char *command, const char *key, const char *value) {
    if (kvs_persistence_append(command, key, value) < 0) {
        perror("Failed to append command log");
        exit(EXIT_FAILURE);
    }
}

// 复制只写在线数据集。回放使用的 kvs_dataset_write 自身不会追加日志，
// 因此这里只在执行成功后记录一次，返回时复制层才可以推进序号。
int kvs_storage_apply_replicated_write(const char *command, const char *key, const char *value) {
    if (kvs_dataset_write(&active, command, key, value) != KVS_OK) return -1;
    kvs_storage_log_write(command, key, value);
    return 0;
}

// 处理显式 SAVE 或退出保存。返回值供调用方决定如何回复客户端或设置退出状态。
int kvs_storage_save_snapshot(void) {
    return check_snapshot(kvs_persistence_save_snapshot());
}

// 让持久化层检查自动保存条件。普通保存失败只记录告警，后续事件循环可以重试。
void kvs_storage_tick(void) {
    if (check_snapshot(kvs_persistence_tick()) < 0)
        fprintf(stderr, "Automatic snapshot failed, keeping incremental log\n");
}

// 为主节点准备 FULLSYNC 的快照字节，发送方在编码后释放缓冲区。
int kvs_storage_export_snapshot(char **data, size_t *length) {
    return check_snapshot(kvs_persistence_export_snapshot(data, length));
}

// 从节点先在独立引擎上验证全量快照。返回 -1 时保留旧数据集和原复制位置。
int kvs_storage_install_snapshot(const char *data, size_t length) {
    // 1. 创建空白临时数据集 staging，避免校验中途污染当前在线数据。
    struct kvs_dataset staging = {0};
    if (init_dataset(&staging) < 0) return -1;

    // 2. 写临时文件 -> 回放到 staging -> 原子替换正式快照；失败时直接销毁 staging 即可无须逐条回滚。
    if (check_snapshot(kvs_persistence_install_snapshot(data, length, &staging)) < 0) {
        destroy_dataset(&staging);
        return -1;
    }

    // 3. 在单线程事件循环内整体替换在线数据集所有权（active 结构体地址不变，已注册回调继续有效）。
    destroy_dataset(&active);
    active = staging;
    return 0;
}
