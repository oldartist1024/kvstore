/*
 * 文件职责：最简单的数组型 KV 引擎。
 *
 * table 是固定容量的 kvs_array_item_t 数组；每个槽位保存 key/value 指针。
 * 键查找在已使用的槽位范围内线性扫描。删除中间项会在该范围内留下空槽。
 */

#include "kvstore.h"


// 当前服务进程的数组实例，无前缀的 KV 命令共享它。
kvs_array_t global_array = {0};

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

int kvs_array_set(kvs_array_t *inst, char *key, char *value) {
	if (!inst || !key || !value) return -1;
	if (kvs_array_get(inst, key)) return 1;

	int slot = 0;
	while (slot < inst->total && inst->table[slot].key) ++slot;
	if (slot == KVS_ARRAY_SIZE) return -1;

	char *kcopy = kvs_malloc(strlen(key) + 1);
	if (!kcopy) return -2;
	char *kvalue = kvs_malloc(strlen(value) + 1);
	if (!kvalue) {
		kvs_free(kcopy);
		return -2;
	}

	strcpy(kcopy, key);
	strcpy(kvalue, value);
	inst->table[slot].key = kcopy;
	inst->table[slot].value = kvalue;
	// total 是扫描上界。复用中间空槽时，不能扩大已初始化的范围。
	if (slot == inst->total) ++inst->total;
	return 0;
}

char* kvs_array_get(kvs_array_t *inst, char *key) {

	if (inst == NULL || key == NULL) return NULL;

	int i = 0;
	for (i = 0;i < inst->total;i ++) {
		if (inst->table[i].key == NULL) {
			continue;
		}

		if (strcmp(inst->table[i].key, key) == 0) {
			return inst->table[i].value;
		}
	}

	return NULL;
}


// 中间空槽留给后续插入复用，末尾空槽则从扫描范围中去掉。
int kvs_array_del(kvs_array_t *inst, char *key) {
	if (!inst || !key) return -1;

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
		return 0;
	}
	return 1;
}

int kvs_array_mod(kvs_array_t *inst, char *key, char *value) {

	if (inst == NULL || key == NULL || value == NULL) return -1;
// error: > 1024
	if (inst->total == 0) {
		return KVS_ARRAY_SIZE;
	}
	

	int i = 0;
	for (i = 0;i < inst->total;i ++) {

		if (inst->table[i].key == NULL) {
			continue;
		}

		if (strcmp(inst->table[i].key, key) == 0) {

			char *kvalue = kvs_malloc(strlen(value) + 1);
			if (kvalue == NULL) return -2;
			memset(kvalue, 0, strlen(value) + 1);
			strncpy(kvalue, value, strlen(value));

			kvs_free(inst->table[i].value);
			inst->table[i].value = kvalue;

			return 0;
		}

	}

	return i;
}


int kvs_array_exist(kvs_array_t *inst, char *key) {

	if (!inst || !key) return -1;
	
	char *str = kvs_array_get(inst, key);
	if (!str) {
		return 1; // 
	}
	return 0;
}

int kvs_array_foreach(const kvs_array_t *inst, int fd, kvs_snapshot_append_fn append) {
	for (int i = 0; i < inst->total; ++i) {
		const kvs_array_item_t *item = &inst->table[i];
		if (!item->key) continue;
		if (kvs_snapshot_validate_entry(item->key, item->value) < 0) return -1;
		int result = append(fd, "SET", item->key, item->value);
		if (result != 0) return result;
	}
	return 0;
}
