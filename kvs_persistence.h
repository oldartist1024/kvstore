#ifndef KVS_PERSISTENCE_H
#define KVS_PERSISTENCE_H

// 持有日志文件描述符。fd 为 -1 时表示日志尚未打开。
// open 成功后由句柄管理描述符，调用方使用 close 归还资源。
typedef struct {
    int fd;
} kvs_persistence_t;

// 打开 path 指定的普通文件以追加日志。路径不存在时创建文件，已有内容保留。
// 调用时 log 尚未打开。成功返回 0 并持有独占锁直至关闭。
// 失败返回 -1 并设置 errno，log 保持原样。
int kvs_persistence_open(kvs_persistence_t *log, const char *path);

// 在引擎写命令成功后、回复客户端前追加一行命令日志。fd 为 -1 时直接返回。
// command 和 key 由调用方保证为非空协议 token，删除时 value 传 NULL。
// 追加成功表示整行已交给内核，本函数不执行 fsync()。格式化或写入失败时打印
// 错误并退出进程，文件尾部可能留下部分记录。
void kvs_persistence_append(kvs_persistence_t *log, const char *command,
                            const char *key, const char *value);

// 关闭已打开的日志并释放独占锁，将 fd 恢复为 -1。
void kvs_persistence_close(kvs_persistence_t *log);

#endif
