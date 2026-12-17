# 服务层与会话

[源码导读](../README.md#源码导读) · [下一篇：RESP 编解码](resp.md)

[服务启动与维护](../server/server.c) · [会话处理](../server/session.c) · [网络回调约定](../network/kvs_network.h)

## 一条连接对应一个 session

`kvs_server_run` 将会话函数注册给网络层。连接保存 fd 和缓冲区，`session_open` 返回的 `struct session *` 保存业务身份。网络层以 `void *` 持有它，回调时原样传回。

| 从本机看这条连接 | 会话字段 | 收到数据后 |
|---|---|---|
| 普通客户端 | `outbound=false`，`peer=NULL` | 解析命令，再决定是否进入 KV 处理 |
| 下游从节点 | `outbound=false`，`peer` 有值 | 已通过 SYNC 登记，处理复制确认 |
| 上游主节点 | `outbound=true` | 建连时主动发送 SYNC，接收时直接调用 `kvs_repl_consume` |

## 跟进一次普通请求

1. `session_receive` 循环解析完整帧。一次接收可以处理多条命令，末尾不完整的部分留给网络层保存。
2. `dispatch_command` 拒绝字段内部的 NUL，再把每段正文后的 CR 改成字符串结束符。此时 `tokens` 可以直接传给 C 字符串接口。
3. `kvs_repl_dispatch` 先识别复制控制命令。合法 SYNC 会给原会话绑定 `peer` 并开启双向收发。普通命令进入 `kvs_resp_protocol`。
4. 响应经 `connection_send` 复制入队，原响应可以释放。回调返回消费的字节数，返回 -1 表示连接应关闭。

断开时，`session_close` 先将下游从广播链表摘除，再释放会话。主动连接另有 `upstream_closed` 清空上游引用，后续由 `maintain_server` 判断何时重连。
