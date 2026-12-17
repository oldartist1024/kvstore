#include "kvs_alloc.h"
#include <stdlib.h>

// 0 使用系统分配器，1 启用小对象内存池。修改后重新编译即可。
#define ENABLE_MEMPOOL 0

#if ENABLE_MEMPOOL == 1
#include "kvs_mempool.h"

static kvs_mempool_t *g_mempool;

static void destroy_mempool(void) {
    kvs_mempool_destroy(g_mempool);
    g_mempool = NULL;
}
#endif

void *kvs_malloc(size_t size) {
#if ENABLE_MEMPOOL == 1
    if (size <= KVS_MEMPOOL_MAX_SIZE) {
        // 单线程下首次小对象申请时建池，整个进程共用，正常退出时统一销毁。
        if (!g_mempool) {
            g_mempool = kvs_mempool_create();
            if (!g_mempool) return NULL;
            if (atexit(destroy_mempool) != 0) {
                destroy_mempool();
                return NULL;
            }
        }
        return kvs_mempool_alloc(g_mempool, size);
    }
#endif
    return malloc(size);
}

void kvs_free(void *ptr) {
    if (!ptr) return;
#if ENABLE_MEMPOOL == 1
    // 首次建池之前也可能申请和释放大对象。
    if (g_mempool) {
        kvs_mempool_result_t ret = kvs_mempool_free(g_mempool, ptr);
        if (ret == KVS_MEMPOOL_INVALID) abort();
        if (ret != KVS_MEMPOOL_NOT_OWNED) return;
    }
#endif
    free(ptr);
}
