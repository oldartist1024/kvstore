# 哈希表引擎

[源码导读](../README.md#源码导读)

[结构定义](../storage/hash.h) · [服务端实现](../storage/hash.c) · [命令与存储](storage.md)

`HSET / HGET / HMOD / HDEL / HEXIST` 共用 1024 个桶。阅读服务端请打开 `storage/hash.c`，根目录的同名文件是独立示例。

## 两个键落在同一桶

`_hash` 将键的无符号字节逐个累加，再对桶数取模。`ab` 和 `ba` 的字节和都是 195。依次插入它们后，链表如下。

```text
nodes[195] → [ba, 2] → [ab, 1] → NULL
```

1. `HSET ab 1` 创建第一个节点。`_create_node` 分别申请节点、键和值的空间。
2. `HSET ba 2` 在桶内逐个 `strcmp` 查重，确认键不同后将新节点插到链头。
3. `HGET ab` 先比较 ba，再命中 ab。桶号只能缩小搜索范围。
4. `HDEL ba` 删除链头后，桶指针指向 ab。删除链中节点时需要让前驱跳过目标节点。

`kvs_hash_foreach` 逐桶访问冲突链。遍历顺序取决于桶号和链内顺序。当前散列算法对字节排列不敏感，同一组字符的不同排列会落到同一条链上。
