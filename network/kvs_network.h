#pragma once
#include <stdbool.h>
#include <stddef.h>

struct connection;

// 单线程运行。open 为每条连接创建独立会话，返回 NULL 表示拒绝。
// receive 借用可写输入，返回消费字节数，未消费的尾部由网络层保留。
// 返回 -1 立即断开。close 只对成功创建的会话调用一次。
// maintain 在每批事件之后及空闲时调用，返回 false 请求正常停机。
struct network_callbacks {
    void *(*open)(struct connection *connection, bool outbound);
    ptrdiff_t (*receive)(void *session, char *data, size_t length);
    void (*close)(void *session);
    bool (*maintain)(void);
};

// 阻塞运行至请求停机或后端失败。返回前关闭所有连接，正常返回 0，失败返回 -1。
int network_run(unsigned short port, const struct network_callbacks *callbacks);
// 发起非阻塞建连。成功返回借用的连接，失败返回 NULL。
// 异步失败时也会调用 closed，供发起者清除连接引用。
struct connection *network_connect(const char *host, unsigned short port, void (*closed)(void));
// 同步复制并安排发送。context 必须是有效连接。失败返回 -1，并安排排空后关闭。
// 广播期间不会同步销毁会话，调用方返回后可释放原始数据。
int connection_send(void *context, const char *data, size_t length);
// 停止接收，发送完已排队数据后关闭。
void connection_finish(void *context);
// 切换为双向流，发送队列尚未排空时仍接收对端数据。
void connection_enable_duplex(struct connection *connection);
