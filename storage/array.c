/*
 * 文件职责：最简单的数组型 KV 引擎。
 *
 * table 是固定容量的 kvs_array_item_t 数组；每个槽位保存 key/value 指针。
 * 键查找在已使用的槽位范围内线性扫描。删除中间项会在该范围内留下空槽。
 */

#include "array.h"
#include "mempool/kvs_alloc.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>

// 数组引擎单槽位：key/value 均由引擎 kvs_malloc 独立持有，空槽位两者为 NULL。
typedef struct kvs_array_item_s {
	char *key;
	char *value;
} kvs_array_item_t;

#define KVS_ARRAY_SIZE		1024



/* 分配固定数量的数组槽位。注意当前只分配内存，没有显式 memset 整张 table。 */
int kvs_array_create(kvs_array_t *inst) {

	if (!inst) return -1;
	if (inst->table) {
		printf("table has alloc\n");
		return -1;
	}	
	inst->table = kvs_malloc(KVS_ARRAY_SIZE * sizeof(kvs_array_item_t));
	if (!inst->table) {
		return -1;
	}

	inst->total = 0;

	return 0;
}

// 释放扫描范围内各槽位持有的键值，再释放整张表。删除后留下的空槽可安全释放。
void kvs_array_destory(kvs_array_t *inst) {
	if (!inst || !inst->table) return;
	for (int i = 0; i < inst->total; ++i) {
		kvs_free(inst->table[i].key);
		kvs_free(inst->table[i].value);
	}
	kvs_free(inst->table);
	inst->table = NULL;
	inst->total = 0;
}

// 只插入新键。优先复用删除产生的空槽，键和值都复制成功后才写入槽位。
enum kvs_status kvs_array_set(kvs_array_t *inst, const char *key, const char *value) {
	// 1. 参数校验并查重，保证 SET 不覆盖已有键。
	if (!inst || !inst->table || !key || !value) return KVS_INVALID_ARGUMENT;
	if (kvs_array_exist(inst, key) == KVS_OK) return KVS_ALREADY_EXISTS;

	// 2. 在已扫描范围内寻找首个空槽（复用删除留下的空洞），无空槽则追加到末尾。
	int slot = 0;
	while (slot < inst->total && inst->table[slot].key) ++slot;
	if (slot == KVS_ARRAY_SIZE) return KVS_FULL;

	// 3. 独立复制键值，任一分配失败时回滚已分配的 key，不污染目标槽位。
	char *kcopy = kvs_malloc(strlen(key) + 1);
	if (!kcopy) return KVS_NOMEM;
	char *kvalue = kvs_malloc(strlen(value) + 1);
	if (!kvalue) {
		kvs_free(kcopy);
		return KVS_NOMEM;
	}

	// 4. 写入槽位；仅当占用新末尾槽位时推进扫描上界 total。
	strcpy(kcopy, key);
	strcpy(kvalue, value);
	inst->table[slot].key = kcopy;
	inst->table[slot].value = kvalue;
	if (slot == inst->total) ++inst->total;
	return KVS_OK;
}

// 线性查找并跳过空槽。命中后 out 借用槽内的值，调用方不能释放。
enum kvs_status kvs_array_get(kvs_array_t *inst, const char *key, const char **out) {
	if (!out) return KVS_INVALID_ARGUMENT;
	*out = NULL;
	if (!inst || !inst->table || !key) return KVS_INVALID_ARGUMENT;

	for (int i = 0; i < inst->total; ++i) {
		const kvs_array_item_t *item = &inst->table[i];
		if (!item->key || strcmp(item->key, key) != 0) continue;
		*out = item->value;
		return KVS_OK;
	}
	return KVS_NOT_FOUND;
}


// 中间空槽留给后续插入复用，末尾空槽则从扫描范围中去掉。
enum kvs_status kvs_array_del(kvs_array_t *inst, const char *key) {
	if (!inst || !inst->table || !key) return KVS_INVALID_ARGUMENT;

	for (int i = 0; i < inst->total; ++i) {
		kvs_array_item_t *item = &inst->table[i];
		if (!item->key || strcmp(item->key, key) != 0) continue;

		kvs_free(item->key);
		kvs_free(item->value);
		item->key = NULL;
		item->value = NULL;
		while (inst->total > 0 && !inst->table[inst->total - 1].key) {
			--inst->total;
		}
		return KVS_OK;
	}
	return KVS_NOT_FOUND;
}

// 只更新已有键。先分配并复制新值，分配失败时原值仍可读取。
enum kvs_status kvs_array_mod(kvs_array_t *inst, const char *key, const char *value) {
	if (!inst || !inst->table || !key || !value) return KVS_INVALID_ARGUMENT;

	int i = 0;
	for (i = 0;i < inst->total;i ++) {

		if (inst->table[i].key == NULL) {
			continue;
		}

		if (strcmp(inst->table[i].key, key) == 0) {

			char *kvalue = kvs_malloc(strlen(value) + 1);
			if (kvalue == NULL) return KVS_NOMEM;
			memset(kvalue, 0, strlen(value) + 1);
			strncpy(kvalue, value, strlen(value));

			kvs_free(inst->table[i].value);
			inst->table[i].value = kvalue;

			return KVS_OK;
		}

	}

	return KVS_NOT_FOUND;
}


// 复用查询的匹配规则，只返回状态，忽略借出的值。
enum kvs_status kvs_array_exist(kvs_array_t *inst, const char *key) {
	const char *value;
	return kvs_array_get(inst, key, &value);
}

// 按槽位顺序访问所有有效键值。回调非零时立即停止并把错误传给导出方。
int kvs_array_foreach(const kvs_array_t *inst, kvs_visit_fn visit, void *context) {
	for (int i = 0; i < inst->total; ++i) {
		const kvs_array_item_t *item = &inst->table[i];
		if (!item->key) continue;
		int result = visit(item->key, item->value, context);
		if (result != 0) return result;
	}
	return 0;
}
