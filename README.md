# XU-KVStore

用 C11 实现的 Linux 内存键值服务器。通过 TCP 接收 RESP 命令，在同一套命令处理逻辑下对比四种存储引擎和三种网络模型。支持增量日志、快照恢复和单主多从异步复制。

[架构与源码导读](#源码导读) · [网络事件循环](docs/network.md) · [命令与存储](docs/storage.md) · [持久化](docs/persistence.md) · [主从复制](docs/replication.md)

## 快速开始

在 Linux 项目根目录执行。需要 C11 编译器、Make、CMake 3.18+。下面的交互客户端还需要 Go 1.18+。只构建默认 Reactor 服务端无需 liburing。

> 当前源码树缺少三个 C 测试文件，首次构建请显式关闭 CTest。这样仍会生成服务端、C 客户端和已安装 Go 时的 `kv-cli`。详见[测试说明](#测试)。

**终端一**，构建并启动主节点。

```bash
cmake -S . -B build-reactor -DKVS_NETWORK=reactor -DBUILD_TESTING=OFF
cmake --build build-reactor -j4
./build-reactor/kvstore --port 28888 --data-dir ./data-master
```

**终端二**，在同一台机器的项目根目录启动 Go 客户端。

```bash
./build-reactor/kv-cli 127.0.0.1 28888
```

在客户端输入下列命令。首次插入返回 `OK`，随后读回 `Hangzhou`。

```text
HSET city Hangzhou
HGET city
```

`exit` 退出客户端。服务端按 Ctrl+C 停机并尝试保存快照。使用同一数据目录重启后可继续读取。服务监听所有 IPv4 接口，建议在隔离的开发环境运行，限制端口访问。

## 验证主从复制

保留主节点运行。**终端三**启动从节点，指定自己的端口、上游地址和独立数据目录。首次同步会替换从节点数据，请使用专用目录。

```bash
./build-reactor/kvstore --port 28889 --replicaof 127.0.0.1 28888 --data-dir ./data-replica
```

**终端四**直接发送单条命令，先验证已有数据，再验证新写入。

```bash
./build-reactor/kv-cli 127.0.0.1 28889 HGET city       # Hangzhou
./build-reactor/kv-cli 127.0.0.1 28888 HMOD city Shanghai
./build-reactor/kv-cli 127.0.0.1 28889 HGET city       # Shanghai
```

复制异步进行。首次加载可能返回 `LOADING`，更新后可能短暂读到旧值，稍后重试。直接向从节点写入会收到 `READONLY` 错误。

## 命令速查

命令名使用大写。四个引擎各有一份数据，`HSET city Hangzhou` 写入的值要用 `HGET city` 读取。

| 引擎 | 插入 | 查询 | 修改 | 删除 | 判断存在 |
|---|---|---|---|---|---|
| 数组 | SET | GET | MOD | DEL | EXIST |
| 红黑树 | RSET | RGET | RMOD | RDEL | REXIST |
| 哈希表 | HSET | HGET | HMOD | HDEL | HEXIST |
| 跳表 | SSET | SGET | SMOD | SDEL | SEXIST |

插入和修改接收 `key value`，其他操作只接收 `key`。插入已有键会报错，更新请用对应的 MOD。`SAVE` 无参数，触发快照保存。

### 存储、读取和修改长文档

启动主节点后，在项目根目录的 Shell 中执行以下命令。以 `README.md` 为例，整份文件作为哈希表中键 `doc` 的值。

```bash
# 首次存储，要求 doc 不存在
./build-reactor/kv-cli -h 127.0.0.1 -p 28888 -x HSET doc < README.md

# 读取文档并显示在终端
./build-reactor/kv-cli 127.0.0.1 28888 HGET doc

# 编辑并保存本地文件后，用新内容整体替换已有的 doc
./build-reactor/kv-cli -h 127.0.0.1 -p 28888 -x HMOD doc < README.md
```

`<` 将文件内容送入标准输入，`-x` 将其原样作为命令的最后一个参数。空格、换行、引号和反斜杠都能保留，无需手动转义。服务端目前不接受包含 NUL 字节（`\0`）的内容。

## 切换网络模型

| 模型 | Make 快捷命令 | 服务端路径 | 额外依赖 |
|---|---|---|---|
| Reactor | `make` 或 `make reactor` | `build-reactor/kvstore` | Linux epoll |
| Proactor | `make proactor` | `build-proactor/kvstore` | liburing 开发包、允许 io_uring 的内核环境 |
| NtyCo | `make ntyco` | `build-ntyco/kvstore` | 仓库中的 NtyCo 和 pthread |

每个目录独立缓存配置。在测试文件补齐前，新目录先按下例配置一次，此后可直接使用表中快捷命令。把 `proactor` 换为 `ntyco` 即可构建协程版本。

```bash
model=proactor
cmake -S . -B "build-$model" -DKVS_NETWORK="$model" -DBUILD_TESTING=OFF
make "$model"
```

调试时可在配置命令中加 `-DCMAKE_BUILD_TYPE=Debug`，性能对比统一使用 `Release`。`make clean` 清理三个目录的编译产物，保留配置和运行数据。

## 测试

使用已构建的 Reactor 程序执行 Go 集成测试。测试在临时目录启动独立实例。

```bash
(cd tests/go && KVS_BUILD_DIR="$PWD/../../build-reactor" go test -count=1 -timeout=45s -v .)
```

[CMakeLists.txt](CMakeLists.txt) 还引用了 `tests/kvs_persistence_test.c`、`tests/kvs_records_test.c` 和 `tests/kvs_replication_test.c`。缺少这些文件时默认开启测试的全新构建会失败。补齐后可恢复完整测试。

```bash
cmake -S . -B build-reactor -DBUILD_TESTING=ON -DKVS_NETWORK=reactor
cmake --build build-reactor -j4
(cd build-reactor && ctest --output-on-failure)
```

C 客户端 `testcase` 的模式 7 会写入、删除测试键并执行 SAVE，只对独立测试实例使用。更多场景见 [tests/testcase.c](tests/testcase.c)。

## 源码导读

第一次读源码，建议跟着一条 `HSET city Hangzhou` 走完请求路径。

| 顺序 | 模块 | 阅读时要回答的问题 |
|---|---|---|
| 1 | [系统架构](docs/engineering/architecture.md) | 谁在启动时组装各模块？ |
| 2 | [网络事件循环](docs/network.md) | 三个后端如何收发数据？pending 何时更新？ |
| 3 | [服务层与会话](docs/server.md) | 同一端口如何区分客户端和复制连接？ |
| 4 | [RESP 编解码](docs/resp.md) | 38 字节如何拆成三个字段？半包怎样处理？ |
| 5 | [命令与存储](docs/storage.md) | HSET 如何找到哈希表？谁持有键值副本？ |
| 6 | [持久化与快照恢复](docs/persistence.md) | 重启时怎样避免重复回放日志？ |
| 7 | [主从复制](docs/replication.md) | 断线后如何决定补发增量还是全量同步？ |

### 按主题查阅

- **存储引擎**　[数组的空槽复用](docs/array.md) · [哈希表的冲突链](docs/hash.md) · [红黑树的旋转与删除](docs/rbtree.md) · [跳表的分层查找](docs/skiptable.md)
- **内存管理**　[分配接口与小对象池](docs/mempool.md)
- **客户端**　[Go 客户端如何收发命令](docs/client.md)
- **开发参考**　[项目 C 编码规范](docs/engineering/coding-standards.md) · [NtyCo 原始说明](NtyCo/NtyCo.md)
