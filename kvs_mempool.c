// 独立固定块池：单线程使用，每次返回 32 字节，块内容不保证清零。
// 尚未接入 kvs_malloc/kvs_free；调用方不能把池内地址交给 libc free/realloc。
// Pool 持有 Slab 链表；每个 Slab 的数据区切成 2048 个块，管理信息另行分配。
// 单块归还后留在池内复用，全部 Slab 在 destroy 时统一释放。
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// BLOCK_SIZE 的单位是字节：每次 alloc 返回 32B，不是 32KiB。
#define KVS_MEMPOOL_BLOCK_SIZE 32
#define KVS_MEMPOOL_SLAB_SIZE (64 * 1024)
#define KVS_MEMPOOL_BLOCK_COUNT (KVS_MEMPOOL_SLAB_SIZE / KVS_MEMPOOL_BLOCK_SIZE)

// 空闲块要放得下指针；块的步长还要保持 malloc 提供的普通对象对齐。
_Static_assert(KVS_MEMPOOL_BLOCK_SIZE >= sizeof(void *), "block must hold a free-list pointer");
_Static_assert(KVS_MEMPOOL_BLOCK_SIZE % _Alignof(max_align_t) == 0,
               "block must preserve malloc alignment");

// 数据区单独 malloc，保证对齐，也让调用方能在块内存放不同类型的对象。
// used 的一个 bit 对应一个块；只有空闲块的开头保存下一个空闲块的地址。
struct kvs_mempool_slab {
    unsigned char *data;  // 64KiB 数据区起点，不保证按 64KiB 对齐。
    void *free_list;      // 本 Slab 的空闲块链表头；满时为 NULL。
    size_t free_count;   // 与空闲链表中的块数保持一致。
    unsigned char used[(KVS_MEMPOOL_BLOCK_COUNT + 7) / 8];  // 1 为已分配，0 为空闲。
    struct kvs_mempool_slab *next;
};

// 池只保存 Slab 链表头；不同 Slab 各自维护空闲链表和分配状态。
typedef struct kvs_mempool_s {
    struct kvs_mempool_slab *slabs;
} kvs_mempool_t;

// 创建空池，首次申请时才分配 Slab。失败返回 NULL。
kvs_mempool_t *kvs_mempool_create(void);
// 取得一个 32 字节块。失败返回 NULL；归还后旧指针不能继续使用。
void *kvs_mempool_alloc(kvs_mempool_t *pool);
// 归还尚未释放的块，NULL 无操作。成功返回 0，非本池块或重复释放返回 -1。
int kvs_mempool_free(kvs_mempool_t *pool, void *ptr);
// 释放池及其全部 Slab，包括未归还的块。NULL 无操作，所有旧地址随即失效。
void kvs_mempool_destroy(kvs_mempool_t *pool);

// 先备齐 Slab 资源，再交给调用方挂链，失败不改变原池。
static struct kvs_mempool_slab *create_slab(void) {
    // 清零管理结构，使所有 Bitmap 位初始为 0，next 初始为 NULL。
    struct kvs_mempool_slab *slab = calloc(1, sizeof(*slab));
    if (!slab) return NULL;
    slab->data = malloc(KVS_MEMPOOL_SLAB_SIZE);
    if (!slab->data) {
        free(slab);
        return NULL;
    }

    // 借用空闲块的开头串起链表，不额外分配链表节点。
    // 最后一个有效块内写入 NULL，不能在循环结束后的数据区尾部写指针。
    for (size_t i = 0; i < KVS_MEMPOOL_BLOCK_COUNT; ++i) {
        unsigned char *block = slab->data + i * KVS_MEMPOOL_BLOCK_SIZE;
        void *next = i + 1 < KVS_MEMPOOL_BLOCK_COUNT
                         ? block + KVS_MEMPOOL_BLOCK_SIZE : NULL;
        // memcpy 存储指针值，避免用强制转换后的指针类型访问块内容。
        memcpy(block, &next, sizeof(next));
    }
    slab->free_list = slab->data;
    slab->free_count = KVS_MEMPOOL_BLOCK_COUNT;
    return slab;
}

// 只创建池控制结构，避免空池提前占用一整块 Slab。
kvs_mempool_t *kvs_mempool_create(void) {
    return calloc(1, sizeof(kvs_mempool_t));
}

// 从可用 Slab 取块；返回的全部 32 字节均可使用，但调用方必须自行初始化。
void *kvs_mempool_alloc(kvs_mempool_t *pool) {
    if (!pool) {
        errno = EINVAL;
        return NULL;
    }

    // 先复用现有空间；遍历不到可用 Slab 时才扩容。当前查找最坏为 O(Slab 数)。
    struct kvs_mempool_slab *slab = pool->slabs;
    while (slab && !slab->free_count) slab = slab->next;
    if (!slab) {
        slab = create_slab();
        if (!slab) return NULL;
        // 完整初始化成功后再头插，不让分配失败破坏现有池。
        slab->next = pool->slabs;
        pool->slabs = slab;
    }

    // 先读出块中保存的后继地址，再把该块交给调用方覆盖。
    void *block = slab->free_list;
    memcpy(&slab->free_list, block, sizeof(slab->free_list));
    size_t index = ((unsigned char *)block - slab->data) / KVS_MEMPOOL_BLOCK_SIZE;
    // index / 8 定位字节，index % 8 定位该字节中的 bit；置 1 表示已分配。
    slab->used[index / 8] |= (unsigned char)(1u << (index % 8));
    --slab->free_count;
    return block;
}

// 检查归属和状态后归还，错误返回 -1 并设置 EINVAL，检查失败不修改池。
// Bitmap 可检测仍处于空闲状态的重复释放，不能识别地址重用后留下的旧指针。
int kvs_mempool_free(kvs_mempool_t *pool, void *ptr) {
    if (!ptr) return 0;
    if (!pool) {
        errno = EINVAL;
        return -1;
    }

    // 不直接解引用传入地址，先遍历数据区确定它属于本池的哪个 Slab。
    uintptr_t address = (uintptr_t)ptr;
    struct kvs_mempool_slab *slab = pool->slabs;
    while (slab) {
        uintptr_t base = (uintptr_t)slab->data;
        // 用整数地址判断归属，不对不同 malloc 区域的指针做大小比较。
        if (address >= base && address - base < KVS_MEMPOOL_SLAB_SIZE) break;
        slab = slab->next;
    }
    if (!slab) {
        errno = EINVAL;
        return -1;
    }

    // 归属检查通过后，offset 一定落在数据区内，再计算块编号和 Bitmap 位置。
    size_t offset = address - (uintptr_t)slab->data;
    size_t index = offset / KVS_MEMPOOL_BLOCK_SIZE;
    unsigned char mask = (unsigned char)(1u << (index % 8));
    // 拒绝块中间的地址及未分配的块，避免把错误地址或重复节点插入空闲链表。
    if (offset % KVS_MEMPOOL_BLOCK_SIZE || !(slab->used[index / 8] & mask)) {
        errno = EINVAL;
        return -1;
    }

    // 头插归还：ptr -> 原链表头；此后调用方不能再读写 ptr 指向的块。
    memcpy(ptr, &slab->free_list, sizeof(slab->free_list));
    slab->free_list = ptr;
    // 清除分配标记并恢复空闲计数；这里不把内存归还系统。
    slab->used[index / 8] &= (unsigned char)~mask;
    ++slab->free_count;
    return 0;
}

// 按所有权释放数据区、Slab 控制结构和池；销毁前须停止使用全部池内对象。
void kvs_mempool_destroy(kvs_mempool_t *pool) {
    if (!pool) return;
    struct kvs_mempool_slab *slab = pool->slabs;
    while (slab) {
        // 释放当前节点前保存 next，避免释放后继续访问它。
        struct kvs_mempool_slab *next = slab->next;
        free(slab->data);
        free(slab);
        slab = next;
    }
    free(pool);
}
