#pragma once
#include <stddef.h>
#include <stdint.h>
#include "kvs_persistence.h"

// 这两个描述符的生命周期覆盖一次启动到关闭。快照文件单独打开，不参与长期持锁。
struct persistence_files {
    int dir_fd;
    int log_fd;
};

#define KVS_INCREMENT_FILE "incre.log"

// 解析目录、创建缺失的文件并取得两把锁。成功返回 0，失败释放本次资源并返回 -1。
int persistence_open_files(struct persistence_files *files, const char *directory);
// 释放已取得的锁并把描述符重置为 -1，允许初始化失败时调用。
void persistence_close_files(struct persistence_files *files);

// 启动恢复完成后同步目录中可能新建的文件名，并取回实际保留的增量字节数。
int persistence_finish_restore(const struct persistence_files *files, uint64_t *log_bytes);

// 相对已锁定的目录打开普通文件。返回新 fd，调用方负责关闭。失败返回 -1。
int persistence_open_regular(int dir_fd, const char *name, int flags);
// 以下操作借用 fd，全部完成返回 0，失败返回 -1。写失败时可能已经写入部分字节。
int persistence_sync_fd(int fd);
int persistence_write_all(int fd, const char *buffer, size_t size);
// 从文件开头读取完整内容。调用方提供偏移为零的 fd，并负责 free(*data)。
int persistence_read_all(int fd, char **data, size_t *length);

// 增量和快照共用同一套记录格式。两个函数均借用 fd，不负责打开、关闭或同步文件。
// 追加一条 RESP 记录，成功返回 0。written 可为 NULL，否则接收编码后的字节数。
int persistence_write_record(int fd, const kvs_record_t *record, size_t *written);

// 从头逐条回放，path 仅用于报错。半条记录、格式错误或回调失败都返回 -1。
// 已应用的记录无法撤销，调用方须丢弃失败的数据集。
int persistence_replay_records(int fd, const char *path, kvs_apply_fn apply, void *dataset);

// 快照模块借用已锁定的目录和增量日志。它只负责文件提交，不修改调度统计或在线状态。
// 先回放正式快照，再检查上次提交是否中断。成功返回 0，此后才能回放剩余的增量。
int snapshot_restore(const struct persistence_files *files, kvs_apply_fn apply, void *dataset);

// 本地保存从在线数据集导出，远端安装在独立数据集上校验。两者共用提交和故障恢复规则。
enum kvs_snapshot_result snapshot_save(const struct persistence_files *files,
                                        const kvs_persistence_callbacks_t *callbacks);
enum kvs_snapshot_result snapshot_install(const struct persistence_files *files,
                                           const char *data, size_t length,
                                           kvs_apply_fn apply, void *staging_dataset);

// 只读已提交的快照。调用方负责先合并增量，成功后负责释放 *data。
int snapshot_read(int dir_fd, char **data, size_t *length);
