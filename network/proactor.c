// io_uring 完成驱动。每条连接最多一个接收和一个发送请求。
// 请求拥有独立缓冲，业务层追加输出导致 realloc 时不会移动内核正在使用的字节。
#include "internal.h"
#include <liburing.h>
#include <poll.h>
#include <fcntl.h>
#include <string.h>

// 异步 I/O 操作类型：WAIT_SOCKET 用于监听/建连就绪通知，RECEIVE/SEND 由内核直接搬运数据。
enum operation { WAIT_SOCKET, RECEIVE, SEND };
// 单次提交给 io_uring 的在途请求（柔性数组 data[] 独立持有本次内核读写缓冲区）。
struct request {
    struct connection *owner;    // 所属连接；连接提前关闭时置为 NULL，完成时仅静默释放请求
    enum operation op;           // 本次请求类型
    struct request *prev, *next; // 挂入全局 requests 双链表，供停机统一清理
    char data[];                 // 独立收发缓冲区，避免业务层 realloc 移动内核正在访问的内存
};
// 挂在 connection->backend 上的每连接在途状态（同一连接最多并发 1 读 + 1 写请求）。
struct inflight {
    bool prepared;               // 是否已清除 O_NONBLOCK 以便内核挂起等待数据
    struct request *read, *write;// 当前在途的读/等待请求与写请求指针
};
static struct io_uring ring;
static struct request *requests;

// 请求可能晚于连接关闭才完成。关闭后到达的完成通知只负责回收请求。
static void release_request(struct request *r) {
    if (r->prev)
        r->prev->next = r->next;
    else
        requests = r->next;
    if (r->next) r->next->prev = r->prev;
    free(r);
}

int backend_init(void) {
    int rc = io_uring_queue_init(1024, &ring, 0);
    if (rc < 0) errno = -rc;
    return rc;
}

// 分配独立请求缓冲、申请 SQE 并按 op 类型填充 poll/send/recv 提交项。
static int prepare_request(struct connection *c, enum operation op, struct request **slot) {
    // 1. 按操作类型计算独立缓冲区大小并分配请求对象（单次发送上限 16KB）。
    size_t size = op == WAIT_SOCKET ? 0 : 16384;
    if (op == SEND && size > c->output.size - c->sent) size = c->output.size - c->sent;
    struct request *r = malloc(sizeof(*r) + size);
    if (!r) return -1;

    // 2. 获取 SQE；若提交队列已满则先刷一次 io_uring_submit 再重试获取。
    struct io_uring_sqe *sqe = io_uring_get_sqe(&ring);
    if (!sqe && io_uring_submit(&ring) >= 0) sqe = io_uring_get_sqe(&ring);
    if (!sqe) {
        free(r);
        return -1;
    }

    // 3. 登记进全局在途链表与连接槽位，并填充具体 io_uring 操作与 user_data。
    *r = (struct request){.owner = c, .op = op, .next = requests};
    if (requests) requests->prev = r;
    requests = *slot = r;
    if (op == WAIT_SOCKET)
        io_uring_prep_poll_add(sqe, c->fd, c->listening ? POLLIN : POLLOUT);
    else if (op == SEND) {
        memcpy(r->data, c->output.data + c->sent, size);
        io_uring_prep_send(sqe, c->fd, r->data, size, MSG_NOSIGNAL);
    } else
        io_uring_prep_recv(sqe, c->fd, r->data, size, 0);
    io_uring_sqe_set_data(sqe, r);
    return 0;
}

// 为连接补齐缺少的在途读/写 SQE（建连完成后清除 O_NONBLOCK，让内核阻塞等待实际数据避免空转 -EAGAIN）。
int backend_update(struct connection *c) {
    // 1. 懒分配每连接的 inflight 状态。
    struct inflight *io = c->backend;
    if (!io) {
        io = c->backend = calloc(1, sizeof(*io));
        if (!io) return -1;
    }

    // 2. 建连完成后清除 O_NONBLOCK，避免 io_uring_prep_recv 在无数据时立即返回 -EAGAIN。
    if (!c->listening && !c->connecting && !io->prepared) {
        int flags = fcntl(c->fd, F_GETFL);
        if (flags < 0 || fcntl(c->fd, F_SETFL, flags & ~O_NONBLOCK) < 0) return -1;
        io->prepared = true;
    }

    // 3. 按需提交监听/建连 poll、异步接收或异步发送请求。
    if (!io->read && (c->connecting || can_receive(c))) {
        enum operation op = c->listening || c->connecting ? WAIT_SOCKET : RECEIVE;
        if (prepare_request(c, op, &io->read) < 0) return -1;
    }
    if (!io->write && c->output.size) return prepare_request(c, SEND, &io->write);
    return 0;
}

// 处理单条已完成的 CQE：清除在途槽位、登记重调度，再按 op 类型推进建连、接收或发送进度。
static void complete_request(struct request *r, int result) {
    // 1. 若连接已提前释放（owner == NULL），直接忽略结果，由外层回收请求内存。
    struct connection *c = r->owner;
    if (!c) return;
    struct inflight *io = c->backend;
    if (r->op == SEND)
        io->write = NULL;
    else
        io->read = NULL;
    connection_schedule(c);

    // 2. 过滤可重试错误（EINTR/EAGAIN），其他负错误码标记连接失败。
    if (c->failed || result == -EINTR || result == -EAGAIN) return;
    if (result < 0) {
        c->failed = true;
        return;
    }

    // 3. 按操作类型分发完成结果：WAIT_SOCKET 走就绪回调，RECEIVE 交付数据，SEND 推进已发偏移。
    if (r->op == WAIT_SOCKET)
        connection_ready(c, c->listening, c->connecting);
    else if (r->op == RECEIVE) {
        if (!result)
            connection_finish(c);
        else if (!c->draining)
            connection_receive(c, r->data, result);
    } else if (!result)
        c->failed = true;
    else {
        c->sent += result;
        if (c->sent == c->output.size) c->sent = c->output.size = 0;
    }
}

// 每批先提交上轮准备的请求，再等待首个完成事件。空闲超时后也交还控制权给服务层。
int backend_wait(void) {
    struct __kernel_timespec timeout = {.tv_nsec = 200000000};
    struct io_uring_cqe *event;
    int rc = io_uring_submit(&ring);
    if (rc < 0) return rc == -EINTR ? 0 : -1;
    rc = io_uring_wait_cqe_timeout(&ring, &event, &timeout);
    if (rc < 0) return rc == -ETIME || rc == -EINTR ? 0 : -1;
    do {
        struct request *r = io_uring_cqe_get_data(event);
        complete_request(r, event->res);
        release_request(r);
        io_uring_cqe_seen(&ring, event);
    } while (!io_uring_peek_cqe(&ring, &event));
    return 0;
}

// shutdown 唤醒未完成的收发。先断开请求对连接的引用，防止 fd 复用后误投递。
void backend_release(struct connection *c) {
    struct inflight *io = c->backend;
    if (!io) return;
    if (io->read) io->read->owner = NULL;
    if (io->write) io->write->owner = NULL;
    shutdown(c->fd, SHUT_RDWR);
    free(io);
}
void backend_shutdown(void) {
    io_uring_queue_exit(&ring);
    while (requests) release_request(requests);
}
