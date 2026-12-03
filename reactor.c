/*
 * 文件职责：在单线程 epoll 事件循环中管理 TCP 连接和请求收发。
 *
 * 启动：reactor_start -> r_init_server -> 注册监听 socket -> epoll_wait。
 * 请求：accept_cb -> event_register -> recv_cb -> kvs_stream_next -> send_cb。
 * recv_cb 可能只收到半条请求，也可能收到多条请求；kvs_stream_next 根据协议边界
 * 处理完整命令，保留未收全的尾部，将已生成的响应依次放入写缓冲区。
 * RESP 分帧与参数处理由共享函数完成，再调用启动时传入的 kvs_handler。
 *
 * 每条连接按“接收/处理 -> 发送 -> 接收”的顺序切换关注事件，发送期间不继续接收。
 * SIGINT/SIGTERM 通过 signalfd 进入事件循环，保存快照后优雅退出，由 main.c 清理资源。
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
#include <stdint.h>
#include <sys/signalfd.h>


#include "server.h"
#include "kvstore.h"
#include "kvs_persistence.h"
#include "kvs_resp.h"


/* conn_list 以 fd 直接作为下标，因此 fd 必须小于 CONNECTION_SIZE。 */
#define CONNECTION_SIZE			1024 // 1024 * 1024

#define MAX_PORTS			20

#define TIME_SUB_MS(tv1, tv2)  ((tv1.tv_sec - tv2.tv_sec) * 1000 + (tv1.tv_usec - tv2.tv_usec) / 1000)



static msg_handler kvs_handler;



int accept_cb(int fd);
int recv_cb(int fd);
int send_cb(int fd);



// 当前 Reactor 的 epoll 实例，注册、移除和等待事件时共用，仅在事件循环线程访问。
int epfd = 0;
// 保留原有连接计时统计的起点。
struct timeval begin;



/* 全局连接表：用 socket fd 作为数组下标，保存每条连接的上下文。 */
struct conn conn_list[CONNECTION_SIZE] = {0};
// 关闭已经注册的客户端 fd，并归还连接拥有的动态内存，使连接表槽位可复用。
// 调用方须停止使用该连接的缓冲区及借用指针；本函数不释放存储引擎中的键值。
static void close_connection(int fd) {
    struct conn *c = &conn_list[fd];
    epoll_ctl(epfd, EPOLL_CTL_DEL, fd, NULL);
    close(fd);
    free(c->rbuffer);
    free(c->wbuffer);
    memset(c, 0, sizeof(*c));
}


// fd


/*
 * 注册或修改 fd 的 epoll 关注事件。
 * flag 非零表示首次加入 EPOLL_CTL_ADD；flag 为零表示修改 EPOLL_CTL_MOD。
 * 修改为 EPOLLOUT 时暂时不关注 EPOLLIN，响应发完后再切回；这里没有设置 EPOLLET。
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


/* 初始化新客户端的连接槽位，绑定收发回调，并以 event 加入 epoll。
 * fd 同时是连接表下标，超出范围时关闭 fd 并返回 -1；初始化完成返回 0。
 * 此时缓冲区为 NULL、长度和容量为 0，首次收发时再分配，避免每个连接预留大块内存。
 */
int event_register(int fd, int event) {
    if (fd < 0) return -1;
    if (fd >= CONNECTION_SIZE) {
        close(fd);
        return -1;
    }
    struct conn *c = &conn_list[fd];
    memset(c, 0, sizeof(*c));
    c->fd = fd;
    c->recv_callback = recv_cb;
    c->send_callback = send_cb;
    set_event(fd, event, 1);
    return 0;
}


// listenfd(sockfd) --> EPOLLIN --> accept_cb
/* 处理监听 socket 的可读事件：accept 一个连接，再通过 event_register 关注它的 EPOLLIN。
 * 参数 fd 是监听 socket，accept 得到的 clientfd 才是后续 recv/send 的对象。
 * 当前为水平触发，一次接入一个；队列还有连接时，后续 epoll_wait 会再次报告可读。
 */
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


// 接收客户端 fd 的可读数据，追加到尚未处理的请求尾部，再处理完整命令。
// 一次 recv 不对应一条命令；当前为水平触发，每次回调读一次，未读数据会再次触发事件。
// 有响应时改为关注 EPOLLOUT；只有半条请求时保持 EPOLLIN，等待后续数据。
// 扩容或请求处理失败返回 -1；正常处理、暂时无数据或连接关闭后返回 0。
int recv_cb(int fd) {
    struct conn *c = &conn_list[fd];
    // 至少留下一个可写字节；若缓冲区已满就扩容，防止零长度 recv 被误认为对端断开。
    if (c->rlength == SIZE_MAX ||
        reserve_buffer(&c->rbuffer, &c->rcapacity, c->rlength + 1) < 0) {
        close_connection(fd);
        return -1;
    }
    // 只写入空闲区，已有的半条请求继续留在前面。MSG_DONTWAIT 防止回调阻塞事件循环。
    ssize_t count = recv(fd, c->rbuffer + c->rlength, c->rcapacity - c->rlength, MSG_DONTWAIT);
    if (count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
    if (count <= 0) {
        close_connection(fd);
        return 0;
    }
    // 只增加实际收到的字节数，再让协议处理函数决定哪些完整请求可以被消费。
    c->rlength += (size_t)count;
    int ready = kvs_stream_next(c, kvs_handler);
    if (ready < 0) {
        close_connection(fd);
        return -1;
    }
    if (ready > 0) set_event(fd, EPOLLOUT, 0);
    return 0;
}

// 发送客户端 fd 尚未发出的响应。send 可能只发送一部分，循环推进到完成或 EAGAIN。
// sent 只记录本次回调的进度；返回前会将未发出的字节前移，因此无需跨回调保存发送偏移。
// 发完后切回 EPOLLIN，帧损坏时则在错误响应发出后关闭。正常/暂时不可写返回 0，发送失败返回 -1。
int send_cb(int fd) {
    struct conn *c = &conn_list[fd];
    size_t sent = 0;
    while (sent < c->wlength) {
        ssize_t count = send(fd, c->wbuffer + sent, c->wlength - sent,
                             MSG_DONTWAIT | MSG_NOSIGNAL);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            // 此时不能忙等，否则其他连接无法被处理；保留 EPOLLOUT，等待内核再次通知。
            // 例如 100 字节已发 40，只保留余下 60 字节，下次从缓冲区开头继续发送。
            c->wlength -= sent;
            memmove(c->wbuffer, c->wbuffer + sent, c->wlength);
            return 0;
        }
        if (count <= 0) {
            close_connection(fd);
            return -1;
        }
        sent += (size_t)count;
    }
    // 只清空有效长度以复用已分配内存；读缓冲区中的半条请求也保留到下一轮接收。
    c->wlength = 0;
    if (c->close_after_write) close_connection(fd);
    else set_event(fd, EPOLLIN, 0);
    return 0;
}


/* 为 port 创建 IPv4 TCP socket，绑定所有本机地址并监听，返回 socket fd。
 * reactor_start 连续调用 MAX_PORTS 次；本函数只准备监听，不接受连接或处理命令。
 * 错误处理沿用原实现：bind 失败仅打印，socket/listen 的结果也未完整检查。
 */
int r_init_server(unsigned short port) {

	int sockfd = socket(AF_INET, SOCK_STREAM, 0);
	if (sockfd < 0) return -1;

	int opt = 1;
	setsockopt(sockfd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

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

/* 启动单线程 Reactor：准备停机信号 fd、epoll 和连续 MAX_PORTS 个监听端口，再等待事件。
 * port 是第一个端口，handler 执行已解析的 RESP 命令并编码响应。
 * 监听 fd 的可读回调是 accept_cb；客户端 fd 的读/写回调由 event_register 设置。
 * 收到 SIGINT/SIGTERM 时保存全量快照并跳出循环正常返回；初始化或等待失败返回 -1。
 */
int reactor_start(unsigned short port, msg_handler handler) {
	kvs_handler = handler;

	// 阻塞 SIGINT/SIGTERM 默认动作并用 signalfd 转入事件循环，避免异步信号中断文件写入。
	sigset_t mask;
	sigemptyset(&mask);
	sigaddset(&mask, SIGINT);
	sigaddset(&mask, SIGTERM);
	if (sigprocmask(SIG_BLOCK, &mask, NULL) < 0) {
		perror("sigprocmask");
		return -1;
	}

	int signal_fd = signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK);
	if (signal_fd < 0) {
		perror("signalfd");
		return -1;
	}
	epfd = epoll_create(1);
	if (epfd < 0) {
		perror("epoll_create");
		close(signal_fd);
		return -1;
	}
	struct epoll_event signal_event = {.events = EPOLLIN, .data.fd = signal_fd};
	if (epoll_ctl(epfd, EPOLL_CTL_ADD, signal_fd, &signal_event) < 0) {
		perror("epoll_ctl for shutdown signals");
		close(epfd);
		close(signal_fd);
		return -1;
	}

	int i = 0;

	// 监听 socket 只负责 accept，不通过 event_register 初始化客户端收发缓冲区。
	for (i = 0;i < MAX_PORTS;i ++) {
		
		int sockfd = r_init_server(port + i);
		if (sockfd < 0 || sockfd >= CONNECTION_SIZE) {
			if (sockfd >= 0) close(sockfd);
			continue;
		}
		
		conn_list[sockfd].fd = sockfd;
		conn_list[sockfd].recv_callback = accept_cb;
		
		set_event(sockfd, EPOLLIN, 1);
	}

	gettimeofday(&begin, NULL);

	int running = 1;
	int ret = 0;
	while (running) { // mainloop

		struct epoll_event events[1024] = {0};
		// 1000ms 超时唤醒，确保空闲期间也能定期检查自动快照触发条件。
		int nready = epoll_wait(epfd, events, 1024, 1000);
		if (nready < 0) {
			if (errno == EINTR) continue;
			perror("epoll_wait");
			ret = -1;
			break;
		}

		int i = 0;
		for (i = 0;i < nready;i ++) {

			int connfd = events[i].data.fd;
			// 信号事件单独处理；其余 fd 通过连接表中保存的回调分发。
			if (connfd == signal_fd) {
				// 信号描述符不是 socket，不能用它索引连接表。
				struct signalfd_siginfo info;
				ssize_t length = read(signal_fd, &info, sizeof(info));
				if (length == sizeof(info) &&
				    (info.ssi_signo == SIGINT || info.ssi_signo == SIGTERM)) {
					save_snapshot();
					running = 0;
					break;
				}
				continue;
			}
			/* 默认采用水平触发（未设置 EPOLLET），按事件位分别分发读、写回调。
			 * 相同的 EPOLLIN 对监听 fd 调 accept_cb，对客户端 fd 调 recv_cb。
			 */
			if (events[i].events & EPOLLIN) {
				conn_list[connfd].recv_callback(connfd);
			} 

			if (events[i].events & EPOLLOUT) {
				conn_list[connfd].send_callback(connfd);
			}
				
		}

		if (running) kvs_persistence_cron_check();
	}

	for (int fd = 0; fd < CONNECTION_SIZE; ++fd) {
		if (conn_list[fd].recv_callback != NULL) close_connection(fd);
	}
	close(signal_fd);
	close(epfd);
	return ret;
}
