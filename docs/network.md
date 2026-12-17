# 网络事件循环

[源码导读](../README.md#源码导读) · [下一篇：服务层与会话](server.md)

[公共接口](../network/kvs_network.h) 定义业务层如何提交数据和接收通知。[内部头文件](../network/internal.h) 定义缓冲区、连接状态和后端接口。先在 [server.c](../server/server.c) 找到回调注册，再看 [connection.c](../network/connection.c) 的调用点。

| 网络层调用 | 业务层实现 | 触发时机 |
|---|---|---|
| `app->open` | `session_open` | accept 成功或主动建连确认成功，返回会话指针 |
| `app->receive` | `session_receive` | 有新字节，返回消费长度。未消费的尾部留在 input |
| `app->close` | `session_close` | 连接销毁前解绑复制会话、释放业务对象 |
| `app->maintain` | `maintain_server` | 进入循环前及每批事件之间检查停机、快照和重连 |

## 用一次 GET 理解 pending

```text
维护服务 → update_connections → backend_wait → 处理本批事件
   ↑           取出 pending                   加入 pending │
   └──────────────────────────────────────────────────────┘
```

1. 启动时 `connection_schedule(&listener)` 将监听对象入队。第一轮 `backend_update` 注册监听需求。
2. 连接 A 可读时，`connection_ready` 先登记 A，再读取请求。业务层调用 `connection_send` 追加响应，`scheduled` 防止 A 重复入队。
3. 下一轮从 pending 取出 A，清除 `scheduled`。Reactor 根据最新状态改为监听可写。发送只完成一部分时，`sent` 记录下次发送的起点。
4. 普通连接发完后恢复可读。`draining` 表示排空后销毁，`failed` 表示批次结束时直接销毁。正常出队的连接仍留在 `next/prev` 双向链表中。

## 一条连接为什么还要有会话

连接持有 fd 和收发缓冲，[会话](../server/session.c) 记录业务身份。普通客户端发出合法 SYNC 后，原连接不变，会话获得下游 `peer`。从节点主动连向主节点时 `outbound=true`，收到的字节交给 `kvs_repl_consume`。复制连接启用双向收发，输出排队时仍能读入确认或新帧。

## 三个模型在哪里汇合

| 文件 | 如何得到字节 |
|---|---|
| [reactor.c](../network/reactor.c) | epoll 通知可读，`connection_ready → read_socket → recv` |
| [ntyco.c](../network/ntyco.c) | 复用 epoll 就绪事件，恢复该连接的协程，由协程执行非阻塞读写 |
| [proactor.c](../network/proactor.c) | io_uring 返回接收完成事件，`complete_request` 取出请求独立持有的字节 |

三条路径最终都调用 `connection_receive`。假设输入共 35 字节，前 23 字节是一条完整命令，后 12 字节只有半帧，业务层返回 23，网络层保留 12 字节等待下一次接收。
