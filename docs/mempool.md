# 内存分配与小对象池

[源码导读](../README.md#源码导读)

[分配入口](../mempool/kvs_alloc.c) · [池接口](../mempool/kvs_mempool.h) · [池实现](../mempool/kvs_mempool.c)

## 一次 HSET 分配了什么

[哈希表的 _create_node](../storage/hash.c) 分别为节点、键副本和值副本调用 `kvs_malloc`。字符串要多留一个字节存结束符，所以 `city` 申请 5 字节，`Hangzhou` 申请 9 字节。

| 入口 | 当前行为 |
|---|---|
| `ENABLE_MEMPOOL=0`（默认） | `kvs_malloc / kvs_free` 直接使用系统分配器 |
| 开启后申请 1～2048 字节 | 首次申请创建进程共享的单线程池，两个字符串各占一个 16 字节块 |
| 开启后申请超过 2048 字节 | 仍使用系统分配器 |

[服务端构建清单](../CMakeLists.txt) 选用 `kvs_mempool.c`。同目录的 `mempool.c` 是另一套实现，不在这条调用路径中。

## 假设开启池，申请 40 字节

```text
pool->slabs[2] → 48 B 规格的 Slab → 同规格的下一个 Slab
                     ├─ free_list → 空闲块 → 空闲块
                     ├─ used      → 每块一位，1 表示已分配
                     └─ free_count
```

1. `kvs_mempool_alloc` 从 16、32、48、64、128、256、512、1024、2048 中选能容纳请求的最小规格。
2. 跳过已满的 Slab。找不到空块时，`create_slab` 将 64 KiB 数据区切成 1365 个 48 字节块，末尾 16 字节不参与分配。
3. 从空闲链表摘下首块，设置位图并减少空闲计数。空闲时块首保存下一个地址，分配后这段空间交给调用方。

## 释放时为何不用传大小

`find_slab` 逐个检查地址范围，找到所属 Slab 后，用偏移量和块大小算出块编号。归还时检查块边界和位图，清除对应位，再把块插回链头。

- `KVS_MEMPOOL_OK` 表示归还成功。空闲块可复用，整块 Slab 留到池销毁时释放。
- `KVS_MEMPOOL_NOT_OWNED` 表示地址在池外。`kvs_free` 将其交给系统 `free`，调用方仍须保证地址来自合法分配。
- `KVS_MEMPOOL_INVALID` 表示池内地址非法或块已归还，封装层调用 `abort`。位图无法区分地址复用前后的两个指针。
