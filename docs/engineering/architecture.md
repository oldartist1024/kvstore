# 系统架构

[源码导读](../../README.md#源码导读) · [下一篇：网络事件循环](../network.md)

KVStore 的单线程事件循环串行处理连接事件。图中箭头表示一次普通客户端请求的调用或数据流向，虚线表示回调。

```mermaid
flowchart TD
    A["main.c 参数解析"] --> B["server/server.c 组装服务"]
    B --> C["network/ 接收字节"]
    C -. receive .-> D["server/session.c 处理会话"]
    D --> E["kvs_resp.c 解析一帧"]
    D --> F["kvstore.c 校验并执行"]
    F --> G["storage/ 读写内存引擎"]
    F -->|成功写入后追加| H["storage/kvs_storage.c → persistence/"]
    F -->|追加成功后传播| I["replication/master.c"]
    F -->|编码后的响应| D
    D -->|connection_send| C
```

## 启动时谁负责什么

1. [main.c](../../main.c) 解析端口、上游和数据目录，交给 [kvs_server_run](../../server/server.c)。
2. [kvs_storage_start](../../storage/kvs_storage.c) 取得目录锁，初始化在线数据集，先回放快照再回放增量。恢复失败时不接受客户端请求。
3. 服务层把快照导出、安装和应用增量三个函数交给复制核心，再注册网络回调。`network_run` 在调用期间借用这张回调表。
4. SIGINT 或 SIGTERM 只设置停机标记。维护回调结束循环，网络层解绑会话并关闭连接，服务层尝试保存快照，再关闭复制和存储。

## 跟踪一条 HSET

| 观察点 | 此时的数据 | 关键动作 |
|---|---|---|
| [connection_receive](../../network/connection.c) | TCP 字节 | 追加到连接输入缓冲，调用 `app->receive` |
| [session_receive](../../server/session.c) | 一帧中的三个字段 | 借用输入构造 `HSET`、`city`、`Hangzhou`，排除复制控制命令 |
| [kvs_resp_protocol](../../kvstore.c) | 命令、键、值 | 查表得到 `ENGINE_HASH` 和 `OP_SET`，校验参数和节点权限 |
| [kvs_hash_set](../../storage/hash.c) | 引擎持有的键值副本 | 新键插入成功返回 `KVS_OK`，已有键保留原值 |
| [写入后的处理](../../kvstore.c) | 已生效的内存写入 | 追加日志，调用 `kvs_repl_feed`，编码响应。重复插入跳过日志和传播 |
| [connection_send](../../network/connection.c) | RESP 响应字节 | 复制入队，业务层释放原响应，后端稍后发送 |

对照 `HGET city` 再读一次。查询只借用值并编码响应，不进入日志和广播分支。
