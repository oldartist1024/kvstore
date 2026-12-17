// 独立小对象池：单线程使用，按请求大小选择类别，块内容不保证清零。
// 调用方不能把池内地址交给 libc free/realloc。
// Pool 按大小类别分别持有 Slab 链表；各 Slab 数据区均为 64KiB，同一 Slab 只管理一种大小的块。
// 单块归还后留在池内复用，全部 Slab 在 destroy 时统一释放。
#include <errno.h>
#include "kvs_mempool.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// 大小的单位均为字节；最小类别决定 Bitmap 需要覆盖的最大块数。
#define KVS_MEMPOOL_MIN_BLOCK_SIZE 16
#define KVS_MEMPOOL_SLAB_SIZE (64 * 1024)
#define KVS_MEMPOOL_MAX_BLOCK_COUNT (KVS_MEMPOOL_SLAB_SIZE / KVS_MEMPOOL_MIN_BLOCK_SIZE)

// 按升序选择能容纳请求的最小类别，各类别均为最小块大小的整数倍。
static const size_t block_sizes[] = {16, 32, 48, 64, 128, 256, 512, 1024, KVS_MEMPOOL_MAX_SIZE};
#define KVS_MEMPOOL_CLASS_COUNT (sizeof(block_sizes) / sizeof(block_sizes[0]))

// 空闲块要放得下指针；块的步长还要保持 malloc 提供的普通对象对齐。
_Static_assert(KVS_MEMPOOL_MIN_BLOCK_SIZE >= sizeof(void *), "block must hold a free-list pointer");
_Static_assert(KVS_MEMPOOL_MIN_BLOCK_SIZE % _Alignof(max_align_t) == 0,
               "block must preserve malloc alignment");

// 数据区单独 malloc，保证对齐，也让调用方能在块内存放不同类型的对象。
// used 的一个 bit 对应一个块；只有空闲块的开头保存下一个空闲块的地址。
struct kvs_mempool_slab {
    unsigned char *data;  // 64KiB 数据区起点，不保证按 64KiB 对齐。
    void *free_list;      // 本 Slab 的空闲块链表头；满时为 NULL。
    size_t block_size;    // 本 Slab 的块大小，用于归还时定位块起点。
    size_t block_count;   // 只计算完整块，数据区尾部不足一个块的空间不用。
    size_t free_count;   // 与空闲链表中的块数保持一致。
    unsigned char used[(KVS_MEMPOOL_MAX_BLOCK_COUNT + 7) / 8];  // 1 为已分配，0 为空闲。
    struct kvs_mempool_slab *next;
};

// slabs[i] 只链接块大小为 block_sizes[i] 的 Slab。空链表示该类别尚未分配数据区。
struct kvs_mempool_s {
    struct kvs_mempool_slab *slabs[KVS_MEMPOOL_CLASS_COUNT];
};

// 按已选类别切分 Slab；先备齐资源再挂链，失败不改变原池。
static struct kvs_mempool_slab *create_slab(size_t block_size) {
    // 清零管理结构，使所有 Bitmap 位初始为 0，next 初始为 NULL。
    struct kvs_mempool_slab *slab = calloc(1, sizeof(*slab));
    if (!slab) return NULL;
    slab->data = malloc(KVS_MEMPOOL_SLAB_SIZE);
    if (!slab->data) {
        free(slab);
        return NULL;
    }

    slab->block_size = block_size;
    slab->block_count = KVS_MEMPOOL_SLAB_SIZE / block_size;

    // 借用空闲块的开头串起链表，不额外分配链表节点。
    // 最后一个有效块内写入 NULL，不能在循环结束后的数据区尾部写指针。
    for (size_t i = 0; i < slab->block_count; ++i) {
        unsigned char *block = slab->data + i * block_size;
        void *next = i + 1 < slab->block_count ? block + block_size : NULL;
        // memcpy 存储指针值，避免用强制转换后的指针类型访问块内容。
        memcpy(block, &next, sizeof(next));
    }
    slab->free_list = slab->data;
    slab->free_count = slab->block_count;
    return slab;
}

// 只创建池控制结构，避免空池提前占用一整块 Slab。
kvs_mempool_t *kvs_mempool_create(void) {
    return calloc(1, sizeof(kvs_mempool_t));
}

// 从对应类别的可用 Slab 取块，调用方必须自行初始化。
void *kvs_mempool_alloc(kvs_mempool_t *pool, size_t size) {
    if (!pool || !size) {
        errno = EINVAL;
        return NULL;
    }

    // 类别下标同时用于查块大小和链表头。例如 40B 和 45B 都进入 48B 的链表。
    size_t class_id = 0;
    while (class_id < KVS_MEMPOOL_CLASS_COUNT && block_sizes[class_id] < size) ++class_id;
    if (class_id == KVS_MEMPOOL_CLASS_COUNT) {
        errno = EINVAL;
        return NULL;
    }

    // 同一条链上的块规格相同，只需跳过已满的 Slab。
    struct kvs_mempool_slab *slab = pool->slabs[class_id];
    while (slab && !slab->free_count) slab = slab->next;
    if (!slab) {
        slab = create_slab(block_sizes[class_id]);
        if (!slab) return NULL;
        // 先完成初始化再挂到本类别的链头，扩容失败时原链表保持有效。
        slab->next = pool->slabs[class_id];
        pool->slabs[class_id] = slab;
    }

    // 先读出块中保存的后继地址，再把该块交给调用方覆盖。
    void *block = slab->free_list;
    memcpy(&slab->free_list, block, sizeof(slab->free_list));
    size_t index = ((unsigned char *)block - slab->data) / slab->block_size;
    // index / 8 定位字节，index % 8 定位该字节中的 bit；置 1 表示已分配。
    slab->used[index / 8] |= (unsigned char)(1u << (index % 8));
    --slab->free_count;
    return block;
}

// 归还时只有地址，没有类别。逐类查找所属 Slab，确认归属前不解引用 ptr。
static struct kvs_mempool_slab *find_slab(kvs_mempool_t *pool, void *ptr) {
    uintptr_t address = (uintptr_t)ptr;
    for (size_t i = 0; i < KVS_MEMPOOL_CLASS_COUNT; ++i) {
        for (struct kvs_mempool_slab *slab = pool->slabs[i]; slab; slab = slab->next) {
            // 用整数地址判断归属，不对不同 malloc 区域的指针做大小比较。
            uintptr_t base = (uintptr_t)slab->data;
            // 覆盖整个数据区，48B 类别末尾的 16B 也属于池，不能交给系统 free。
            if (address >= base && address - base < KVS_MEMPOOL_SLAB_SIZE)
                return slab;
        }
    }
    return NULL;
}

// 池外地址留给调用方处理。池内非法地址设置 EINVAL，不改变空闲链表。
// Bitmap 可检测仍处于空闲状态的重复释放，不能识别地址重用后留下的旧指针。
kvs_mempool_result_t kvs_mempool_free(kvs_mempool_t *pool, void *ptr) {
    if (!ptr) return KVS_MEMPOOL_OK;
    if (!pool) {
        errno = EINVAL;
        return KVS_MEMPOOL_INVALID;
    }

    struct kvs_mempool_slab *slab = find_slab(pool, ptr);
    if (!slab) return KVS_MEMPOOL_NOT_OWNED;

    // 归属检查通过后，offset 一定落在数据区内，再计算块编号和 Bitmap 位置。
    size_t offset = (uintptr_t)ptr - (uintptr_t)slab->data;
    size_t index = offset / slab->block_size;
    unsigned char mask = (unsigned char)(1u << (index % 8));
    // 拒绝块中间的地址及未分配的块，避免把错误地址或重复节点插入空闲链表。
    if (index >= slab->block_count || offset % slab->block_size ||
         !(slab->used[index / 8] & mask)) {
        errno = EINVAL;
        return KVS_MEMPOOL_INVALID;
    }

    // 头插归还：ptr -> 原链表头；此后调用方不能再读写 ptr 指向的块。
    memcpy(ptr, &slab->free_list, sizeof(slab->free_list));
    slab->free_list = ptr;
    // 清除分配标记并恢复空闲计数；这里不把内存归还系统。
    slab->used[index / 8] &= (unsigned char)~mask;
    ++slab->free_count;
    return KVS_MEMPOOL_OK;
}

// 按所有权释放数据区、Slab 控制结构和池；销毁前须停止使用全部池内对象。
void kvs_mempool_destroy(kvs_mempool_t *pool) {
    if (!pool) return;
    // next 只连接同一类别的 Slab，销毁时需要从每个类别的链头分别遍历。
    for (size_t i = 0; i < KVS_MEMPOOL_CLASS_COUNT; ++i) {
        struct kvs_mempool_slab *slab = pool->slabs[i];
        while (slab) {
            // 释放当前节点前保存 next，避免释放后继续访问它。
            struct kvs_mempool_slab *next = slab->next;
            free(slab->data);
            free(slab);
            slab = next;
        }
    }
    free(pool);
}
