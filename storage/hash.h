#pragma once

#include "kvs_engine.h"

// 哈希表实例由调用方持有。节点布局和内存管理仅在 hash.c 中定义。
typedef struct hashtable_s {
    struct hashnode_s **nodes;  // 哈希桶指针数组（长度为 max_slots）
    int max_slots;              // 桶数组容量（默认 MAX_TABLE_SIZE）
    int count;                  // 当前存储的键值对总数
} hashtable_t;
typedef struct hashtable_s kvs_hash_t;

// 为调用方提供的 hash 分配桶数组。成功返回 0，hash 为 NULL 或分配失败返回 -1。
int kvs_hash_create(kvs_hash_t *hash);
// 释放节点及其键值和桶数组。实例本身由调用方管理。
void kvs_hash_destory(kvs_hash_t *hash);
enum kvs_status kvs_hash_set(kvs_hash_t *hash, const char *key, const char *value);
enum kvs_status kvs_hash_get(kvs_hash_t *hash, const char *key, const char **out);
enum kvs_status kvs_hash_mod(kvs_hash_t *hash, const char *key, const char *value);
enum kvs_status kvs_hash_del(kvs_hash_t *hash, const char *key);
enum kvs_status kvs_hash_exist(kvs_hash_t *hash, const char *key);
int kvs_hash_foreach(const kvs_hash_t *hash, kvs_visit_fn visit, void *context);
