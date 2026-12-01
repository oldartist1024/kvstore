#ifndef KVS_PERSISTENCE_H
#define KVS_PERSISTENCE_H

// 持有日志文件描述符。fd 为 -1 时表示日志尚未打开。
// open 成功后由句柄管理描述符，调用方使用 close 归还资源。
typedef struct {
    int fd;
} kvs_persistence_t;

// 四个引擎共用的增量日志，协议模块追加，启动和退出流程管理其生命周期。
extern kvs_persistence_t command_log;

// 打开 path 指定的普通文件以追加日志。路径不存在时创建文件，已有内容保留。
// 调用时 log 尚未打开。成功返回 0 并持有独占锁直至关闭。
// 失败返回 -1 并设置 errno，log 保持原样。
int kvs_persistence_open(kvs_persistence_t *log, const char *path);

// 向已打开的 fd 写入一条 RESP2 命令记录。删除命令的 value 传 NULL；fd 为负数时跳过。
// 完整写入或跳过返回 0。写失败返回 -1 并设置 errno，可能留下部分记录。
// 文件的打开方式、同步和错误处理由调用方决定。
int kvs_persistence_append(int fd, const char *command, const char *key, const char *value);

// 关闭已打开的日志并释放独占锁，将 fd 恢复为 -1。
void kvs_persistence_close(kvs_persistence_t *log);

// 创建并独占数据目录。成功返回目录 fd；调用方在进程退出时关闭。失败设置 errno。
int lock_data_directory(void);

// 在得到目录锁并初始化引擎后，先加载快照再回放增量，成功返回 0，失败返回 -1。
int restore_data_files(void);

// 生成全量快照，写完后清空增量日志。调用期间须暂停网络写请求。
void save_snapshot(void);

#endif
