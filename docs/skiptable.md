# 跳表引擎

[源码导读](../README.md#源码导读)

[结构定义](../storage/skiptable.h) · [实现](../storage/skiptable.c) · [命令与存储](storage.md)

`SSET / SGET / SMOD / SDEL / SEXIST` 共用有序链表。第 0 层包含所有键，较高层只串联部分节点。`level` 是最高层下标，`MAX_LEVEL=6` 对应最多 7 层。

## 以查找 d 为例

```text
层 2    header ──────────────────→ e
层 1    header ──────→ b ────────→ e
层 0    header → a → b → c → d → e
```

`find_node` 从最高层向下走。只要下一节点的键严格小于 d 就前进，否则下降一层。第 2 层停在 header，第 1 层停在 b，第 0 层停在 c，最后检查 c 的下一个节点是否为 d。

## 为什么要记录 update 数组

- 查询只关心命中节点，`update` 可以传 NULL。
- 插入时保存每一层的前驱。若图中原先没有 d，前驱仍是 header、b、c。假设 `random_level` 返回 1，就在第 0 层的 c 后、第 1 层的 b 后接入 d。
- 删除时沿各层前驱绕过目标节点，再释放目标。`kvs_skiptable_foreach` 只沿第 0 层遍历，避免同一个键被访问多次。

`random_level` 从 0 开始，每次约有一半概率升一层。因此同一组键重新插入后，上层结构可能不同。
