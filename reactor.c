/*
 * 文件职责：基于 Linux epoll 的 Reactor TCP 服务器。
 *
 * Reactor 的核心是“等待 IO 就绪 -> 分发事件 -> 执行对应回调”：
 * 监听 socket 可读时执行 accept_cb；客户端 socket 可读时执行 recv_cb；
 * EPOLLIN 处理已收全的命令，EPOLLOUT 发送整理好的一批响应。
 *
 * 当前实现是单个 epoll 事件循环，没有创建工作线程；因此回调在该循环中依次执行。
 * 这不等于已经实现多线程锁，也不等于支持事务。代码保留了 HTTP/WebSocket 框架开关，
 * 本项目实际通过 ENABLE_KVSTORE 调用 kvs_handler。
 */

#include <errno.h>
#include <stdio.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>
#include <poll.h>
#include <sys/epoll.h>
#include <errno.h>
#include <sys/time.h>
#include <signal.h>
#include <sys/signalfd.h>


#include "server.h"
#include "kvstore.h"
#include "kvs_persistence.h"


/* conn_list 以 fd 直接作为下标，因此 fd 必须小于 CONNECTION_SIZE；当前没有边界检查。 */
#define CONNECTION_SIZE			1024 // 1024 * 1024

#define MAX_PORTS			20

#define TIME_SUB_MS(tv1, tv2)  ((tv1.tv_sec - tv2.tv_sec) * 1000 + (tv1.tv_usec - tv2.tv_usec) / 1000)



#if ENABLE_KVSTORE

typedef int (*msg_handler)(char *msg, int length, char *response);

static msg_handler kvs_handler;

// 准备一批响应。返回 1 表示可发送，0 表示等待读取，-1 表示应关闭连接。
int kvs_request(struct conn *c) {
	return kvs_stream_next(c, kvs_handler);
}

#endif



int accept_cb(int fd);
int recv_cb(int fd);
int send_cb(int fd);



int epfd = 0;
struct timeval begin;



/* 全局连接表：用 socket fd 作为数组下标，保存每条连接的上下文。 */
struct conn conn_list[CONNECTION_SIZE] = {0};
// fd


/*
 * 注册或修改 fd 的 epoll 关注事件。
 * flag 非零表示 EPOLL_CTL_ADD；flag 为零表示 EPOLL_CTL_MOD。
 * 这里没有检查 epoll_ctl 的返回值，实际工程中应处理失败情况。
 */
int set_event(int fd, int event, int flag) {

	if (flag) {  // non-zero add

		struct epoll_event ev;
		ev.events = event;
		ev.data.fd = fd;
		epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev);

	} else {  // zero mod

		struct epoll_event ev;
		ev.events = event;
		ev.data.fd = fd;
		epoll_ctl(epfd, EPOLL_CTL_MOD, fd, &ev);
		
	}
	

}


/* 新客户端连接建立后初始化其 conn 上下文，并把 fd 加入 epoll。 */
int event_register(int fd, int event) {

	if (fd < 0) return -1;

	conn_list[fd].fd = fd;
	conn_list[fd].recv_callback = recv_cb;
	conn_list[fd].send_callback = send_cb;

	memset(conn_list[fd].rbuffer, 0, BUFFER_LENGTH);
	conn_list[fd].rlength = 0;

	conn_list[fd].wlength = 0;

	set_event(fd, event, 1);
}


// listenfd(sockfd) --> EPOLLIN --> accept_cb
/* 监听 socket 的可读回调：accept 一个已完成握手的连接，并注册客户端 fd。 */
int accept_cb(int fd) {

	struct sockaddr_in  clientaddr;
	socklen_t len = sizeof(clientaddr);

	int clientfd = accept(fd, (struct sockaddr*)&clientaddr, &len);
	if (clientfd < 0) {
		printf("accept errno: %d --> %s\n", errno, strerror(errno));
		return -1;
	}
	
	event_register(clientfd, EPOLLIN);  // | EPOLLET

	if ((clientfd % 1000) == 0) {

		struct timeval current;
		gettimeofday(&current, NULL);

		int time_used = TIME_SUB_MS(current, begin);
		memcpy(&begin, &current, sizeof(struct timeval));
		

		//printf("accept finshed: %d, time_used: %d\n", clientfd, time_used);

	}

	return 0;
}


/*
 * 客户端 socket 的可读回调。KV 模式下保留未收全的命令，收到完整行后切到 EPOLLOUT。
 */
int recv_cb(int fd) {

	struct conn *c = &conn_list[fd];
#if !ENABLE_KVSTORE
	memset(c->rbuffer, 0, sizeof(c->rbuffer));
	c->rlength = 0;
#endif
	int count = recv(fd, c->rbuffer + c->rlength,
	                 sizeof(c->rbuffer) - c->rlength, MSG_DONTWAIT);
	//以下错误处理
	if (count < 0 && (errno == EINTR || errno == EAGAIN)) return 0;
	if (count == 0) { // disconnect
		//printf("client disconnect: %d\n", fd);
		close(fd);

		epoll_ctl(epfd, EPOLL_CTL_DEL, fd, NULL); // unfinished

		return 0;
	} else if (count < 0) { // 

		printf("count: %d, errno: %d, %s\n", count, errno, strerror(errno));
		close(fd);
		epoll_ctl(epfd, EPOLL_CTL_DEL, fd, NULL);

		return 0;
	}

	//增加需要处理的字节数
	c->rlength += count;
	//printf("RECV: %s\n", conn_list[fd].rbuffer);

#if 0 // echo

	conn_list[fd].wlength = conn_list[fd].rlength;
	memcpy(conn_list[fd].wbuffer, conn_list[fd].rbuffer, conn_list[fd].wlength);

	printf("[%d]RECV: %s\n", conn_list[fd].rlength, conn_list[fd].rbuffer);

#elif ENABLE_HTTP

	http_request(&conn_list[fd]);

#elif ENABLE_WEBSOCKET

	ws_request(&conn_list[fd]);

#elif ENABLE_KVSTORE

	int ready = kvs_request(c);
	//错误处理
	if (ready < 0) close(fd);
	if (ready <= 0) return count;

#endif


	set_event(fd, EPOLLOUT, 0);

	return count;
}


/*
 * 客户端 socket 的可写回调。续发当前批次，发完后切回 EPOLLIN。
 */
int send_cb(int fd) {

#if ENABLE_HTTP

	http_response(&conn_list[fd]);

#elif ENABLE_WEBSOCKET

	ws_response(&conn_list[fd]);

#endif

	int count = 0;

#if 0
	if (conn_list[fd].status == 1) {
		//printf("SEND: %s\n", conn_list[fd].wbuffer);
		count = send(fd, conn_list[fd].wbuffer, conn_list[fd].wlength, 0);
		set_event(fd, EPOLLOUT, 0);
	} else if (conn_list[fd].status == 2) {
		set_event(fd, EPOLLOUT, 0);
	} else if (conn_list[fd].status == 0) {

		if (conn_list[fd].wlength != 0) {
			count = send(fd, conn_list[fd].wbuffer, conn_list[fd].wlength, 0);
		}
		
		set_event(fd, EPOLLIN, 0);
	}
#else

	struct conn *c = &conn_list[fd];
	int sent = 0;
	while (sent < c->wlength) {
		count = send(fd, c->wbuffer + sent, c->wlength - sent,
		             MSG_DONTWAIT | MSG_NOSIGNAL);
		if (count < 0 && errno == EINTR) continue;
		if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			// 暂时不可写时让出事件循环，只保留未发出的部分供下次续发。
			c->wlength -= sent;
			memmove(c->wbuffer, c->wbuffer + sent, c->wlength);
			return sent;
		}
		if (count <= 0) {
			close(fd);
			return count;
		}
		sent += count;
	}

	count = sent;
	c->wlength = 0;
	set_event(fd, EPOLLIN, 0);

#endif
	//set_event(fd, EPOLLOUT, 0);

	return count;
}



/* 创建、绑定并监听一个 TCP 端口；reactor_start 会连续创建 MAX_PORTS 个监听端口。 */
int r_init_server(unsigned short port) {

	int sockfd = socket(AF_INET, SOCK_STREAM, 0);

	struct sockaddr_in servaddr;
	servaddr.sin_family = AF_INET;
	servaddr.sin_addr.s_addr = htonl(INADDR_ANY); // 0.0.0.0
	servaddr.sin_port = htons(port); // 0-1023, 

	if (-1 == bind(sockfd, (struct sockaddr*)&servaddr, sizeof(struct sockaddr))) {
		printf("bind failed: %s\n", strerror(errno));
	}

	listen(sockfd, 10);
	//printf("listen finshed: %d\n", sockfd); // 3 

	return sockfd;

}

/* 启动单线程 Reactor。handler 处理 TCP 请求。SIGQUIT 到达时在事件循环中
 * 直接保存快照，扫描期间不会分发其他请求。注册失败时返回 -1。
 */
int reactor_start(unsigned short port, msg_handler handler) {
	kvs_handler = handler;

	//快照信号的捕获
	// 阻塞默认信号处理，再把 Ctrl+\ 产生的 SIGQUIT 变成可由 epoll 读取的事件。
	sigset_t mask;
	sigemptyset(&mask);
	sigaddset(&mask, SIGQUIT);
	if (sigprocmask(SIG_BLOCK, &mask, NULL) < 0) {
		perror("sigprocmask");
		return -1;
	}

	int snapshot_fd = signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK);
	if (snapshot_fd < 0) {
		perror("signalfd");
		return -1;
	}
	epfd = epoll_create(1);
	if (epfd < 0) {
		perror("epoll_create");
		close(snapshot_fd);
		return -1;
	}
	struct epoll_event snapshot_event = {.events = EPOLLIN, .data.fd = snapshot_fd};
	if (epoll_ctl(epfd, EPOLL_CTL_ADD, snapshot_fd, &snapshot_event) < 0) {
		perror("epoll_ctl for SIGQUIT");
		close(epfd);
		close(snapshot_fd);
		return -1;
	}

	int i = 0;

	for (i = 0;i < MAX_PORTS;i ++) {
		
		int sockfd = r_init_server(port + i);
		
		conn_list[sockfd].fd = sockfd;
		conn_list[sockfd].recv_callback = accept_cb;
		
		set_event(sockfd, EPOLLIN, 1);
	}

	gettimeofday(&begin, NULL);

	while (1) { // mainloop

		struct epoll_event events[1024] = {0};
		int nready = epoll_wait(epfd, events, 1024, -1);
		if (nready < 0) {
			if (errno == EINTR) continue;
			perror("epoll_wait");
			close(snapshot_fd);
			close(epfd);
			return -1;
		}

		int i = 0;
		for (i = 0;i < nready;i ++) {

			int connfd = events[i].data.fd;
			if (connfd == snapshot_fd) {
				// 信号描述符不是 socket，不能用它索引连接表。
				struct signalfd_siginfo info;
				ssize_t length = read(snapshot_fd, &info, sizeof(info));
				if (length == sizeof(info)) save_snapshot();
				continue;
			}

#if 0
			if (events[i].events & EPOLLIN) {
				conn_list[connfd].r_action.recv_callback(connfd);
			} else if (events[i].events & EPOLLOUT) {
				conn_list[connfd].send_callback(connfd);
			}

#else 
			/* 默认采用水平触发（未设置 EPOLLET），按事件位分别分发读、写回调。 */
			if (events[i].events & EPOLLIN) {
				conn_list[connfd].recv_callback(connfd);
			} 

			if (events[i].events & EPOLLOUT) {
				conn_list[connfd].send_callback(connfd);
			}
#endif
		}

	}
	

}


