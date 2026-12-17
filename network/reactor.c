// 水平触发。普通后端直接处理就绪，NtyCo 后端恢复该连接的协程。
#include "internal.h"
#include <sys/epoll.h>
static int poller;

// 创建 epoll 实例（EPOLL_CLOEXEC 防止子进程继承）。
int backend_init(void) {
    poller = epoll_create1(EPOLL_CLOEXEC);
    return poller < 0 ? -1 : 0;
}

// 按连接当前状态刷新 epoll 监听位：先尝试 MOD，尚未注册（ENOENT）时再 ADD。
int backend_update(struct connection *c) {
    struct epoll_event ev = {.data.ptr = c};
    if (can_receive(c)) ev.events |= EPOLLIN;
    // 只在异步建连或存在待发数据时监听 EPOLLOUT，防止空闲连接持续触发可写导致 CPU 空转。
    if (c->connecting || c->output.size) ev.events |= EPOLLOUT;
    if (epoll_ctl(poller, EPOLL_CTL_MOD, c->fd, &ev) == 0) return 0;
    if (errno != ENOENT) return -1;
    return epoll_ctl(poller, EPOLL_CTL_ADD, c->fd, &ev);
}

// 等待一批就绪事件（200ms 超时保证定期返回服务层执行 maintain），并分发给连接或协程处理。
int backend_wait(void) {
    struct epoll_event batch[256];
    int n = epoll_wait(poller, batch, 256, 200);
    if (n < 0) return errno == EINTR ? 0 : -1;
    for (int i = 0; i < n; i++) {
        struct connection *c = batch[i].data.ptr;
        unsigned events = batch[i].events;
        // 遇到 EPOLLERR/EPOLLHUP 时同时置位读写就绪，交由非阻塞 recv/send 或 SO_ERROR 统一感知并收尾。
        bool read_ready = events & (EPOLLIN | EPOLLERR | EPOLLHUP);
        bool write_ready = events & (EPOLLOUT | EPOLLERR | EPOLLHUP);
#ifdef KVS_USE_COROUTINES
        if (!c->listening) {
            coroutine_dispatch(c, read_ready, write_ready);
            continue;
        }
#endif
        connection_ready(c, read_ready, write_ready);
    }
    return 0;
}

// 公共层随后 close，内核随之注销 epoll 事件。
void backend_release(struct connection *c) {
#ifdef KVS_USE_COROUTINES
    coroutine_release(c);
#else
    (void)c;
#endif
}

void backend_shutdown(void) {
#ifdef KVS_USE_COROUTINES
    coroutine_shutdown();
#endif
    close(poller);
}
