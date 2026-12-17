/*
 * 跳表存储引擎。第 0 层包含全部数据节点，高层通过 forward 引用同一批节点。
 * 节点拥有 key/value 的副本，服务端接收缓冲区可以在请求结束后复用。
 */

#include "skiptable.h"
#include "mempool/kvs_alloc.h"

#include <stdlib.h>
#include <string.h>

#define MAX_LEVEL 6

typedef struct Node {
    char* key;             // 键字符串（头节点为 NULL，数据节点由引擎堆分配持有）
    char* value;           // 值字符串（头节点为 NULL，数据节点由引擎堆分配持有）
    struct Node** forward; // 各层前向指针数组，forward[0] 为最底层有序单链表
} Node;


#if ENABLE_SKIPTABLE

// 复制字符串供节点独立持有，避免保存指向请求缓冲区的指针。
static char *copy_string(const char *str) {
    size_t size = strlen(str) + 1;
    char *copy = kvs_malloc(size);
    if (copy) memcpy(copy, str, size);
    return copy;
}

// 释放单个节点拥有的字符串和索引空间，不沿 forward 释放其他节点。
static void free_node(Node *node) {
    kvs_free(node->key);
    kvs_free(node->value);
    kvs_free(node->forward);
    kvs_free(node);
}

/* level 从 0 开始计数，头节点需要覆盖全部层。 */
static Node *create_node(int level, const char *key, const char *value) {
    Node *node = kvs_malloc(sizeof(*node));
    if (!node) return NULL;

    node->key = NULL;
    node->value = NULL;
    node->forward = kvs_malloc((level + 1) * sizeof(*node->forward));
    if (!node->forward) {
        free_node(node);
        return NULL;
    }

    for (int i = 0; i <= level; ++i)
        node->forward[i] = NULL;

    /* 头节点只负责索引，不保存键值。 */
    if (key) {
        node->key = copy_string(key);
        node->value = copy_string(value);
        if (!node->key || !node->value) {
            free_node(node);
            return NULL;
        }
    }
    return node;
}

// 创建覆盖所有层的头节点，空表只启用第 0 层。
int kvs_skiptable_create(kvs_skiptable_t *skiptable) {
    if (!skiptable) return -1;

    skiptable->level = 0;
    skiptable->header = create_node(MAX_LEVEL, NULL, NULL);
    return skiptable->header ? 0 : -1;
}

// 沿底层链表释放所有节点，多个索引层指向的同一节点只释放一次。
void kvs_skiptable_destory(kvs_skiptable_t *skiptable) {
    if (!skiptable || !skiptable->header) return;

    /* 第 0 层包含所有节点，沿这一层释放即可。 */
    Node *node = skiptable->header;
    while (node) {
        Node *next = node->forward[0];
        free_node(node);
        node = next;
    }

    skiptable->header = NULL;
    skiptable->level = 0;
}

// 为新节点随机选择最高层。每次约有一半概率再升一层，最高不超过 MAX_LEVEL。
static int random_level(void) {
    int level = 0;
    while (level < MAX_LEVEL && rand() < RAND_MAX / 2)
        ++level;
    return level;
}

// 在已初始化的 skiptable 中查找 key，未找到时返回 NULL。
// update 可为 NULL。传入时至少有 skiptable->level + 1 个槽位。
// 即使未找到 key，也会写入各层的前驱。该层没有更小的键时写入头节点。
static Node *find_node(kvs_skiptable_t *skiptable, const char *key, Node **update) {
    Node *current = skiptable->header;
    for (int i = skiptable->level; i >= 0; --i) {
        while (current->forward[i] && strcmp(current->forward[i]->key, key) < 0)
            current = current->forward[i];
        if (update) update[i] = current;
    }

    current = current->forward[0];
    if (current && strcmp(current->key, key) == 0) return current;
    return NULL;
}

// 查重时同时记录各层前驱，随后把新节点一次接入所需的全部层。
enum kvs_status kvs_skiptable_set(kvs_skiptable_t *skiptable, const char *key, const char *value) {
    if (!skiptable || !skiptable->header || !key || !value) return KVS_INVALID_ARGUMENT;

    // 1. 查重并在 update[] 中记录当前各层小于 key 的最近前驱节点。
    Node *update[MAX_LEVEL + 1];
    if (find_node(skiptable, key, update)) return KVS_ALREADY_EXISTS;

    // 2. 随机生成节点层高并独立分配节点与键值副本。
    int level = random_level();
    Node *node = create_node(level, key, value);
    if (!node) return KVS_NOMEM;

    // 3. 若新层高超过当前表高，新增层的前驱统一指向哨兵头节点 header。
    if (level > skiptable->level) {
        for (int i = skiptable->level + 1; i <= level; ++i)
            update[i] = skiptable->header;
        skiptable->level = level;
    }

    // 4. 逐层将新节点接入各层有序单链表。
    for (int i = 0; i <= level; ++i) {
        node->forward[i] = update[i]->forward[i];
        update[i]->forward[i] = node;
    }
    return KVS_OK;
}

// 按键查找，命中时通过 out 借出节点内的值。
enum kvs_status kvs_skiptable_get(kvs_skiptable_t *skiptable, const char *key, const char **out) {
    if (!out) return KVS_INVALID_ARGUMENT;
    *out = NULL;
    if (!skiptable || !skiptable->header || !key) return KVS_INVALID_ARGUMENT;

    Node *node = find_node(skiptable, key, NULL);
    if (!node) return KVS_NOT_FOUND;
    *out = node->value;
    return KVS_OK;
}

// 只替换值，保留原节点的层数和所有链接。分配失败时原值不变。
enum kvs_status kvs_skiptable_mod(kvs_skiptable_t *skiptable, const char *key, const char *value) {
    if (!skiptable || !skiptable->header || !key || !value) return KVS_INVALID_ARGUMENT;

    Node *node = find_node(skiptable, key, NULL);
    if (!node) return KVS_NOT_FOUND;

    /* 先复制再释放，分配失败时原值仍可用。 */
    char *copy = copy_string(value);
    if (!copy) return KVS_NOMEM;

    kvs_free(node->value);
    node->value = copy;
    return KVS_OK;
}

// 查找并记录每层前驱，解除各层引用后才能释放目标节点。
enum kvs_status kvs_skiptable_del(kvs_skiptable_t *skiptable, const char *key) {
    if (!skiptable || !skiptable->header || !key) return KVS_INVALID_ARGUMENT;

    // 1. 定位目标节点并收集各层前驱。
    Node *update[MAX_LEVEL + 1];
    Node *node = find_node(skiptable, key, update);
    if (!node) return KVS_NOT_FOUND;

    // 2. 仅在前驱指向目标的层摘链（目标节点层高可能低于 skiptable->level），随后释放节点。
    for (int i = 0; i <= skiptable->level; ++i) {
        if (update[i]->forward[i] == node)
            update[i]->forward[i] = node->forward[i];
    }
    free_node(node);

    // 3. 收缩已变空的最高索引层，始终保留第 0 层作为底层链表。
    while (skiptable->level > 0 && !skiptable->header->forward[skiptable->level])
        --skiptable->level;
    return KVS_OK;
}

// 复用 GET 的查找和错误处理，只返回状态。
enum kvs_status kvs_skiptable_exist(kvs_skiptable_t *skiptable, const char *key) {
    const char *value;
    return kvs_skiptable_get(skiptable, key, &value);
}

// 按键序逐条交给回调，遇到第一个非零返回值就停止。
int kvs_skiptable_foreach(const kvs_skiptable_t *skiptable, kvs_visit_fn visit, void *context) {
    // 第 0 层包含所有节点，沿高层访问会遗漏未出现在该层的键。
    for (const Node *node = skiptable->header->forward[0]; node; node = node->forward[0]) {
        int result = visit(node->key, node->value, context);
        if (result != 0) return result;
    }
    return 0;
}

#endif
