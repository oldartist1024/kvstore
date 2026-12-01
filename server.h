/*
 * 文件职责：定义三种网络模型共用的连接上下文、动态缓冲区和 RESP 分帧入口。
 *
 * 每个连接保存自己的 fd、读缓冲区、写缓冲区，以及读/写事件对应的回调。
 * 收发缓冲区由连接持有，模型须在对应 IO 完成后移动、扩容或释放。
 * 当前 HTTP/WebSocket 字段属于复用框架留下的扩展位，本 KV 项目只启用 ENABLE_KVSTORE。
 */

#ifndef __SERVER_H__
#define __SERVER_H__

#include "kvstore.h"
#include "kvs_resp.h"
#include <stdint.h>

#define ENABLE_HTTP			0
#define ENABLE_WEBSOCKET	0
#define ENABLE_KVSTORE		1


typedef int (*RCALLBACK)(int fd);


/* 每条连接独立保存收发进度。回调字段用于 Reactor。 */
struct conn {
	int fd;

	char *rbuffer;
	//rbuffer还有多少字节没有处理
	size_t rlength;
	size_t rcapacity;

	// 写缓冲区容量随响应增长，发送期间保留其内存。
	char *wbuffer;
	// 当前发送缓冲区里还有多少字节需要发送。
	size_t wlength;
	size_t wcapacity;
	// 帧格式损坏时，发完错误响应后关闭连接。
	int close_after_write;

	RCALLBACK send_callback;

	RCALLBACK recv_callback;


	int status;
#if ENABLE_WEBSOCKET // websocket
	char *payload;
	char mask[4];
#endif
};

// 为字节缓冲区预留 minimum 空间。按倍数扩容以避免长文逐段接收时反复复制。
// 首次使用时 *buffer=NULL、*capacity=0，realloc(NULL, ...) 相当于首次申请。
// minimum 是本次至少需要的总容量，不是追加字节数；本函数不改变有效数据长度。
// 成功返回 0；失败返回 -1 并保留原指针和容量。若 realloc 移动了内存，旧指针失效。
static inline int reserve_buffer(char **buffer, size_t *capacity, size_t minimum) {
	if (*capacity >= minimum) return 0;
	size_t grown = *capacity ? *capacity : BUFFER_LENGTH;
	while (grown < minimum) {
		if (grown > SIZE_MAX / 2) {
			grown = minimum;
			break;
		}
		grown *= 2;
	}
	// 先用临时指针接收，防止失败时覆盖原地址，造成内存泄漏。
	char *memory = realloc(*buffer, grown);
	if (!memory) return -1;
	*buffer = memory;
	*capacity = grown;
	return 0;
}

// 处理读缓冲区中的完整 RESP 命令，按顺序追加响应，保留最后的半条请求。
// 调用前上批响应须已发完；handler 借用参数，编码结果由本函数复制后释放。
// 返回 1 表示有响应，0 表示等待更多字节，-1 表示应关闭连接。
static inline int kvs_stream_next(struct conn *c, msg_handler handler) {
	size_t offset = 0;
	c->wlength = 0;
	while (offset < c->rlength) {
		char *reply = NULL;
		size_t reply_length = 0;
		size_t consumed = 0;
		// args 借用 rbuffer 的正文；count 包含命令名，consumed 是整条请求的字节数。
		// 正文中的 CRLF 是数据，只有长度指定位置上的结尾才属于协议边界。
		kvs_resp_arg_t args[KVS_MAX_TOKENS];
		size_t count;
		kvs_resp_result_t result = kvs_resp_parse_command(
			c->rbuffer + offset, c->rlength - offset, args, KVS_MAX_TOKENS, &count, &consumed);
		// 半条请求不执行、不消费，循环末尾会保留其全部字节，等待下一次 recv。
		if (result == KVS_RESP_INCOMPLETE) break;
		if (result == KVS_RESP_ERROR) {
			if (kvs_resp_encode_error("ERR invalid RESP command", &reply, &reply_length) < 0)
				return -1;
			// 帧格式损坏后无法可靠寻找下一条命令，发完错误后关闭连接。
			c->close_after_write = 1;
			consumed = c->rlength - offset;
		} else {
			char *tokens[KVS_MAX_TOKENS] = {0};
			// 输入已完整分帧，可以借用每个字段末尾的 CR 放置字符串终止符。
			// 引擎接口会复制需要长期保存的键值，因此无需在这里另复制一份正文。
			int has_nul = 0;
			for (size_t i = 0; i < count; ++i) {
				if (memchr(args[i].data, '\0', args[i].length)) has_nul = 1;
				tokens[i] = c->rbuffer + (args[i].data - c->rbuffer);
				tokens[i][args[i].length] = '\0';
			}
			// 真实 NUL 会被 strlen/strcmp 当作结尾，所以在调用旧引擎接口前拒绝。
			// kvs_resp_protocol 执行命令并编码响应，返回 0 表示响应编码成功。
			int encoded;
			if (has_nul)
				encoded = kvs_resp_encode_error("ERR embedded NUL is not supported", &reply, &reply_length);
			else
				encoded = handler(tokens, count, &reply, &reply_length);
			if (encoded < 0) return -1;
		}

		if (reply_length > SIZE_MAX - c->wlength ||
			reserve_buffer(&c->wbuffer, &c->wcapacity, c->wlength + reply_length) < 0) {
			free(reply);
			return -1;
		}
		memcpy(c->wbuffer + c->wlength, reply, reply_length);
		c->wlength += reply_length;
		free(reply);
		offset += consumed;
	}
	// 参数借用输入正文，须在回调和编码结束后才能前移未处理的尾部。
	c->rlength -= offset;
	memmove(c->rbuffer, c->rbuffer + offset, c->rlength);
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





#endif


