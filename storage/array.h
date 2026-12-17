#pragma once

#include "kvs_engine.h"

// 数组实例由调用方持有。槽位布局和内存管理仅在 array.c 中定义。
typedef struct kvs_array_s {
    struct kvs_array_item_s *table;  // 固定长度 KVS_ARRAY_SIZE 的槽位数组
    int idx;                         // 历史高水位下标（当前已扫描上限）
    int total;                       // 当前有效键值对总数（删除时递减）
} kvs_array_t;

// 为调用方提供的 inst 分配固定容量的槽位。首次使用前将实例清零。
// 成功返回 0，inst 为 NULL、已有 table 或分配失败时返回 -1。
int kvs_array_create(kvs_array_t *inst);
// 释放仍在表中的键值和槽位数组。实例本身由调用方管理，可重新初始化。
void kvs_array_destory(kvs_array_t *inst);

enum kvs_status kvs_array_set(kvs_array_t *inst, const char *key, const char *value);
enum kvs_status kvs_array_get(kvs_array_t *inst, const char *key, const char **out);
enum kvs_status kvs_array_mod(kvs_array_t *inst, const char *key, const char *value);
enum kvs_status kvs_array_del(kvs_array_t *inst, const char *key);
enum kvs_status kvs_array_exist(kvs_array_t *inst, const char *key);
int kvs_array_foreach(const kvs_array_t *inst, kvs_visit_fn visit, void *context);
