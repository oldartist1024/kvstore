/*
 * 文件职责：基于 NtyCo 用户态协程库的 TCP 服务端示例。
 *
 * server 协程负责 listen/accept；每接入一个客户端，就创建一个 server_reader 协程；
 * reader 协程循环 recv -> 调用 kvs_handler -> send。
 * 协程把“每个连接一段顺序代码”的写法保留下来，由 NtyCo 调度器负责协作式切换。
 *
 * NtyCo 本身不在压缩包中，nty_coroutine.h 和对应库需要额外提供。
 * 注意：当前把循环内局部变量 cli_fd 的地址传给新协程，地址会在下一轮被复用，存在参数生命周期问题。
 */

#include "nty_coroutine.h"

#include <arpa/inet.h>


typedef int (*msg_handler)(char *msg, int length, char *response);
static msg_handler kvs_handler;


/* 单个客户端连接的读协程：读取请求、执行 KV 协议处理、发送响应，直到连接关闭。 */
void server_reader(void *arg) {
	int fd = *(int *)arg;
	int ret = 0;

 
	while (1) {
		
		char buf[1024] = {0};
		/* 协程库通常会把阻塞式 socket IO 封装成可让出 CPU 的操作。 */
		ret = recv(fd, buf, 1024, 0);
		if (ret > 0) {
			
			char response[1024] = {0};
			int slength = kvs_handler(buf, ret, response);

			ret = send(fd, response, slength, 0);
			if (ret == -1) {
				close(fd);
				break;
			}
		} else if (ret == 0) {	// 对端正常关闭连接
			close(fd);
			break;
		}
		/* ret < 0 时当前没有错误处理，循环会继续尝试 recv。 */

	}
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
		/* 注意：传入的是局部变量 cli_fd 的地址；若协程稍后才运行，该值可能已被覆盖。 */
		nty_coroutine_create(&read_co, server_reader, &cli_fd);

	}
	
}





/* 注册业务处理回调，创建监听协程并启动 NtyCo 调度器。 */
int ntyco_start(unsigned short port, msg_handler handler) {

	//int port = atoi(argv[1]);
	kvs_handler = handler;

	
	nty_coroutine *co = NULL;
	nty_coroutine_create(&co, server, &port);

	nty_schedule_run();

}




