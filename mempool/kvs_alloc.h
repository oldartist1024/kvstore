#pragma once

#include <stddef.h>

// 默认走系统分配器。开启单线程内存池后，大小为 0 的申请返回 NULL。
// 成功时内容未初始化，失败返回 NULL。
void *kvs_malloc(size_t size);
// 只传入 kvs_malloc 返回且尚未释放的原地址，或 NULL。
void kvs_free(void *ptr);
