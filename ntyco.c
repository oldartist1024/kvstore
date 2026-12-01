/*
 * 文件职责：基于 NtyCo 用户态协程库的 TCP 服务端示例。
 *
 * server 协程负责 listen/accept；每接入一个客户端，就创建一个 server_reader 协程；
 * reader 协程循环 recv -> 调用 kvs_handler -> send。
 * 协程把“每个连接一段顺序代码”的写法保留下来，由 NtyCo 调度器负责协作式切换。
 *
 * 每个客户端协程独立保留尚未收完的请求及当前响应。
 */

#include "nty_coroutine.h"

#include <arpa/inet.h>


#include "server.h"
static msg_handler kvs_handler;


// 接管监听协程传入的 fd。每次读取后处理完整 RESP 命令，再发送这一批响应。
void server_reader(void *arg) {
	int fd = *(int *)arg;
	free(arg);
	struct conn client = {0};

	while (1) {
		if (client.rlength == SIZE_MAX ||
		    reserve_buffer(&client.rbuffer, &client.rcapacity, client.rlength + 1) < 0) break;
		ssize_t ret = recv(fd, client.rbuffer + client.rlength,
		                   client.rcapacity - client.rlength, 0);
		if (ret < 0 && (errno == EINTR || errno == EAGAIN)) continue;
		if (ret <= 0) break;
		client.rlength += ret;
		if (kvs_stream_next(&client, kvs_handler) < 0) break;

		// 协程内循环发完整批响应，send 等待可写时由 NtyCo 让出执行。
		size_t sent = 0;
		while (sent < client.wlength) {
			ssize_t ret = send(fd, client.wbuffer + sent,
			               client.wlength - sent, MSG_NOSIGNAL);
			if (ret < 0 && (errno == EINTR || errno == EAGAIN)) continue;
			if (ret <= 0) break;
			sent += ret;
		}
		if (sent < client.wlength) break;
		client.wlength = 0;
		if (client.close_after_write) break;
	}
	free(client.rbuffer);
	free(client.wbuffer);
	close(fd);
}



/* 监听协程：创建监听 socket，并为每个 accept 到的客户端创建一个读协程。 */
void server(void *arg) {

	unsigned short port = *(unsigned short *)arg;

	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) return ;

	struct sockaddr_in local, remote;
	local.sin_family = AF_INET;
	local.sin_port = htons(port);
	local.sin_addr.s_addr = INADDR_ANY;
	bind(fd, (struct sockaddr*)&local, sizeof(struct sockaddr_in));

	listen(fd, 20);
	printf("listen port : %d\n", port);


	while (1) {
		socklen_t len = sizeof(struct sockaddr_in);
		int cli_fd = accept(fd, (struct sockaddr*)&remote, &len);
		

		nty_coroutine *read_co;
		if (cli_fd < 0) continue;

		// 新协程接管参数，避免下一次 accept 覆盖 fd。
		int *client_fd = malloc(sizeof(*client_fd));
		if (!client_fd) {
			close(cli_fd);
			continue;
		}
		*client_fd = cli_fd;
		if (nty_coroutine_create(&read_co, server_reader, client_fd) != 0) {
			free(client_fd);
			close(cli_fd);
		}

	}
	
}





/* 注册业务处理回调，创建监听协程并启动 NtyCo 调度器。 */
int ntyco_start(unsigned short port, msg_handler handler) {

	kvs_handler = handler;
	
	nty_coroutine *co = NULL;
	nty_coroutine_create(&co, server, &port);

	nty_schedule_run();

}




