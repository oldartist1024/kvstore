/*
 * 跳表存储引擎。第 0 层包含全部数据节点，高层通过 forward 引用同一批节点。
 * 节点拥有 key/value 的副本，服务端接收缓冲区可以在请求结束后复用。
 */
#include "kvstore.h"

#if ENABLE_SKIPTABLE

// 当前服务进程的跳表实例，所有 S* 命令共享它。
kvs_skiptable_t global_skiptable;

static char *copy_string(const char *str) {
    size_t size = strlen(str) + 1;
    char *copy = kvs_malloc(size);
    if (copy) memcpy(copy, str, size);
    return copy;
}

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

int kvs_skiptable_create(kvs_skiptable_t *skiptable) {
    if (!skiptable) return -1;

    skiptable->level = 0;
    skiptable->header = create_node(MAX_LEVEL, NULL, NULL);
    return skiptable->header ? 0 : -1;
}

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

int kvs_skiptable_set(kvs_skiptable_t *skiptable, char *key, char *value) {
    if (!skiptable || !skiptable->header || !key || !value) return -1;

    Node *update[MAX_LEVEL + 1];
    if (find_node(skiptable, key, update)) return 1;

    int level = random_level();
    Node *node = create_node(level, key, value);
    if (!node) return -1;

    /* 新增的层原先没有数据节点，因此从头节点接入。 */
    if (level > skiptable->level) {
        for (int i = skiptable->level + 1; i <= level; ++i)
            update[i] = skiptable->header;
        skiptable->level = level;
    }

    // 先保留每层原有的后继，再把新节点接到前驱上。
    for (int i = 0; i <= level; ++i) {
        node->forward[i] = update[i]->forward[i];
        update[i]->forward[i] = node;
    }
    return 0;
}

char *kvs_skiptable_get(kvs_skiptable_t *skiptable, char *key) {
    if (!skiptable || !skiptable->header || !key) return NULL;

    Node *node = find_node(skiptable, key, NULL);
    return node ? node->value : NULL;
}

int kvs_skiptable_mod(kvs_skiptable_t *skiptable, char *key, char *value) {
    if (!skiptable || !skiptable->header || !key || !value) return -1;

    Node *node = find_node(skiptable, key, NULL);
    if (!node) return 1;

    /* 先复制再释放，分配失败时原值仍可用。 */
    char *copy = copy_string(value);
    if (!copy) return -1;

    kvs_free(node->value);
    node->value = copy;
    return 0;
}

int kvs_skiptable_del(kvs_skiptable_t *skiptable, char *key) {
    if (!skiptable || !skiptable->header || !key) return -1;

    Node *update[MAX_LEVEL + 1];
    Node *node = find_node(skiptable, key, update);
    if (!node) return 1;

    // 仅在前驱指向目标的层摘链。目标节点可能没有更高层的 forward 槽位。
    for (int i = 0; i <= skiptable->level; ++i) {
        if (update[i]->forward[i] == node)
            update[i]->forward[i] = node->forward[i];
    }
    free_node(node);

    // 跳过已清空的高层，第 0 层始终作为查找的底层。
    while (skiptable->level > 0 && !skiptable->header->forward[skiptable->level])
        --skiptable->level;
    return 0;
}

int kvs_skiptable_exist(kvs_skiptable_t *skiptable, char *key) {
    return kvs_skiptable_get(skiptable, key) ? 0 : 1;
}

int kvs_skiptable_foreach(const kvs_skiptable_t *skiptable, int fd, kvs_snapshot_append_fn append) {
    // 第 0 层包含所有节点，沿高层访问会遗漏未出现在该层的键。
    for (const Node *node = skiptable->header->forward[0]; node; node = node->forward[0]) {
        if (kvs_snapshot_validate_entry(node->key, node->value) < 0) return -1;
        int result = append(fd, "SSET", node->key, node->value);
        if (result != 0) return result;
    }
    return 0;
}

#endif
