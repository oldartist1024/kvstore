// 每条连接一个 NtyCo 协程。用同一个就绪队列驱动读和写，避免只等待 recv
// 的下游无法被其他连接上的写命令唤醒。业务回调完成后才让出共享栈。
#include "internal.h"
#include "nty_coroutine.h"

// 挂在 connection->backend 上的协程包装：把本轮 epoll 就绪位传递给恢复运行的协程。
struct task {
    nty_coroutine *co;       // 该连接专属的 NtyCo 协程句柄
    bool readable, writable; // 本轮唤醒时由 epoll 传入的可读/可写就绪状态
};
static nty_schedule *scheduler;
// NtyCo 的调度器销毁函数由 nty_schedule.c 提供，原头文件未声明。
extern void nty_schedule_free(nty_schedule *sched);

// 协程主循环：先执行一次收发，若输出尚未排空则挂起等待后续可写/可读事件，排空后再挂起等待下批请求。
static void serve_connection(void *context) {
    struct connection *c = context;
    struct task *task = c->backend;
    for (;;) {
        connection_ready(c, task->readable, true);
        while (!c->failed && c->output.size) {
            nty_coroutine_yield(task->co);
            connection_ready(c, task->readable, task->writable);
        }
        nty_coroutine_yield(task->co);
    }
}

// 供 reactor.c 在 KVS_USE_COROUTINES 模式下调用：懒创建连接协程并立即恢复其执行一轮。
void coroutine_dispatch(struct connection *c, bool readable, bool writable) {
    // 1. 首次收到事件时创建协程；移出 NtyCo 默认 ready 队列，改由共享 epoll 精确手动 resume。
    struct task *task = c->backend;
    if (!task) {
        task = calloc(1, sizeof(*task));
        if (!task || nty_coroutine_create(&task->co, serve_connection, c) != 0) {
            free(task);
            c->failed = true;
            connection_schedule(c);
            return;
        }
        scheduler = task->co->sched;
        TAILQ_REMOVE(&scheduler->ready, task->co, ready_next);
        c->backend = task;
    }

    // 2. 更新本轮就绪标志并切入协程执行，待协程 yield 后返回事件循环。
    task->readable = readable;
    task->writable = writable;
    nty_coroutine_resume(task->co);
}

// 批次结束时协程已经挂起，栈上没有待释放的业务资源。
void coroutine_release(struct connection *c) {
    struct task *task = c->backend;
    if (task) nty_coroutine_free(task->co);
    free(task);
}
void coroutine_shutdown(void) {
    if (scheduler) nty_schedule_free(scheduler);
    scheduler = NULL;
}
