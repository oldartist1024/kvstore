# 持久化与快照恢复

[源码导读](../README.md#源码导读) · [下一篇：主从复制](replication.md)

## 进程重启时怎样恢复

```text
启动恢复    snapshot.log → incre.log → apply_record → 指定数据集
本地保存    active → export_records → 临时快照 → 发布 → 清理增量
全量安装    收到的快照 → 临时文件 → 回放到 staging → 发布 → 切换 active
```

[持久化入口](../persistence/kvs_persistence.c) 管理文件锁、日志和保存条件。[记录编解码](../persistence/records.c) 复用 RESP 格式。[存储层](../storage/kvs_storage.c) 注册 `export_records` 和 `apply_record`，持久化核心无需知道哈希节点或树节点如何排列。

默认增量达到 32 MiB 时触发保存，或累计至少 100 次写入且距上次保存至少 60 秒。普通日志追加使用 write，每条命令没有单独 fsync。客户端收到 OK 时，突然断电仍可能丢失最近的写入。

[快照提交](../persistence/snapshot.c) 先同步临时文件，创建硬链接标记 `snapshot.log.pending` 并同步目录，再 rename 发布快照。随后截断并同步旧增量，删除标记并再次同步目录。文件系统须支持硬链接和目录 fsync。

如果发布后清理失败，服务停止写入。重启时检查标记与正式快照是否指向同一文件，判断是否需要完成旧日志清理，避免重复回放。损坏记录会阻止恢复。


## 快照发布中断后怎样判断进度

读 [snapshot.c](../persistence/snapshot.c) 时，把写入端的 `commit_snapshot` 与启动端的 `recover_snapshot` 对照起来。

| 启动时观察到的文件 | 恢复动作 |
|---|---|
| 没有 pending 标记 | 按正常顺序读取快照和增量 |
| 标记指向新文件，正式快照尚未切换 | 清理未发布的标记，保留旧增量 |
| 标记与正式快照指向同一文件 | 新快照已经包含旧增量，先完成清理再继续恢复 |

例如 `HSET city Hangzhou` 已经写入新快照，若再回放同一条旧增量，插入会因键已存在而失败。标记用来判断这条旧记录是否已经被快照覆盖。
