/*
 * 文件职责：定义连接上下文和文本命令拆行入口。
 *
 * 每个连接保存自己的 fd、读缓冲区、写缓冲区，以及读/写事件对应的回调。
 * reactor.c 通过 fd 索引全局 conn_list，再根据 epoll 事件调用这些回调。
 * 当前 HTTP/WebSocket 字段属于复用框架留下的扩展位，本 KV 项目只启用 ENABLE_KVSTORE。
 */

#ifndef __SERVER_H__
#define __SERVER_H__

#include "kvstore.h"

#define ENABLE_HTTP			0
#define ENABLE_WEBSOCKET	0
#define ENABLE_KVSTORE		1


typedef int (*RCALLBACK)(int fd);


/* 每条连接独立保存收发进度。回调字段用于 Reactor。 */
struct conn {
	int fd;

	char rbuffer[BUFFER_LENGTH];
	//rbuffer还有多少字节没有处理
	int rlength;

	// 整批响应写入固定缓冲区，当前约定调用方确保响应能够容纳。
	char wbuffer[BUFFER_LENGTH];
	// 当前发送缓冲区里还有多少字节需要发送。
	int wlength;

	RCALLBACK send_callback;

	RCALLBACK recv_callback;


	int status;
#if ENABLE_WEBSOCKET // websocket
	char *payload;
	char mask[4];
#endif
};

// 处理读缓冲区里的全部完整命令，把响应依次追加，保留最后的半行。
// 调用前应发完上批响应，并确保整批响应能放进 wbuffer。
// 返回 1 表示有响应，0 表示需要继续读，-1 表示请求过长。
static inline int kvs_stream_next(struct conn *c, msg_handler handler) {
	c->wlength = 0;

	int consumed = 0;
	while (consumed < c->rlength) {
		char *line = c->rbuffer + consumed;
		char *newline = memchr(line, '\n', c->rlength - consumed);
		if (!newline) break;

		int length = newline - line;
		if (length > 0 && line[length - 1] == '\r') --length;
		char *response = c->wbuffer + c->wlength;
		int written = -1;
		// 内嵌 NUL 或额外的 CR 会让文本命令解析结果与原文不符。
		if (!memchr(line, '\0', length) && !memchr(line, '\r', length)) {
			line[length] = '\0';
			written = handler(line, length, response);
		}
		if (written < 0) written = snprintf(response, BUFFER_LENGTH, "ERROR\r\n");
		c->wlength += written;
		consumed = newline - c->rbuffer + 1;
	}

	if (consumed == 0 && c->rlength == sizeof(c->rbuffer)) return -1;
	// 整批解析完只移动一次数据，留下未见换行的尾部。
	c->rlength -= consumed;
	memmove(c->rbuffer, c->rbuffer + consumed, c->rlength);
	return c->wlength > 0;
}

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

#endif




#endif


