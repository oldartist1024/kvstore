#pragma once

#include <stddef.h>

#define KVS_MEMPOOL_MAX_SIZE 2048

// 单线程使用。Slab、空闲链表和位图由实现文件管理。
typedef struct kvs_mempool_s kvs_mempool_t;

typedef enum {
    KVS_MEMPOOL_INVALID = -1,  // 池参数无效、池内地址非法或块已归还
    KVS_MEMPOOL_OK = 0,        // 归还成功或 ptr 为 NULL
    KVS_MEMPOOL_NOT_OWNED = 1  // 地址落在本池所有 Slab 数据区之外
} kvs_mempool_result_t;

// 创建空池，首次申请时才分配 Slab。失败返回 NULL。
kvs_mempool_t *kvs_mempool_create(void);
// 申请 1 到 KVS_MEMPOOL_MAX_SIZE 字节，内容未初始化，失败返回 NULL。
void *kvs_mempool_alloc(kvs_mempool_t *pool, size_t size);
// 只归还本池分配的块。NOT_OWNED 本身不能证明地址可交给系统 free。
kvs_mempool_result_t kvs_mempool_free(kvs_mempool_t *pool, void *ptr);
// 销毁后全部池内地址失效。允许传入 NULL。
void kvs_mempool_destroy(kvs_mempool_t *pool);
