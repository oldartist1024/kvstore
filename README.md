# XU-KVStore
## Build on Linux

需要 CMake 3.18 或更新版本、C 编译器，以及 liburing 开发包（Ubuntu 上为 `liburing-dev`）。

```bash
cmake -S . -B build
cmake --build build --parallel
```

也可以在项目根目录运行 `make`。服务端和测试客户端分别位于
`build/kvstore` 和 `build/testcase`。

启动服务端后，在另一个终端运行跳表的功能测试（模式 4）和性能测试（模式 5）。

```bash
./build/kvstore 28888
```

```bash
./build/testcase 127.0.0.1 28888 4
./build/testcase 127.0.0.1 28888 5
```

### 面试题
1. 为什么会实现kvstore，使用场景在哪里？
2. reactor, ntyco, io_uring的三种网络模型的性能差异？
3. 多线程的kvstore该如何改进？
4. 私有协议如何设计会更加安全可靠？
5. 协议改进以后，对已有的代码有哪些改变？
6. kv引擎实现了哪些？
7. 每个kv引擎的使用场景，以及性能差异？
8. 测试用例如何实现？并且保证代码覆盖率超过90%
9. 网络并发量如何？qps如何？
10. 能够跟哪些系统交互使用？


### 架构设计
![image](https://disk.0voice.com/p/py)





---

## 代码阅读索引（中文注释版）

建议按以下顺序阅读：

1. `kvstore.c`：业务入口、文本命令解析、协议分发，以及网络模型选择。
2. `kvstore.h`：公共数据结构、引擎 API 和网络模型接口。
3. `kvs_array.c`：最简单的数组 KV 引擎。
4. `kvs_hash.c`：链式哈希表 KV 引擎。
5. `kvs_rbtree.c`：红黑树算法和 KV 接口封装。
6. `reactor.c`：epoll Reactor 网络模型。
7. `proactor.c`：liburing/io_uring 异步 IO 示例。
8. `ntyco.c`：基于外部 NtyCo 库的协程网络模型。
9. `testcase.c`：单连接顺序功能测试和简单 QPS 统计。

`hash.c` 和 `kvs_skiptable.c` 是独立的数据结构示例；它们不是主 KV 服务当前使用的哈希引擎/跳表引擎。

## 当前代码边界与注意事项

- `kvs_malloc()` / `kvs_free()` 只是 `malloc()` / `free()` 的封装，没有内存池。
- 当前主服务没有 LRU 缓存结构，也没有访问时间维护或淘汰逻辑。
- 主服务的 `kvs_hash.c`、数组引擎和红黑树引擎均未实现并发锁；`hash.c` 的 mutex 只保护独立示例。
- 没有 BEGIN/COMMIT/ROLLBACK 等事务接口，也没有事务队列或事务串行化管理器。
- `reactor.c` 是单线程 epoll 事件循环；`ntyco.c` 是协程式连接处理；`proactor.c` 是 io_uring 完成事件循环。IO 模型本身不等于事务机制。
- TCP 是字节流，当前收发代码普遍按一次 recv/read 处理一条命令，未完整解决粘包、拆包和部分发送。
- `Makefile` 依赖外部 `NtyCo/` 目录，但该目录未包含在本压缩包中；`reactor.c` 也未列入当前主 Makefile 的 SRCS。
- `kvstore.c` 中 `NETWORK_PROACTOR` 与 `NETWORK_NTYCO` 对应的启动函数疑似互换，详见代码注释。

本次中文注释版只增加说明性注释和学习文档，没有修复上述代码问题，也没有改变原有业务逻辑。




