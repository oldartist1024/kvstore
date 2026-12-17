#ifndef KVS_STORAGE_H
#define KVS_STORAGE_H

#include <stddef.h>

// 锁定目录并恢复在线数据集。成功返回 0，失败返回 -1 并释放启动时取得的资源。
int kvs_storage_start(const char *directory);
// 关闭持久化并释放在线数据。若退出前需要快照，调用者须先显式保存。
void kvs_storage_stop(void);

// 在线写入已更新引擎，若日志失败则退出，避免继续服务与磁盘不一致的数据。
void kvs_storage_log_write(const char *command, const char *key, const char *value);
// 从节点应用一条上游写入。成功返回 0，命令被拒绝返回 -1，不向下游传播。
// 内存写入成功后若本地日志追加失败，沿用在线写入的退出策略。
int kvs_storage_apply_replicated_write(const char *command, const char *key, const char *value);
// 同步保存当前数据，已无增量也返回 0。可恢复的保存失败返回 -1。
int kvs_storage_save_snapshot(void);
// 由事件循环驱动自动保存，普通失败只记录告警。
void kvs_storage_tick(void);

// 导出成功后调用方负责 free(*data)。安装失败保留当前数据集。
// 若快照已替换但旧日志未能安全清理，服务停止，交由下次启动恢复。
int kvs_storage_export_snapshot(char **data, size_t *length);
// 在临时数据集上回放传入的字节。返回 0 时在线数据已切换，返回 -1 时旧数据仍可用。
int kvs_storage_install_snapshot(const char *data, size_t length);

#endif
