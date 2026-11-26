/*
 * 文件职责：主 KV 服务使用的链式哈希表引擎。
 *
 * _hash 将 key 映射到固定大小的桶；发生哈希冲突时，使用单链表保存同一桶中的节点。
 * SET/GET/MOD/DEL/EXIST 都先定位桶，再沿链表比较完整 key。
 * 平均查找复杂度通常接近 O(1)，但取决于哈希分布和负载因子。
 *
 * 本引擎不加锁。带互斥锁的 hash.c 是独立示例，位于主服务构建目标之外。
 */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <pthread.h>


#include "kvstore.h"


// Key, Value --> 
// Modify 



// 当前服务进程的哈希表实例，所有 H* 命令共享它。
kvs_hash_t global_hash;


//Connection 
// 'C' + 'o' + 'n'
/* 简单的字符累加哈希：将 key 中字符值相加后对桶数取模；实现简单但分布质量有限。 */
static int _hash(char *key, int size) {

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
hashnode_t *_create_node(char *key, char *value) {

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

// mp
int kvs_hash_set(kvs_hash_t *hash, char *key, char *value) {

	if (!hash || !key || !value) return -1;

	int idx = _hash(key, MAX_TABLE_SIZE);

	hashnode_t *node = hash->nodes[idx];

	// 同一桶可以存放不同的键，比较完整的 key 才能确认是否重复。
	while (node != NULL) {
		if (strcmp(node->key, key) == 0) { // exist
			return 1;
		}
		node = node->next;
	}


	hashnode_t *new_node = _create_node(key, value);
	if (!new_node) return -2;
	// 先连到旧链表头，再更新桶头，原有节点仍可从桶中访问。
	new_node->next = hash->nodes[idx];
	hash->nodes[idx] = new_node;
	
	hash->count ++;

	return 0;
}


char * kvs_hash_get(kvs_hash_t *hash, char *key) {

	if (!hash || !key) return NULL;

	int idx = _hash(key, MAX_TABLE_SIZE);

	hashnode_t *node = hash->nodes[idx];

	while (node != NULL) {

		if (strcmp(node->key, key) == 0) {
			return node->value;
		}

		node = node->next;
	}

	return NULL;

}


int kvs_hash_mod(kvs_hash_t *hash, char *key, char *value) {

	if (!hash || !key || !value) return -1;

	int idx = _hash(key, MAX_TABLE_SIZE);

	hashnode_t *node = hash->nodes[idx];

	while (node != NULL) {

		if (strcmp(node->key, key) == 0) {
			break;
		}

		node = node->next;
	}

	if (node == NULL) {
		return 1;
	}

	char *kvalue = kvs_malloc(strlen(value) + 1);
	if (kvalue == NULL) return -2;
	memset(kvalue, 0, strlen(value) + 1);
	strncpy(kvalue, value, strlen(value));

	kvs_free(node->value);
	node->value = kvalue;
	return 0;
}

int kvs_hash_count(kvs_hash_t *hash) {
	return hash->count;
}

/* 从冲突链表中摘除目标节点并释放其键值。 */
int kvs_hash_del(kvs_hash_t *hash, char *key) {
	if (!hash || !key) return -2;

	int idx = _hash(key, MAX_TABLE_SIZE);

	hashnode_t *head = hash->nodes[idx];
	if (head == NULL) return -1; // noexist
	// head node
	if (strcmp(head->key, key) == 0) {
		hashnode_t *tmp = head->next;
		hash->nodes[idx] = tmp;
		
		kvs_free(head->key);
		kvs_free(head->value);
		kvs_free(head);
		hash->count --;
		
		return 0;
	}

	hashnode_t *cur = head;
	while (cur->next != NULL) {
		if (strcmp(cur->next->key, key) == 0) break; // search node
		
		cur = cur->next;
	}

	if (cur->next == NULL) {
		
		return -1;
	}

	hashnode_t *tmp = cur->next;
	cur->next = tmp->next;
	kvs_free(tmp->key);
	kvs_free(tmp->value);
	kvs_free(tmp);
	
	hash->count --;

	return 0;
}


int kvs_hash_exist(kvs_hash_t *hash, char *key) {

	char *value = kvs_hash_get(hash, key);
	if (!value) return 1;

	return 0;
	
}

int kvs_hash_foreach(const kvs_hash_t *hash, int fd, kvs_snapshot_append_fn append) {
	for (int i = 0; i < hash->max_slots; ++i) {
		for (const hashnode_t *node = hash->nodes[i]; node; node = node->next) {
			if (kvs_snapshot_validate_entry(node->key, node->value) < 0) return -1;
			int result = append(fd, "HSET", node->key, node->value);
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

	char *value1 = kvs_hash_get(&hash, "Teacher1");
	printf("Teacher1 : %s\n", value1);

	int ret = kvs_hash_mod(&hash, "Teacher1", "King1");
	printf("mode Teacher1 ret : %d\n", ret);
	
	char *value2 = kvs_hash_get(&hash, "Teacher1");
	printf("Teacher2 : %s\n", value1);

	ret = kvs_hash_del(&hash, "Teacher1");
	printf("delete Teacher1 ret : %d\n", ret);

	ret = kvs_hash_exist(&hash, "Teacher1");
	printf("Exist Teacher1 ret : %d\n", ret);

	kvs_hash_destory(&hash);

	return 0;
}

#endif


