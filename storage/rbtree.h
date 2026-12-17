#pragma once

#include "kvs_engine.h"

// 红黑树实例由调用方持有。节点布局和内存管理仅在 rbtree.c 中定义。
typedef struct _rbtree {
    struct _rbtree_node *root;  // 树根指针（空树时等于 nil）
    struct _rbtree_node *nil;   // 统一黑色哨兵叶子节点，消除大量 NULL 判空分支
} rbtree;
typedef struct _rbtree kvs_rbtree_t;

// 用黑色 nil 哨兵初始化调用方提供的 inst。成功返回 0，
// inst 为 NULL 时返回 1，哨兵分配失败时返回负值。
int kvs_rbtree_create(kvs_rbtree_t *inst);
// 释放树节点及其键值和 nil 哨兵。实例本身由调用方管理。
void kvs_rbtree_destory(kvs_rbtree_t *inst);
enum kvs_status kvs_rbtree_set(kvs_rbtree_t *inst, const char *key, const char *value);
enum kvs_status kvs_rbtree_get(kvs_rbtree_t *inst, const char *key, const char **out);
enum kvs_status kvs_rbtree_mod(kvs_rbtree_t *inst, const char *key, const char *value);
enum kvs_status kvs_rbtree_del(kvs_rbtree_t *inst, const char *key);
enum kvs_status kvs_rbtree_exist(kvs_rbtree_t *inst, const char *key);
int kvs_rbtree_foreach(const kvs_rbtree_t *inst, kvs_visit_fn visit, void *context);
