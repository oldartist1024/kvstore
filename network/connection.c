#define _GNU_SOURCE
#include "internal.h"
#include <netdb.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

// 全局网络层状态（单线程事件循环）：管理监听连接头节点、应用回调表与待刷新连接单链表。
static struct connection listener;            // 监听套接字兼作全部活跃连接双链表的哨兵头节点
static const struct network_callbacks *app;   // 业务层注册的 open/receive/close/maintain 回调表
static struct connection *pending;            // 本批事件中状态变化、需调用 backend_update 的连接队列

// 向动态字节缓冲末尾追加数据：按 2 倍扩容且带溢出保护，扩容失败时保留原数据不泄漏。
static int append_bytes(struct buffer *b, const char *data, size_t length) {
    // 1. 防止 size + length 整数溢出，按需倍增扩容缓冲区。
    if (length > SIZE_MAX - b->size) return -1;
    size_t needed = b->size + length;
    if (needed > b->capacity) {
        size_t capacity = b->capacity ? b->capacity : 4096;
        while (capacity < needed) capacity = capacity > SIZE_MAX / 2 ? needed : capacity * 2;
        char *p = realloc(b->data, capacity);
        if (!p) return -1;
        b->data = p;
        b->capacity = capacity;
    }

    // 2. 追加有效字节并推进有效长度。
    if (length) memcpy(b->data + b->size, data, length);
    b->size = needed;
    return 0;
}

// 将连接加入 pending 队列，等待本批事件结束后统一由 update_connections() 刷新后端监听状态或销毁。
void connection_schedule(struct connection *c) {
    if (c->scheduled) return;
    c->scheduled = true;
    c->pending = pending;
    pending = c;
}

// 开启全双工模式（用于主从复制链路）：允许在待发送队列未排空时继续接收对端帧。
void connection_enable_duplex(struct connection *c) { c->duplex = true; }

// 进入排空关闭态：停止继续接收新数据，待已有 output 全部发出后再销毁连接。
void connection_finish(void *context) {
    struct connection *c = context;
    c->draining = true;
    connection_schedule(c);
}

// 将待发送字节复制到连接的 output 队列并安排后端可写调度；失败时转入排空关闭。
int connection_send(void *context, const char *data, size_t length) {
    struct connection *c = context;
    if (c->draining || c->failed) return -1;

    // 1. 若已发送前缀达到未发部分长度，先压缩前移释放头部空间，避免持续推送时缓冲区无限膨胀。
    if (c->sent && c->sent >= c->output.size - c->sent) {
        c->output.size -= c->sent;
        memmove(c->output.data, c->output.data + c->sent, c->output.size);
        c->sent = 0;
    }

    // 2. 追加待发字节并登记调度，唤醒后端注册可写事件（或提交异步写请求）。
    if (append_bytes(&c->output, data, length) < 0) {
        connection_finish(c);
        return -1;
    }
    connection_schedule(c);
    return 0;
}

// 创建新连接并挂入全局双链表：被动连接立即创建业务会话，主动连接待握手确认后再创建。
static struct connection *add_connection(int fd, bool outbound) {
    // 1. 分配连接上下文并头插挂入以 listener 为哨兵的全局连接双链表（供停机统一清理）。
    struct connection *c = calloc(1, sizeof(*c));
    if (!c) {
        close(fd);
        return NULL;
    }
    c->fd = fd;
    c->connecting = outbound;
    c->prev = &listener;
    c->next = listener.next;
    if (c->next) c->next->prev = c;
    listener.next = c;

    // 2. 被动接入连接立即创建会话；标记入队等待本批结束前向后端注册事件。
    if (!outbound) {
        c->session = app->open(c, false);
        if (!c->session) c->failed = true;
    }
    connection_schedule(c);
    return c;
}

// 发起非阻塞 TCP 连接（同步解析域名）：即使 connect 立即成功，也延后到下批可写事件统一创建会话。
struct connection *network_connect(const char *host, unsigned short port, void (*closed)(void)) {
    // 1. 通过 getaddrinfo 解析目标地址（支持 IPv4/IPv6 与域名，AI_ADDRCONFIG 过滤本机不支持的地址族）。
    char service[6];
    snprintf(service, sizeof(service), "%u", (unsigned)port);
    struct addrinfo hints = {
        .ai_family = AF_UNSPEC, .ai_flags = AI_ADDRCONFIG, .ai_socktype = SOCK_STREAM};
    struct addrinfo *addresses;
    if (getaddrinfo(host, service, &hints, &addresses)) return NULL;

    // 2. 依次尝试候选地址，创建非阻塞 socket 并发起 connect；成功或 EINPROGRESS 即登记为主动连接。
    struct connection *c = NULL;
    for (struct addrinfo *ai = addresses; ai; ai = ai->ai_next) {
        int fd = socket(ai->ai_family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (fd < 0) continue;
        if (!connect(fd, ai->ai_addr, ai->ai_addrlen) || errno == EINPROGRESS) {
            c = add_connection(fd, true);
            if (c) c->closed = closed;
            break;
        }
        close(fd);
    }
    freeaddrinfo(addresses);
    return c;
}

// 彻底销毁连接：按“释放后端状态 -> 关闭业务会话 -> 回调通知 -> 关 fd 并摘链释放内存”逆序清理。
static void destroy_connection(struct connection *c) {
    backend_release(c);
    if (c->session) app->close(c->session);
    if (c->closed) c->closed();
    close(c->fd);
    c->prev->next = c->next;
    if (c->next) c->next->prev = c->prev;
    free(c->input.data);
    free(c->output.data);
    free(c);
}

// 将刚收到的字节追加到输入缓冲，交由业务会话消费完整帧，并前移保留末尾半包。
void connection_receive(struct connection *c, const char *data, size_t length) {
    // 1. 追加新字节到 input 缓冲。
    struct buffer *in = &c->input;
    if (append_bytes(in, data, length) < 0) {
        c->failed = true;
        return;
    }

    // 2. 交由应用层消费并校验消费字节数合法性；异常则返回并标记 failed，留待批次末尾统一销毁。
    ptrdiff_t used = app->receive(c->session, in->data, in->size);
    if (used < 0 || (size_t)used > in->size) {
        c->failed = true;
        return;
    }

    // 3. 保留未消费的半包尾部，前移至缓冲起始处等待下次拼接。
    in->size -= used;
    if (in->size && used) memmove(in->data, in->data + used, in->size);
}

// 非阻塞读取一次。对端半关闭时先发完队列，暂时不可读则保留当前状态。
static void read_socket(struct connection *c) {
    char data[16384];
    ssize_t n = recv(c->fd, data, sizeof(data), MSG_DONTWAIT);
    if (n > 0)
        connection_receive(c, data, n);
    else if (!n)
        connection_finish(c);
    else if (errno != EINTR && errno != EAGAIN)
        c->failed = true;
}

// 短写只前移偏移量，等下一次可写通知继续发送。
static void write_socket(struct connection *c) {
    ssize_t n = send(c->fd, c->output.data + c->sent, c->output.size - c->sent,
                     MSG_NOSIGNAL | MSG_DONTWAIT);
    if (n > 0) {
        c->sent += n;
        if (c->sent == c->output.size) c->sent = c->output.size = 0;
    } else if (!n || (errno != EINTR && errno != EAGAIN))
        c->failed = true;
}

// 统一分发就绪事件：按“监听 accept -> 异步建连确认 -> 普通非阻塞收发”处理，每次最多收发一批防饿死其他连接。
void connection_ready(struct connection *c, bool readable, bool writable) {
    // 无论本轮结果如何，先登记 pending，确保本批结束后刷新后端关注事件或清理失效连接。
    connection_schedule(c);

    // 1. 监听套接字：accept4 一步设置非阻塞与 CLOEXEC，接纳新客户端连接。
    if (c->listening) {
        int fd = accept4(c->fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd >= 0)
            add_connection(fd, false);
        else if (errno != EINTR && errno != EAGAIN && errno != ECONNABORTED)
            c->failed = true;
        return;
    }

    // 2. 主动建连中的套接字：通过 SO_ERROR 确认三次握手结果，成功后才创建上游复制会话。
    if (c->connecting) {
        int error = 0;
        socklen_t size = sizeof(error);
        c->connecting = false;
        // 非阻塞 connect 失败也会触发可写事件，必须用 getsockopt(SO_ERROR) 检查真实错误码。
        if (getsockopt(c->fd, SOL_SOCKET, SO_ERROR, &error, &size) < 0 || error) {
            c->failed = true;
            return;
        }
        c->session = app->open(c, true);
        if (!c->session) c->failed = true;
        return;
    }

    // 3. 普通已建立连接：先读后写，避免本轮刚生成的响应多等一轮才发送。
    if (readable && !c->draining) read_socket(c);
    if (writable && !c->failed && c->sent < c->output.size) write_socket(c);
}

// 批次间隙统一结算 pending 队列：销毁失败/排空完毕的连接，或通知后端更新监听事件。
// 只在批次之间释放连接，保证同批次事件遍历和主从广播期间所有连接指针保持有效。
static int update_connections(void) {
    while (pending) {
        struct connection *c = pending;
        pending = c->pending;
        c->scheduled = false;
        if (c->failed || (c->draining && !c->output.size) || backend_update(c) < 0) {
            if (c->listening) return -1;
            destroy_connection(c);
        }
    }
    return 0;
}

// 网络层主入口：创建监听套接字 -> 初始化后端 -> 循环执行维护/刷新/等待 -> 停机时彻底释放全部连接与后端。
int network_run(unsigned short port, const struct network_callbacks *callbacks) {
    // 1. 创建非阻塞监听套接字，开启 SO_REUSEADDR 避免服务重启时被 TIME_WAIT 端口占用阻塞。
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    int reuse = 1;
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(port)};
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) < 0 ||
        bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(fd, SOMAXCONN) < 0 ||
        backend_init() < 0) {
        perror("network startup");
        close(fd);
        return -1;
    }

    // 2. 绑定业务回调并注册监听连接进入首轮调度。
    app = callbacks;
    listener = (struct connection){.fd = fd, .listening = true};
    connection_schedule(&listener);

    // 3. 事件主循环：每轮依次检查服务维护（停机/快照/重连）-> 刷新连接事件 -> 阻塞等待 I/O。
    int rc = 0;
    while (app->maintain()) {
        if (update_connections() < 0 || backend_wait() < 0) {
            rc = -1;
            break;
        }
    }

    // 4. 停机清理：销毁所有活跃连接及会话，释放监听句柄并关闭底层 I/O 后端。
    pending = NULL;
    while (listener.next) destroy_connection(listener.next);
    backend_release(&listener);
    close(fd);
    backend_shutdown();
    return rc;
}
