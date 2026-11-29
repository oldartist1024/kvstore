/*
 * 文件职责：使用 liburing/io_uring 实现的异步 TCP 服务端示例。
 *
 * 通过 SQE 提交 accept/recv/send 请求；内核完成操作后产生 CQE；
 * 主循环读取 CQE.user_data 中保存的 fd 与事件类型，再决定后续提交什么 IO。
 *
 * 每条连接独立保留未收完的请求和整批响应，仍由原来的三类 CQE 推进收发。
 */

#include <stdio.h>
#include <liburing.h>
#include <netinet/in.h>
#include <string.h>
#include <unistd.h>


/* 写入 SQE.user_data 的事件类型，用于 CQE 返回后区分 accept/read/write。 */
#define EVENT_ACCEPT   	0
#define EVENT_READ		1
#define EVENT_WRITE		2

#include "server.h"



/* 每个异步请求随 SQE 一起保存的上下文；CQE 完成时可据此找回原 fd 和操作类型。 */
struct conn_info {
	int fd;
	int event;
};


/* 创建监听 socket。此处与 Reactor 一样使用传统 socket/bind/listen 建立监听端口。 */
int p_init_server(unsigned short port) {	

	int sockfd = socket(AF_INET, SOCK_STREAM, 0);	
	struct sockaddr_in serveraddr;	
	memset(&serveraddr, 0, sizeof(struct sockaddr_in));	
	serveraddr.sin_family = AF_INET;	
	serveraddr.sin_addr.s_addr = htonl(INADDR_ANY);	
	serveraddr.sin_port = htons(port);	

	if (-1 == bind(sockfd, (struct sockaddr*)&serveraddr, sizeof(struct sockaddr))) {		
		perror("bind");		
		return -1;	
	}	

	listen(sockfd, 10);
	
	return sockfd;
}



#define ENTRIES_LENGTH		1024
#define CONNECTION_SIZE		1024

/* 从 sockfd 异步接收数据：准备一个 recv SQE，并把 READ 类型上下文写入 user_data。 */
int set_event_recv(struct io_uring *ring, int sockfd,
				      void *buf, size_t len, int flags) {

	/* 为接下来的 IO 取得提交项。 */
	struct io_uring_sqe *sqe = io_uring_get_sqe(ring);
	if (!sqe) return -1;

	struct conn_info accept_info = {
		.fd = sockfd,
		.event = EVENT_READ,
	};
	
	io_uring_prep_recv(sqe, sockfd, buf, len, flags);
	memcpy(&sqe->user_data, &accept_info, sizeof(struct conn_info));
	return 0;

}


/* 向 sockfd 异步发送数据：准备 send SQE，完成后通过 EVENT_WRITE 分支处理。 */
int set_event_send(struct io_uring *ring, int sockfd,
				      void *buf, size_t len, int flags) {

	struct io_uring_sqe *sqe = io_uring_get_sqe(ring);
	if (!sqe) return -1;

	struct conn_info accept_info = {
		.fd = sockfd,
		.event = EVENT_WRITE,
	};
	
	io_uring_prep_send(sqe, sockfd, buf, len, flags);
	memcpy(&sqe->user_data, &accept_info, sizeof(struct conn_info));
	return 0;

}



/* 异步 accept：SQE 完成后，CQE.res 中保存新连接 fd（负值表示错误）。 */
int set_event_accept(struct io_uring *ring, int sockfd, struct sockaddr *addr,
					socklen_t *addrlen, int flags) {

	struct io_uring_sqe *sqe = io_uring_get_sqe(ring);
	if (!sqe) return -1;

	struct conn_info accept_info = {
		.fd = sockfd,
		.event = EVENT_ACCEPT,
	};
	
	io_uring_prep_accept(sqe, sockfd, (struct sockaddr*)addr, addrlen, flags);
	memcpy(&sqe->user_data, &accept_info, sizeof(struct conn_info));
	return 0;

}


static msg_handler kvs_handler;




/*
 * io_uring 服务主循环：提交待处理 SQE -> 等待至少一个 CQE -> 批量取完成事件 -> 分发。
 * ACCEPT 为新连接投递 recv；READ 累积半行并解析整批命令，再投递 send；
 * WRITE 续发剩余数据，发完后继续 recv。
 * port 指定监听端口，handler 处理去掉行尾的单条命令并生成响应。
 * 每条连接同一时间只安排一个读或写，避免内核使用缓冲区时被业务覆盖。
 * 当前约定整批响应能够放入固定写缓冲区，启动或 IO 失败时清理并返回 -1。
 */
int proactor_start(unsigned short port, msg_handler handler) {

	int sockfd = p_init_server(port);
	if (sockfd < 0) return -1;
	kvs_handler = handler;

	// 清零可选参数，使用默认方式创建提交队列和完成队列。
	struct io_uring_params params;
	memset(&params, 0, sizeof(params));

	struct io_uring ring;
	if (io_uring_queue_init_params(ENTRIES_LENGTH, &ring, &params) < 0) {
		close(sockfd);
		return -1;
	}

	
#if 0
	struct sockaddr_in clientaddr;	
	socklen_t len = sizeof(clientaddr);
	accept(sockfd, (struct sockaddr*)&clientaddr, &len);
#else

	struct sockaddr_in clientaddr;	
	socklen_t len = sizeof(clientaddr);
	// 准备第一份 accept SQE，进入循环后由 submit 提交给内核。
	set_event_accept(&ring, sockfd, (struct sockaddr*)&clientaddr, &len, 0);
	
#endif

	// 按 fd 独立保存半行和响应。static 使异步 IO 使用的缓冲区在整个服务期间有效。
	// 本函数按单个服务实例使用，客户端 fd 必须小于 CONNECTION_SIZE。
	static struct conn clients[CONNECTION_SIZE];
	memset(clients, 0, sizeof(clients));


	while (1) {

		/* 将已经准备好的 SQE 提交给内核执行；一次提交可以包含多个异步操作。 */
		if (io_uring_submit(&ring) < 0) break;


		struct io_uring_cqe *cqe;
		/* 等待至少一个 IO 完成。wait 不消费 CQE，后面的 peek 仍能取到它。 */
		int wait_result = io_uring_wait_cqe(&ring, &cqe);
		if (wait_result == -EINTR) continue;
		if (wait_result < 0) break;

		// 一次取出最多 128 个完成事件，逐个处理后再统一推进 CQ。
		struct io_uring_cqe *cqes[128];
		int nready = io_uring_peek_batch_cqe(&ring, cqes, 128);  // epoll_wait

		int i = 0;
		for (i = 0;i < nready;i ++) {

			struct io_uring_cqe *entries = cqes[i];
			/* 从 CQE.user_data 还原提交请求时附带的 fd 与事件类型。 */
			struct conn_info result;
			memcpy(&result, &entries->user_data, sizeof(struct conn_info));

			if (result.event == EVENT_ACCEPT) {
				// 普通 accept SQE 每次只接入一个连接，完成后要准备下一次 accept。
				// 这里准备的 SQE 会在下一轮循环开头统一提交。
				len = sizeof(clientaddr);
				if (set_event_accept(&ring, sockfd, (struct sockaddr*)&clientaddr, &len, 0) < 0)
					goto cleanup;

				// 当前 accept 的 CQE.res 是新客户端 fd，失败时是负错误码。
				int connfd = entries->res;
				if (connfd < 0) continue;
				// fd 直接作为连接表下标，超出范围时关闭，避免数组越界。
				if (connfd >= CONNECTION_SIZE) {
					close(connfd);
					continue;
				}
				// fd 可能被系统复用，先清除旧状态，再为新连接准备首次接收。
				struct conn *c = &clients[connfd];
				memset(c, 0, sizeof(*c));
				c->fd = connfd;
				if (set_event_recv(&ring, connfd, c->rbuffer, BUFFER_LENGTH, 0) < 0)
					goto cleanup;

			} else if (result.event == EVENT_READ) {
				struct conn *c = &clients[result.fd];
				// recv 已由内核完成，res 是本次追加收到的字节数。
				int ret = entries->res;
				int ready = 0;
				if (ret > 0) {
					c->rlength += ret;
					// 一次处理全部完整行，把响应拼进 wbuffer，末尾半行留在 rbuffer。
					// ready 为 1 表示有响应，0 表示等更多数据，-1 表示请求过长。
					ready = kvs_stream_next(c, kvs_handler);
				}
				// res 为 0 表示对端关闭。EINTR/EAGAIN 可重新投递，其他错误关闭连接。
				if (ready < 0 || (ret <= 0 && ret != -EINTR && ret != -EAGAIN)) {
					close(result.fd);
					// 清除在用标记，统一清理时不再关闭这个 fd。
					c->fd = 0;
				// 完整命令已执行，将整批响应交给异步 send。
				} else if (ready > 0) {
					if (set_event_send(&ring, result.fd, c->wbuffer, c->wlength, MSG_NOSIGNAL) < 0)
						goto cleanup;
				// 没有完整命令时，从现有半行末尾追加，接收长度限于剩余空间。
				} else {
					if (set_event_recv(&ring, result.fd, c->rbuffer + c->rlength,
					                   BUFFER_LENGTH - c->rlength, 0) < 0)
						goto cleanup;
				}

			} else if (result.event == EVENT_WRITE) {
				struct conn *c = &clients[result.fd];
				int ret = entries->res;
				// res 是这次实际发送的字节数。可重试错误会保留原缓冲区再提交。
				if (ret <= 0 && ret != -EINTR && ret != -EAGAIN) {
					close(result.fd);
					c->fd = 0;
					continue;
				}
				// 一次 send 可能只发出部分字节。CQE 返回后才可移动缓冲区，
				// 把未发送的数据放到开头，wlength 记录剩余长度。
				if (ret > 0) {
					c->wlength -= ret;
					memmove(c->wbuffer, c->wbuffer + ret, c->wlength);
				}
				// 尚有响应就续发；全部发完才再次接收，避免覆盖待发数据。
				if (c->wlength > 0) {
					if (set_event_send(&ring, result.fd, c->wbuffer, c->wlength, MSG_NOSIGNAL) < 0)
						goto cleanup;
				} else {
					if (set_event_recv(&ring, result.fd, c->rbuffer + c->rlength,
					                   BUFFER_LENGTH - c->rlength, 0) < 0)
						goto cleanup;
				}
			}
		}

		/* 标记本轮 nready 个 CQE 已消费，释放 CQ 环中的对应槽位。 */
		io_uring_cq_advance(&ring, nready);
	}

cleanup:
	// 先退出 ring，再关闭仍在用的客户端和监听 socket。
	// 缓冲区属于 static 连接表，清理时无需逐项释放。
	io_uring_queue_exit(&ring);
	for (int fd = 0; fd < CONNECTION_SIZE; ++fd) {
		if (clients[fd].fd) close(fd);
	}
	close(sockfd);
	return -1;
}


