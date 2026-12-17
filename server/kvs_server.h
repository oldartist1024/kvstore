#pragma once
#include "network/kvs_network.h"

// 先恢复数据再监听。host 为 NULL 时作为主节点。正常停机并保存成功返回 0。
int kvs_server_run(unsigned short port, const char *directory, const char *host,
                   unsigned short master_port);

// 会话只借用连接。主动连接向上游请求同步，被动连接接受客户端或下游命令。
void *session_open(struct connection *connection, bool outbound);
ptrdiff_t session_receive(void *session, char *data, size_t length);
void session_close(void *session);
