#pragma once

#include "kvs_engine.h"

// 跳表实例由调用方持有。节点布局和内存管理仅在 skiptable.c 中定义。
typedef struct SkipList {
    int level;            // 当前跳表实际使用的最高层索引（从 0 开始）
    struct Node *header;  // 哨兵头节点，持有从第 0 层到最高层的前向指针
} SkipList;
typedef struct SkipList kvs_skiptable_t;

// 初始化调用方提供的 skiptable。成功返回 0，参数为 NULL 或头节点分配失败返回 -1。
int kvs_skiptable_create(kvs_skiptable_t *skiptable);
// 释放引擎拥有的节点和键值，并清空头节点指针。实例本身由调用方管理。
// skiptable 为 NULL 或头节点为空时直接返回。
void kvs_skiptable_destory(kvs_skiptable_t *skiptable);
enum kvs_status kvs_skiptable_set(kvs_skiptable_t *skiptable, const char *key, const char *value);
enum kvs_status kvs_skiptable_get(kvs_skiptable_t *skiptable, const char *key, const char **out);
enum kvs_status kvs_skiptable_mod(kvs_skiptable_t *skiptable, const char *key, const char *value);
enum kvs_status kvs_skiptable_del(kvs_skiptable_t *skiptable, const char *key);
enum kvs_status kvs_skiptable_exist(kvs_skiptable_t *skiptable, const char *key);
int kvs_skiptable_foreach(const kvs_skiptable_t *skiptable, kvs_visit_fn visit, void *context);
