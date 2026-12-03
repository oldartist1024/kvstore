#ifndef KVS_PERSISTENCE_H
#define KVS_PERSISTENCE_H

#include <stddef.h>
#include <time.h>

// 自动快照触发阈值，可通过编译宏覆盖以适配不同负载或测试场景。
#ifndef KVS_SNAPSHOT_INCRE_THRESHOLD
#define KVS_SNAPSHOT_INCRE_THRESHOLD (32UL * 1024 * 1024)
#endif

#ifndef KVS_SNAPSHOT_INTERVAL_SEC
#define KVS_SNAPSHOT_INTERVAL_SEC 60
#endif

#ifndef KVS_SNAPSHOT_DIRTY_THRESHOLD
#define KVS_SNAPSHOT_DIRTY_THRESHOLD 100
#endif

// 持有日志文件描述符及增量写入统计。fd 为 -1 时表示日志尚未打开。
// open 成功后由句柄管理描述符，调用方使用 close 归还资源。
typedef struct {
    int fd;
    size_t incre_bytes;
    size_t dirty_count;
    time_t last_save_time;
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

// 原子生成全量快照，写完并刷盘后清空增量日志。成功返回 0，失败返回 -1。
// 调用期间须暂停网络写请求。
int save_snapshot(void);

// 检查增量日志大小与周期修改阈值，满足条件时自动触发全量快照。
void kvs_persistence_cron_check(void);

#endif
