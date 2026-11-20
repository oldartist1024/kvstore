/*
 * 文件职责：使用 liburing/io_uring 实现的异步 TCP 服务端示例。
 *
 * 通过 SQE 提交 accept/recv/send 请求；内核完成操作后产生 CQE；
 * 主循环读取 CQE.user_data 中保存的 fd 与事件类型，再决定后续提交什么 IO。
 *
 * 这是 IO 完成驱动的示例，不是事务管理器。当前实现仍是单个事件处理循环，
 * 并且所有连接共用同一组 buffer/response，多个异步请求并发时会发生缓冲区竞争；
 * 本次注释不修改原有实现。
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

extern int kvs_protocol(char *msg, int length, char *response);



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
#define BUFFER_LENGTH		1024

/* 从 sockfd 异步接收数据：准备一个 recv SQE，并把 READ 类型上下文写入 user_data。 */
int set_event_recv(struct io_uring *ring, int sockfd,
				      void *buf, size_t len, int flags) {

	/* 从 SQ 环获取一个空闲提交项；实际工程还应检查是否返回 NULL。 */
	struct io_uring_sqe *sqe = io_uring_get_sqe(ring);

	struct conn_info accept_info = {
		.fd = sockfd,
		.event = EVENT_READ,
	};
	
	io_uring_prep_recv(sqe, sockfd, buf, len, flags);
	memcpy(&sqe->user_data, &accept_info, sizeof(struct conn_info));

}


/* 向 sockfd 异步发送数据：准备 send SQE，完成后通过 EVENT_WRITE 分支处理。 */
int set_event_send(struct io_uring *ring, int sockfd,
				      void *buf, size_t len, int flags) {

	struct io_uring_sqe *sqe = io_uring_get_sqe(ring);

	struct conn_info accept_info = {
		.fd = sockfd,
		.event = EVENT_WRITE,
	};
	
	io_uring_prep_send(sqe, sockfd, buf, len, flags);
	memcpy(&sqe->user_data, &accept_info, sizeof(struct conn_info));

}



/* 异步 accept：SQE 完成后，CQE.res 中保存新连接 fd（负值表示错误）。 */
int set_event_accept(struct io_uring *ring, int sockfd, struct sockaddr *addr,
					socklen_t *addrlen, int flags) {

	struct io_uring_sqe *sqe = io_uring_get_sqe(ring);

	struct conn_info accept_info = {
		.fd = sockfd,
		.event = EVENT_ACCEPT,
	};
	
	io_uring_prep_accept(sqe, sockfd, (struct sockaddr*)addr, addrlen, flags);
	memcpy(&sqe->user_data, &accept_info, sizeof(struct conn_info));

}


typedef int (*msg_handler)(char *msg, int length, char *response);
static msg_handler kvs_handler;




/*
 * io_uring 服务主循环：提交待处理 SQE -> 等待至少一个 CQE -> 批量取完成事件 -> 分发。
 * ACCEPT 完成后重新投递 accept 并为新 fd 投递 recv；READ 完成后执行业务协议并投递 send；
 * WRITE 完成后再次投递 recv。
 * 当前 buffer/response 是函数栈上的共享数组，不是每连接独立缓冲区，不能安全承载多连接并发 IO。
 */
int proactor_start(unsigned short port, msg_handler handler) {

	int sockfd = p_init_server(port);
	kvs_handler = handler;

	struct io_uring_params params;
	memset(&params, 0, sizeof(params));

	struct io_uring ring;
	io_uring_queue_init_params(ENTRIES_LENGTH, &ring, &params);

	
#if 0
	struct sockaddr_in clientaddr;	
	socklen_t len = sizeof(clientaddr);
	accept(sockfd, (struct sockaddr*)&clientaddr, &len);
#else

	struct sockaddr_in clientaddr;	
	socklen_t len = sizeof(clientaddr);
	set_event_accept(&ring, sockfd, (struct sockaddr*)&clientaddr, &len, 0);
	
#endif

	char buffer[BUFFER_LENGTH] = {0};
	char response[BUFFER_LENGTH] = {0};


	while (1) {

		/* 将已经准备好的 SQE 提交给内核执行；一次提交可以包含多个异步操作。 */
		io_uring_submit(&ring);


		struct io_uring_cqe *cqe;
		/* 至少等待一个完成事件；下面再批量 peek CQE，减少逐个取事件的开销。 */
		io_uring_wait_cqe(&ring, &cqe);

		struct io_uring_cqe *cqes[128];
		int nready = io_uring_peek_batch_cqe(&ring, cqes, 128);  // epoll_wait

		int i = 0;
		for (i = 0;i < nready;i ++) {

			struct io_uring_cqe *entries = cqes[i];
			/* 从 CQE.user_data 还原提交请求时附带的 fd 与事件类型。 */
			struct conn_info result;
			memcpy(&result, &entries->user_data, sizeof(struct conn_info));

			if (result.event == EVENT_ACCEPT) {

				set_event_accept(&ring, sockfd, (struct sockaddr*)&clientaddr, &len, 0);
				//printf("set_event_accept\n"); //

				int connfd = entries->res;

				set_event_recv(&ring, connfd, buffer, BUFFER_LENGTH, 0);

				
			} else if (result.event == EVENT_READ) {  //

				int ret = entries->res;

				if (ret == 0) {
					close(result.fd);
				} else if (ret > 0) {
					
					//int kvs_protocol(char *msg, int length, char *response);
					ret = kvs_handler(buffer, ret, response);
					
					set_event_send(&ring, result.fd, response, ret, 0);
				}
			}  else if (result.event == EVENT_WRITE) {
  //

				int ret = entries->res;
				//printf("set_event_send ret: %d, %s\n", ret, buffer);

				set_event_recv(&ring, result.fd, buffer, BUFFER_LENGTH, 0);
				
			}
			
		}

		/* 标记本轮 nready 个 CQE 已消费，释放 CQ 环中的对应槽位。 */
		io_uring_cq_advance(&ring, nready);
	}

}


