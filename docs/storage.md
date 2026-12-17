# 命令与存储

[源码导读](../README.md#源码导读) · [下一篇：持久化与快照恢复](persistence.md)

## 从字节到引擎

```text
kvs_resp_parse_command → dispatch_command → kvs_resp_protocol
                                              ↓
               kvs_hash_set ← execute_hash ← execute_command
```

[RESP 解析器](../kvs_resp.c) 按长度切分字段，返回完整、未收全或错误。字段引用输入缓冲。[会话层](../server/session.c) 检查内嵌 NUL，借用每个字段末尾的 CR 写入字符串结束符。复制控制命令由复制核心优先处理。

[命令表](../kvstore.c) 将命令名映射到引擎和操作。`HSET` 与 `RSET` 选择不同引擎，共用 `OP_SET` 的参数和权限规则。增加命令时先看 `commands`、`operations` 和 `execute_command`，写命令还要检查日志回放与复制。

## 谁持有数据

[数据集](../storage/kvs_dataset.h) 按值容纳四个独立引擎实例。[存储协调层](../storage/kvs_storage.c) 持有在线数据集 `active`，全量安装时另外创建 `staging`。命令层通过 `kvs_active_dataset()` 借用在线数据集。

| 引擎 | 模块导读与源码 | 查找时关注 |
|---|---|---|
| [数组](array.md) | [array.h](../storage/array.h) · [array.c](../storage/array.c) | 线性扫描、删除后的空槽 |
| [红黑树](rbtree.md) | [rbtree.h](../storage/rbtree.h) · [rbtree.c](../storage/rbtree.c) | nil 哨兵、旋转、颜色修复 |
| [哈希表](hash.md) | [hash.h](../storage/hash.h) · [hash.c](../storage/hash.c) | 桶定位和冲突链。根目录 hash.c 是独立示例 |
| [跳表](skiptable.md) | [skiptable.h](../storage/skiptable.h) · [skiptable.c](../storage/skiptable.c) | 上层跳跃定位，第 0 层串起全部节点 |

[公共约定](../storage/kvs_engine.h) 统一操作状态和遍历回调。SET 与 MOD 复制输入，GET 借出的值在修改、删除或切换数据集后可能失效。命令层及时编码响应。GET 未命中返回 RESP null，区别于空字符串。[分配入口与内存池](mempool.md) 默认使用系统 malloc/free。将 kvs_alloc.c 中的 ENABLE_MEMPOOL 改为 1 并重新编译后，1～2048 字节走单线程内存池，更大的对象仍走系统分配器。释放时按 Slab 地址范围判断归属。

## 为什么有两个执行入口

- `kvs_resp_protocol` 服务外部请求。成功写入后追加日志、传播并返回响应。
- `kvs_dataset_write` 对指定数据集执行写命令。回放时避免把同一条记录再写回日志。从节点应用实时增量时由 `kvs_storage_apply_replicated_write` 另行追加一次本地日志。
