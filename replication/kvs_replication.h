#ifndef KVS_REPLICATION_H
#define KVS_REPLICATION_H

#include <stdbool.h>
#include <stddef.h>

// 单线程同步调用。queue 在返回前复制字节，成功返回 0，失败返回 -1。
// context 由网络层持有，在对应连接解除绑定前必须有效。
struct kvs_repl_output {
    int (*queue)(void *context, const char *data, size_t length);
    void *context;
    // 广播编码或入队失败时要求排空后关闭，不能在回调中同步解绑。
    void (*finish)(void *context);
};

// 主节点只需导出快照。从节点安装快照或执行并记录一条写入，失败返回 -1。
// 导出成功后复制模块负责 free(*data)。其余参数只在回调期间借用。
struct kvs_repl_storage {
    int (*export_snapshot)(char **data, size_t *length);
    int (*install_snapshot)(const char *data, size_t length);
    int (*apply_write)(const char *command, const char *key, const char *value);
};

// 进程启动时固定角色并保存该角色所需的回调。主节点须提供 export_snapshot，
// 从节点须提供 install_snapshot 和 apply_write。仅在停止收发后调用 shutdown。
void kvs_repl_init(bool replica, struct kvs_repl_storage storage);
void kvs_repl_shutdown(void);
bool kvs_repl_is_replica(void);
// 只表示已成功安装过初始快照。断线期间继续允许读取旧数据。
bool kvs_repl_is_ready(void);

// 下游会话由主节点管理。连接最初持有 NULL，SYNC 成功后得到会话，关闭前须解绑。
struct kvs_repl_peer;
enum kvs_repl_dispatch {
    KVS_REPL_BUSINESS,  // 普通命令，交回命令层
    KVS_REPL_HANDLED,   // 已消费控制命令，响应可能已经入队
    KVS_REPL_CLOSE,     // 协议或发送错误，由网络层关闭连接
};

// 处理已分帧且无内嵌 NUL 的命令。首次升级成功后保存 output，直至解绑。
enum kvs_repl_dispatch kvs_repl_dispatch(struct kvs_repl_peer **peer,
                                        struct kvs_repl_output output,
                                        char **tokens, size_t count);
// 解绑后不再使用该连接的输出回调，调用方须清空自己保存的会话指针。
void kvs_repl_detach(struct kvs_repl_peer *peer);

// 只在本地写入和日志追加成功后调用，不等待对端确认。
void kvs_repl_feed(const char *command, const char *key, const char *value);

// 从节点每次建连用保留的进度请求同步，入队成功返回 0，失败返回 -1。
int kvs_repl_request_sync(struct kvs_repl_output upstream);

// 仅从节点调用。处理上游输入，成功返回 0，出错返回 -1 并要求断开。
// consumed 只统计已处理的完整帧。半帧由调用方保留，下一次从半帧开头重新传入。
// 输入须可写，内层命令会就地补字符串结束符。输出缓冲须与输入分离。
int kvs_repl_consume(char *data, size_t length, size_t *consumed,
                     struct kvs_repl_output upstream);

#endif
