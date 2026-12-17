#ifndef KVS_DATASET_H
#define KVS_DATASET_H

#include "array.h"
#include "hash.h"
#include "rbtree.h"
#include "skiptable.h"

// 命令层和存储协调层共享的在线数据集容器；全量恢复时另建 staging 实例，校验完成前不触碰在线数据。
struct kvs_dataset {
#if ENABLE_ARRAY
    kvs_array_t array;          // 数组引擎实例（对应 SET/GET/DEL/MOD/EXIST）
#endif
#if ENABLE_RBTREE
    kvs_rbtree_t rbtree;        // 红黑树引擎实例（对应 RSET/RGET/RDEL/RMOD/REXIST）
#endif
#if ENABLE_HASH
    kvs_hash_t hash;            // 哈希表引擎实例（对应 HSET/HGET/HDEL/HMOD/HEXIST）
#endif
#if ENABLE_SKIPTABLE
    kvs_skiptable_t skiptable;  // 跳表引擎实例（对应 SSET/SGET/SDEL/SMOD/SEXIST）
#endif
};

// 返回当前在线数据集的借用指针。全量安装会替换其中的引擎，旧引擎借出的值随之失效。
struct kvs_dataset *kvs_active_dataset(void);
// 实现在 kvstore.c，复用命令解析后的校验和引擎分发。
// 只修改指定数据集，既不追加日志也不传播。value 为 NULL 表示省略该字段。
enum kvs_status kvs_dataset_write(struct kvs_dataset *dataset, const char *name,
                                  const char *key, const char *value);

#endif
