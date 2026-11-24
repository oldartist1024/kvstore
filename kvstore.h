/*
 * 文件职责：KV 存储服务的公共头文件。
 *
 * 这里集中定义：
 * 1. 网络模型选择宏，以及网络服务启动函数的统一函数指针接口；
 * 2. 数组、红黑树、哈希表、跳表四种 KV 引擎的数据结构和 API；
 * 3. kvs_malloc/kvs_free 这层内存分配封装。
 *
 * 阅读提示：本文件只声明接口和数据结构，不负责具体网络收发或数据结构算法。
 * 当前 kvs_malloc/kvs_free 只是 malloc/free 的薄封装，并不是内存池。
 */

#ifndef __KV_STORE_H__
#define __KV_STORE_H__


#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <assert.h>
#include <stddef.h>


/* 网络模型编号：最终由 kvstore.c 中的条件编译分支决定启动哪个服务。 */
#define NETWORK_REACTOR 	0
#define NETWORK_PROACTOR	1
#define NETWORK_NTYCO		2

#define NETWORK_SELECT		NETWORK_REACTOR



/* 一条文本命令最多预留的 token 指针数；当前分词函数没有检查是否超过该上限。 */
#define KVS_MAX_TOKENS		128

#define ENABLE_ARRAY		1
#define ENABLE_RBTREE		1
#define ENABLE_HASH			1
#define ENABLE_SKIPTABLE    1

/* 网络层与业务协议层之间的适配接口：网络层传入请求缓冲区，返回响应字节数。 */
typedef int (*msg_handler)(char *msg, int length, char *response);


extern int reactor_start(unsigned short port, msg_handler handler);
extern int proactor_start(unsigned short port, msg_handler handler);
extern int ntyco_start(unsigned short port, msg_handler handler);



#if ENABLE_ARRAY

/* ------------------------- 数组引擎的数据结构 ------------------------- */
typedef struct kvs_array_item_s {
	char *key;
	char *value;
} kvs_array_item_t;

#define KVS_ARRAY_SIZE		1024

typedef struct kvs_array_s {
	kvs_array_item_t *table;
	int idx;
	int total;
} kvs_array_t;

// 为调用方提供的 inst 分配固定容量的槽位。首次使用前将实例清零。
// 成功返回 0，inst 为 NULL、已有 table 或分配失败时返回 -1。
int kvs_array_create(kvs_array_t *inst);
// 释放槽位数组。inst 为 NULL 时直接返回，实例本身仍由调用方管理。
// 当前实现未释放仍在表中的键值，也不重置 table。
void kvs_array_destory(kvs_array_t *inst);

// 向已初始化的 inst 插入 key 和 value 的副本。字符串参数均不可为 NULL。
// 成功返回 0，重复 key 返回 1，参数无效、容量耗尽或分配失败返回负值。
int kvs_array_set(kvs_array_t *inst, char *key, char *value);
// 返回表中借用的 value。未找到或参数为 NULL 时返回 NULL。
// 调用方只读使用。替换或删除该键后，旧 value 指针失效。
char* kvs_array_get(kvs_array_t *inst, char *key);
// 删除 key 并释放键值。参数为 NULL 时返回 -1，成功返回 0。
// 未命中返回扫描结束的下标，空表也返回 0。当前实现无法跳过中间空槽。
int kvs_array_del(kvs_array_t *inst, char *key);
// 用 value 的副本替换已有 key。成功返回 0，未找到返回正值，
// 参数为 NULL 或分配失败返回负值。分配失败时原值已被释放。
int kvs_array_mod(kvs_array_t *inst, char *key, char *value);
// 检查 key 是否存在。存在返回 0，未找到返回 1，参数为 NULL 返回 -1。
int kvs_array_exist(kvs_array_t *inst, char *key);


#endif


#if ENABLE_RBTREE

/* ------------------------- 红黑树引擎的数据结构 ------------------------- */
#define RED				1
#define BLACK 			2

#define ENABLE_KEY_CHAR		1

#if ENABLE_KEY_CHAR
typedef char* KEY_TYPE;
#else
typedef int KEY_TYPE; // key
#endif

typedef struct _rbtree_node {
	unsigned char color;
	struct _rbtree_node *right;
	struct _rbtree_node *left;
	struct _rbtree_node *parent;
	KEY_TYPE key;
	void *value;
} rbtree_node;

typedef struct _rbtree {
	rbtree_node *root;
	rbtree_node *nil;
} rbtree;


typedef struct _rbtree kvs_rbtree_t;

// 用黑色 nil 哨兵初始化调用方提供的 inst。成功返回 0，
// inst 为 NULL 时返回 1。当前实现依赖哨兵分配成功。
int kvs_rbtree_create(kvs_rbtree_t *inst);
// 释放 nil 哨兵。inst 为 NULL 时直接返回，实例本身由调用方管理。
// 当前销毁循环未能回收正常树中的数据节点。
void kvs_rbtree_destory(kvs_rbtree_t *inst);
// 复制 key 和 value，再尝试插入已初始化的 inst。参数为 NULL 返回 -1，
// 字符串分配失败返回 -2。流程返回 0 时可能已插入，也可能因 key 已存在而保留原值。
int kvs_rbtree_set(kvs_rbtree_t *inst, char *key, char *value);
// 返回节点中借用的 value。未找到或参数为 NULL 时返回 NULL。
// 调用方只读使用。替换或删除该键后，不再使用之前取得的指针。
char* kvs_rbtree_get(kvs_rbtree_t *inst, char *key);
// 删除已存在的 key，成功返回 0，参数为 NULL 返回 -1。
// 调用前应确认 key 存在。当前删除封装未处理查找未命中时返回的 nil。
int kvs_rbtree_del(kvs_rbtree_t *inst, char *key);
// 用 value 的副本替换已有 key。成功返回 0，未找到返回 1，
// 参数为 NULL 或分配失败返回负值。分配失败时原值已被释放。
int kvs_rbtree_mod(kvs_rbtree_t *inst, char *key, char *value);
// 检查 key 是否存在。存在返回 0，未找到返回 1，参数为 NULL 返回 -1。
int kvs_rbtree_exist(kvs_rbtree_t *inst, char *key);



#endif


#if ENABLE_HASH

/* ------------------------- 哈希表引擎的数据结构 ------------------------- */
#define MAX_KEY_LEN	128
#define MAX_VALUE_LEN	512
#define MAX_TABLE_SIZE	1024

#define ENABLE_KEY_POINTER	1


typedef struct hashnode_s {
	char *key;
	char *value;

	struct hashnode_s *next;
	
} hashnode_t;


typedef struct hashtable_s {

	hashnode_t **nodes; //* change **, 

	int max_slots;
	int count;

} hashtable_t;

typedef struct hashtable_s kvs_hash_t;


// 为调用方提供的 hash 分配桶数组。成功返回 0，hash 为 NULL 或分配失败返回 -1。
// 当前实现未显式初始化各桶的链表头。
int kvs_hash_create(kvs_hash_t *hash);
// 释放节点结构和桶数组。hash 为 NULL 时直接返回，实例本身由调用方管理。
// 当前实现未释放节点中单独分配的键值。
void kvs_hash_destory(kvs_hash_t *hash);
// 在已初始化的 hash 中插入 key 和 value 的副本。成功返回 0，
// 重复 key 返回 1，参数为 NULL 返回 -1。当前实现依赖新节点分配成功。
int kvs_hash_set(hashtable_t *hash, char *key, char *value);
// 返回桶中节点持有的 value。未找到或参数为 NULL 时返回 NULL。
// 调用方只读借用。替换或删除该键后，不再使用之前取得的指针。
char * kvs_hash_get(kvs_hash_t *hash, char *key);
// 用 value 的副本替换已有 key。value 必须是有效字符串。
// 成功返回 0，未找到返回 1，hash 或 key 为 NULL 返回 -1，分配失败返回 -2。
// 分配新值前会释放原值。
int kvs_hash_mod(kvs_hash_t *hash, char *key, char *value);
// 从哈希表移除 key。成功返回 0，未找到返回 -1，参数为 NULL 返回 -2。
int kvs_hash_del(kvs_hash_t *hash, char *key);
// 检查 key 是否存在。存在返回 0，未找到或参数为 NULL 返回 1。
int kvs_hash_exist(kvs_hash_t *hash, char *key);


#endif



#if ENABLE_SKIPTABLE
/* ------------------------- 跳表引擎的数据结构 ------------------------- */

#define MAX_LEVEL 6

typedef struct Node {
    char* key;
    char* value;
    struct Node** forward;
} Node;

typedef struct SkipList {
    int level;
    Node* header;
} SkipList;

typedef struct SkipList kvs_skiptable_t;

// 初始化调用方提供的 skiptable。成功返回 0，参数为 NULL 或头节点分配失败返回 -1。
int kvs_skiptable_create(kvs_skiptable_t *skiptable);
// 释放引擎拥有的节点和键值，并清空头节点指针。实例本身由调用方管理。
// skiptable 为 NULL 或头节点为空时直接返回。
void kvs_skiptable_destory(kvs_skiptable_t *skiptable);
// 插入 key 和 value 的副本。成功返回 0，重复时保留原值并返回 1。
// 参数无效或内存分配失败返回 -1。
int kvs_skiptable_set(kvs_skiptable_t *skiptable, char* key, char* value);
// 返回引擎持有的 value。未命中或参数无效时返回 NULL。
// 调用方只读借用。替换该值、删除该键或销毁表都会使指针失效。
char* kvs_skiptable_get(kvs_skiptable_t *skiptable, char* key);
// 用 value 的副本替换已有 key。成功返回 0，未找到返回 1，
// 参数无效或分配失败返回 -1。分配失败时原值保留。
int kvs_skiptable_mod(kvs_skiptable_t *skiptable, char* key, char* value);
// 删除指定 key 并释放键值。成功返回 0，未找到返回 1，参数无效返回 -1。
int kvs_skiptable_del(kvs_skiptable_t *skiptable, char* key);
// 检查 key 是否存在。存在返回 0，未找到或参数无效返回 1。
int kvs_skiptable_exist(kvs_skiptable_t *skiptable, char* key);


# endif


//内存分配相关
/* 统一内存分配入口，方便未来替换成内存池；当前实现仍然直接调用 malloc/free。 */
void *kvs_malloc(size_t size);
void kvs_free(void *ptr);




#endif



