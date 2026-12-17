/*
 * 文件职责：主 KV 服务使用的链式哈希表引擎。
 *
 * _hash 将 key 映射到固定大小的桶；发生哈希冲突时，使用单链表保存同一桶中的节点。
 * SET/GET/MOD/DEL/EXIST 都先定位桶，再沿链表比较完整 key。
 * 平均查找复杂度通常接近 O(1)，但取决于哈希分布和负载因子。
 *
 * 本引擎不加锁。项目根目录下带互斥锁的 hash.c 是独立示例，位于主服务构建目标之外。
 */

#include "hash.h"
#include "mempool/kvs_alloc.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#define MAX_KEY_LEN	128
#define MAX_VALUE_LEN	512
#define MAX_TABLE_SIZE	1024

#define ENABLE_KEY_POINTER	1


typedef struct hashnode_s {
	char *key;                // 键字符串（引擎堆分配持有）
	char *value;              // 值字符串（引擎堆分配持有）

	struct hashnode_s *next;  // 拉链法同桶下一节点指针

} hashnode_t;



// Key, Value --> 
// Modify 




//Connection 
// 'C' + 'o' + 'n'
/* 简单的字符累加哈希：将 key 中字符值相加后对桶数取模；实现简单但分布质量有限。 */
static int _hash(const char *key, int size) {

	if (!key) return -1;

	unsigned int sum = 0;
	int i = 0;

	while (key[i] != 0) {
		// 普通文本 key 可以包含 UTF-8 字节，按无符号字节累加。
		sum += (unsigned char)key[i];
		i ++;
	}

	return sum % size;

}

/* 创建哈希节点，并分别复制 key/value；节点与字符串分别分配内存。 */
hashnode_t *_create_node(const char *key, const char *value) {

	hashnode_t *node = (hashnode_t*)kvs_malloc(sizeof(hashnode_t));
	if (!node) return NULL;
	
	char *kcopy = kvs_malloc(strlen(key) + 1);
	if (kcopy == NULL) {
		kvs_free(node);
		return NULL;
	}
	memset(kcopy, 0, strlen(key) + 1);
	strncpy(kcopy, key, strlen(key));

	node->key = kcopy;

	char *kvalue = kvs_malloc(strlen(value) + 1);
	if (kvalue == NULL) { 
		kvs_free(kcopy);
		kvs_free(node);
		return NULL;
	}
	memset(kvalue, 0, strlen(value) + 1);
	strncpy(kvalue, value, strlen(value));

	node->value = kvalue;
	
	node->next = NULL;

	return node;
}


/* 初始化空桶，确保在线写入和回放都从空链表开始。 */
int kvs_hash_create(kvs_hash_t *hash) {

	if (!hash) return -1;

	hash->nodes = (hashnode_t**)kvs_malloc(sizeof(hashnode_t*) * MAX_TABLE_SIZE);
	if (!hash->nodes) return -1;
	memset(hash->nodes, 0, sizeof(hashnode_t*) * MAX_TABLE_SIZE);

	hash->max_slots = MAX_TABLE_SIZE;
	hash->count = 0; 

	return 0;
}

// 
/* 释放每个节点拥有的键值，再释放节点和桶数组。 */
void kvs_hash_destory(kvs_hash_t *hash) {

	if (!hash || !hash->nodes) return;

	int i = 0;
	for (i = 0;i < hash->max_slots;i ++) {
		hashnode_t *node = hash->nodes[i];

		while (node != NULL) { // error

			hashnode_t *tmp = node;
			node = node->next;
			hash->nodes[i] = node;
			
			kvs_free(tmp->key);
			kvs_free(tmp->value);
			kvs_free(tmp);
			
		}
	}

	kvs_free(hash->nodes);
	hash->nodes = NULL;
	
}

// 5 + 2

// 插入新键时先查重，再把独立持有键值副本的新节点接到桶头。
enum kvs_status kvs_hash_set(kvs_hash_t *hash, const char *key, const char *value) {
	if (!hash || !hash->nodes || !key || !value) return KVS_INVALID_ARGUMENT;

	// 1. 计算目标桶下标并遍历冲突链查重（同桶可能存在不同 key，必须逐个 strcmp）。
	int idx = _hash(key, MAX_TABLE_SIZE);

	hashnode_t *node = hash->nodes[idx];

	while (node != NULL) {
		if (strcmp(node->key, key) == 0) { // exist
			return KVS_ALREADY_EXISTS;
		}
		node = node->next;
	}


	// 2. 分配新节点及键值副本，采用头插法挂入桶链表并更新计数。
	hashnode_t *new_node = _create_node(key, value);
	if (!new_node) return KVS_NOMEM;
	new_node->next = hash->nodes[idx];
	hash->nodes[idx] = new_node;
	
	hash->count ++;

	return KVS_OK;
}


// 定位桶后沿冲突链比较键。命中时只借出值，不复制整个节点。
enum kvs_status kvs_hash_get(kvs_hash_t *hash, const char *key, const char **out) {
	if (!out) return KVS_INVALID_ARGUMENT;
	*out = NULL;
	if (!hash || !hash->nodes || !key) return KVS_INVALID_ARGUMENT;

	int idx = _hash(key, MAX_TABLE_SIZE);
	for (hashnode_t *node = hash->nodes[idx]; node; node = node->next) {
		if (strcmp(node->key, key) != 0) continue;
		*out = node->value;
		return KVS_OK;
	}
	return KVS_NOT_FOUND;
}


// 沿目标桶查找已有键。新值复制成功后再释放旧值，不改变链表结构。
enum kvs_status kvs_hash_mod(kvs_hash_t *hash, const char *key, const char *value) {
	if (!hash || !hash->nodes || !key || !value) return KVS_INVALID_ARGUMENT;

	int idx = _hash(key, MAX_TABLE_SIZE);

	hashnode_t *node = hash->nodes[idx];

	while (node != NULL) {

		if (strcmp(node->key, key) == 0) {
			break;
		}

		node = node->next;
	}

	if (node == NULL) {
		return KVS_NOT_FOUND;
	}

	char *kvalue = kvs_malloc(strlen(value) + 1);
	if (kvalue == NULL) return KVS_NOMEM;
	memset(kvalue, 0, strlen(value) + 1);
	strncpy(kvalue, value, strlen(value));

	kvs_free(node->value);
	node->value = kvalue;
	return KVS_OK;
}

// 返回当前节点总数，多个键落在同一个桶中也分别计数。
int kvs_hash_count(kvs_hash_t *hash) {
	return hash->count;
}

// 从冲突链表中摘除目标节点并释放其键值。
enum kvs_status kvs_hash_del(kvs_hash_t *hash, const char *key) {
	if (!hash || !hash->nodes || !key) return KVS_INVALID_ARGUMENT;

	// 1. 定位桶头；空桶直接返回未找到。
	int idx = _hash(key, MAX_TABLE_SIZE);

	hashnode_t *head = hash->nodes[idx];
	if (head == NULL) return KVS_NOT_FOUND;

	// 2. 命中桶头时直接更新桶入口指针并释放节点。
	if (strcmp(head->key, key) == 0) {
		hashnode_t *tmp = head->next;
		hash->nodes[idx] = tmp;
		
		kvs_free(head->key);
		kvs_free(head->value);
		kvs_free(head);
		hash->count --;
		
		return KVS_OK;
	}

	// 3. 非桶头则沿链表定位目标的前驱节点 cur，摘链后释放目标及其键值。
	hashnode_t *cur = head;
	while (cur->next != NULL) {
		if (strcmp(cur->next->key, key) == 0) break; // search node
		
		cur = cur->next;
	}

	if (cur->next == NULL) {
		
		return KVS_NOT_FOUND;
	}

	hashnode_t *tmp = cur->next;
	cur->next = tmp->next;
	kvs_free(tmp->key);
	kvs_free(tmp->value);
	kvs_free(tmp);
	
	hash->count --;

	return KVS_OK;
}


// 复用哈希查询，只关心是否找到键，不保留值指针。
enum kvs_status kvs_hash_exist(kvs_hash_t *hash, const char *key) {
	const char *value;
	return kvs_hash_get(hash, key, &value);
}

// 逐桶遍历完整的冲突链，保证同桶的键都被导出。任一回调失败就停止。
int kvs_hash_foreach(const kvs_hash_t *hash, kvs_visit_fn visit, void *context) {
	for (int i = 0; i < hash->max_slots; ++i) {
		for (const hashnode_t *node = hash->nodes[i]; node; node = node->next) {
			int result = visit(node->key, node->value, context);
			if (result != 0) return result;
		}
	}
	return 0;
}

#if 0
int main() {

	kvs_hash_create(&hash);

	kvs_hash_set(&hash, "Teacher1", "King");
	kvs_hash_set(&hash, "Teacher2", "Darren");
	kvs_hash_set(&hash, "Teacher3", "Mark");
	kvs_hash_set(&hash, "Teacher4", "Vico");
	kvs_hash_set(&hash, "Teacher5", "Nick");

	const char *value1;
	if (kvs_hash_get(&hash, "Teacher1", &value1) != KVS_OK) return 1;
	printf("Teacher1 : %s\n", value1);

	int ret = kvs_hash_mod(&hash, "Teacher1", "King1");
	printf("mode Teacher1 ret : %d\n", ret);
	
	const char *value2;
	if (kvs_hash_get(&hash, "Teacher1", &value2) != KVS_OK) return 1;
	printf("Teacher1 : %s\n", value2);

	ret = kvs_hash_del(&hash, "Teacher1");
	printf("delete Teacher1 ret : %d\n", ret);

	ret = kvs_hash_exist(&hash, "Teacher1");
	printf("Exist Teacher1 ret : %d\n", ret);

	kvs_hash_destory(&hash);

	return 0;
}

#endif
