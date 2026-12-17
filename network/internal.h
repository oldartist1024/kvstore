#pragma once
#include "kvs_network.h"
#include <sys/socket.h>
#include <errno.h>
#include <stdlib.h>
#include <unistd.h>

// 动态字节缓冲区，用于连接输入半包缓存与待发送输出队列。
struct buffer {
    char *data;            // 堆分配字节数组指针
    size_t size, capacity; // size 为当前有效字节数，capacity 为已分配容量
};

// 单条 TCP 连接的统一网络上下文，由 connection.c 管理生命周期，各后端共用。
struct connection {
    int fd;
    bool listening;   // 监听套接字只接受新连接
    bool connecting;  // 主动建连尚未确认结果
    bool draining;    // 不再接收，待输出排空后关闭
    bool failed;      // 本批结束时直接销毁
    bool duplex;      // 输出未排空时仍可读

    void *session;                   // 上层业务会话句柄（由 app->open 返回，app->close 释放）
    void (*closed)(void);            // 可选断连通知回调（供主动建连方清空连接引用）
    struct buffer input, output;     // input 存未消费半包，output 存待发送字节流
    size_t sent;                     // output 中已发送的前缀长度
    // 同一批事件只安排一次更新。回调返回前始终保留连接和发送缓冲。
    bool scheduled;                  // 是否已在 pending 链表中排队，防止重复入队
    struct connection *pending;      // 等待刷新事件的单链表
    struct connection *next, *prev;  // 全部连接的双链表
    void *backend;                   // 由后端持有的协程（ntyco）或未完成请求（proactor）
};

// 判断当前连接是否具备继续接收数据的条件。
static inline bool can_receive(const struct connection *c) {
    return !c->connecting && !c->draining && (c->duplex || !c->output.size);
}
// 处理监听、异步建连和普通连接的就绪事件。协程也使用同一套非阻塞读写规则。
void connection_ready(struct connection *c, bool readable, bool writable);
// 收到数据后追加到半包，并交给会话。失败设置 failed，由批次结束统一回收。
void connection_receive(struct connection *c, const char *data, size_t length);
void connection_schedule(struct connection *c);

// 各后端实现同一套批次接口。update 注册新连接或刷新读写需求。
// release 在连接销毁前调用，shutdown 在全部连接释放后调用。
int backend_init(void);
int backend_update(struct connection *c);
int backend_wait(void);
void backend_release(struct connection *c);
void backend_shutdown(void);
#ifdef KVS_USE_COROUTINES
void coroutine_dispatch(struct connection *c, bool readable, bool writable);
void coroutine_release(struct connection *c);
void coroutine_shutdown(void);
#endif
