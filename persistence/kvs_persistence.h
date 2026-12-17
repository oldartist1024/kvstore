#ifndef KVS_PERSISTENCE_H
#define KVS_PERSISTENCE_H

#include <stddef.h>

// 持久化记录只在回调期间借用字段，调用方不得长期持有指针；value 为 NULL 表示无此字段（如 DEL），空串 "" 是有效值。
typedef struct {
    const char *command;  // 写命令名（如 "SET"、"HSET"、"DEL"）
    const char *key;      // 键字符串
    const char *value;    // 值字符串；删除类命令为 NULL
} kvs_record_t;

// 快照写入目标仅在导出期间有效，调用方不得关闭或保留它。
struct kvs_snapshot_writer;
// 逐条写入临时快照。失败返回 -1，导出方应立即停止遍历。
int kvs_snapshot_write(struct kvs_snapshot_writer *writer, const kvs_record_t *record);
// 日志回放单条记录回调：成功返回 NULL，失败返回静态/持久有效的错误说明。
typedef const char *(*kvs_apply_fn)(const kvs_record_t *record, void *dataset);

// 持久化层向存储协调层反向调用的回调表，由 init 时按值拷贝保存。
typedef struct {
    // 同步枚举 dataset 中的所有记录，逐条调用 kvs_snapshot_write；全部成功返回 0，否则返回 -1。
    int (*export_records)(struct kvs_snapshot_writer *writer, void *dataset);
    // 恢复启动日志和安装远端快照时逐条回放；安装快照时传入临时 staging 数据集，其余时候传入下方 dataset。
    kvs_apply_fn apply_record;
    void *dataset;  // 默认目标数据集指针（借用，由调用方持有至 kvs_persistence_shutdown）
} kvs_persistence_callbacks_t;

// 快照相关操作的统一返回状态：
// - OK：操作成功（或无需保存）
// - ERROR：可恢复失败，无需强制重启。导出读取失败时，新快照可能已提交
// - RESTART_REQUIRED：新快照已 rename 发布但清理旧增量失败，必须停止写入并重启恢复
enum kvs_snapshot_result {
    KVS_SNAPSHOT_OK,
    KVS_SNAPSHOT_ERROR,
    KVS_SNAPSHOT_RESTART_REQUIRED,
};

// 单实例、同步调用。init 复制回调表并独占目录，dataset 由调用方持有至 shutdown。
// directory 为 NULL 时依次尝试 KVS_DATA_DIR 和默认目录。成功返回 0，失败返回 -1。
int kvs_persistence_init(const char *directory, const kvs_persistence_callbacks_t *callbacks);
// 初始化后只恢复一次。失败返回 -1，调用方须丢弃部分恢复的数据集并调用 shutdown。
int kvs_persistence_restore(void);
// 释放文件和锁，不保存快照，也不释放调用方的 dataset。
void kvs_persistence_shutdown(void);

// 成功返回 0。失败可能留下部分记录，调用方不能继续接收写入。
int kvs_persistence_append(const char *command, const char *key, const char *value);

// 保存期间调用方须暂停写入。无增量时跳过本地快照，外部快照始终替换。
enum kvs_snapshot_result kvs_persistence_save_snapshot(void);
// 由事件循环定期调用。未达到自动保存阈值时也返回 KVS_SNAPSHOT_OK。
enum kvs_snapshot_result kvs_persistence_tick(void);

// 先保存再导出。成功时调用方 free(*data)，空快照返回 NULL 和 0。
enum kvs_snapshot_result kvs_persistence_export_snapshot(char **data, size_t *length);

// 先回放到调用方提供的空数据集，验证成功才提交。调用方仅在成功后切换数据集。
enum kvs_snapshot_result kvs_persistence_install_snapshot(
    const char *data, size_t length, void *staging_dataset);

#endif
