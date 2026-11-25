#ifndef KVS_PERSISTENCE_H
#define KVS_PERSISTENCE_H

#include "kvstore.h"

#if ENABLE_SKIPTABLE

// 持有日志文件描述符。fd 为 -1 时表示日志尚未打开。
// open 成功后由句柄管理描述符，调用方使用 close 归还资源。
typedef struct {
    int fd;
} kvs_persistence_t;

// 打开 path 指定的普通文件以追加日志。路径不存在时创建文件，已有内容保留。
// 调用时 log 尚未打开。成功返回 0 并持有独占锁直至关闭。
// 失败返回 -1 并设置 errno，log 保持原样。
int kvs_persistence_open(kvs_persistence_t *log, const char *path);

// 向已打开的日志追加一行 `command key [value]\r\n`。command 和 key 必须为
// 非空字符串。字段由调用方保证为普通协议 token，写入时不转义。
// value 为 NULL 时省略该字段。字符串仅在调用期间借用。
// 成功返回 0，表示整行已交给内核。当前未调用 fsync()，因此尚未保证落盘。
// 失败返回 -1 并设置 errno，文件尾部可能已写入部分记录。
int kvs_persistence_append(kvs_persistence_t *log, const char *command,
                           const char *key, const char *value);

// 日志未打开时直接返回 0。已打开时沿用 append 的参数、返回值和错误契约。
int kvs_persistence_append_if_enabled(kvs_persistence_t *log, const char *command,
                                      const char *key, const char *value);

// 关闭已打开的日志并释放独占锁，将 fd 恢复为 -1。
void kvs_persistence_close(kvs_persistence_t *log);

#endif
#endif
