# 数组引擎

[源码导读](../README.md#源码导读)

[结构定义](../storage/array.h) · [实现](../storage/array.c) · [命令与存储](storage.md)

`SET / GET / MOD / DEL / EXIST` 操作一张固定 1024 个槽位的表。每个槽位持有键和值的副本，`key == NULL` 表示空槽。

## 删除后为什么还要继续找

```text
操作                槽 0    槽 1    槽 2    total
依次插入 a b c        a       b       c       3
DEL b                a       ·       c       3
SET d 4              a       d       c       3
DEL c                a       d       ·       2
```

删除 b 后，查找 c 仍需跳过中间的空槽。`kvs_array_get` 扫描区间为 `[0, total)`。这里以实现为准，头文件把 `total` 注释为有效键数，但实现用它记录扫描上界，`idx` 没有参与查找。

## 对照实现

- `kvs_array_set` 先查重，再找第一个空槽。键和值都复制成功后才写入，表满返回 `KVS_FULL`。
- `kvs_array_del` 释放键值并清空槽位，从尾部连续缩短扫描范围。
- `kvs_array_foreach` 跳过空槽，把每一对有效键值交给访问回调。
