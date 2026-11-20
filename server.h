/*
 * 文件职责：Reactor 网络服务器使用的连接上下文定义。
 *
 * 每个连接保存自己的 fd、读缓冲区、写缓冲区，以及读/写事件对应的回调。
 * reactor.c 通过 fd 索引全局 conn_list，再根据 epoll 事件调用这些回调。
 * 当前 HTTP/WebSocket 字段属于复用框架留下的扩展位，本 KV 项目只启用 ENABLE_KVSTORE。
 */

#ifndef __SERVER_H__
#define __SERVER_H__

/* 每条连接的读写缓冲区容量；当前协议实现单次最多处理 1024 字节。 */
#define BUFFER_LENGTH		1024

#define ENABLE_HTTP			0
#define ENABLE_WEBSOCKET	0
#define ENABLE_KVSTORE		1


typedef int (*RCALLBACK)(int fd);


/* 单个 TCP 连接的上下文。该结构由 reactor.c 的 conn_list 统一保存。 */
struct conn {
	int fd;

	char rbuffer[BUFFER_LENGTH];
	int rlength;

	char wbuffer[BUFFER_LENGTH];
	int wlength;

	RCALLBACK send_callback;

	/* 监听 fd 使用 accept_callback，普通连接 fd 使用 recv_callback；两者共用同一块空间。 */
	union {
		RCALLBACK recv_callback;
		RCALLBACK accept_callback;
	} r_action;

	int status;
#if 1 // websocket
	char *payload;
	char mask[4];
#endif
};

#if ENABLE_HTTP
int http_request(struct conn *c);
int http_response(struct conn *c);
#endif

#if ENABLE_WEBSOCKET
int ws_request(struct conn *c);
int ws_response(struct conn *c);
#endif

#if ENABLE_KVSTORE
int kvs_request(struct conn *c);
int kvs_response(struct conn *c);

#endif




#endif


