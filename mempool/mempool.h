#ifndef MEMPOOL_H
#define MEMPOOL_H
// 变长内存池示例。小对象在块内移动游标分配，大对象单独申请并登记。
// 小对象随池重置或销毁，大对象可以提前通过 mp_free() 释放。



#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <fcntl.h>


//内存按32个字节对齐
#define MP_ALIGNMENT       		32
#define MP_PAGE_SIZE			4096
#define MP_MAX_ALLOC_FROM_POOL	(MP_PAGE_SIZE-1)

// 按 2 的幂向上对齐。mp_align 处理整数，mp_align_ptr 处理地址。
// 对齐可能跨过一些字节，判断剩余容量时应从对齐后的地址算起。
#define mp_align(n, alignment) (((n)+(alignment-1)) & ~(alignment-1))
#define mp_align_ptr(p, alignment) (void *)((((size_t)p)+(alignment-1)) & ~(alignment-1))


// 记录独立分配的大对象。alloc 为空时，该登记节点可以复用。
struct mp_large_s {
	struct mp_large_s *next;
	void *alloc;
};

// 记录一个小对象块。last 是分配游标，end 是块尾后一位。
// failed 用来累计扩容时跳过该块的次数，帮助调整搜索起点。
struct mp_node_s {

	unsigned char *last;
	unsigned char *end;
	
	struct mp_node_s *next;
	size_t failed;
};

// 保存整个池的状态。max 是小对象阈值，current 是寻找小块时的起点。
// large 指向大对象链表。head[0] 是 GNU C 扩展，首块头紧跟池结构。
struct mp_pool_s {

	size_t max;

	struct mp_node_s *current;
	struct mp_large_s *large;

	struct mp_node_s head[0];

};

// 创建首块数据容量为 size 的池。分配失败返回 NULL。
struct mp_pool_s *mp_create_pool(size_t size);
// 释放整个池。调用后池指针及此前取得的地址全部失效。
void mp_destory_pool(struct mp_pool_s *pool);
// 重置池以供下一批分配。释放大对象，保留小块，但所有旧分配指针都失效。
void mp_reset_pool(struct mp_pool_s *pool);


// 从已初始化的池中分配 size 字节。小对象路径使用默认对齐，失败返回 NULL。
void *mp_alloc(struct mp_pool_s *pool, size_t size);
// 优先从已有小块的游标直接分配，适合字节缓冲等无需默认对齐的用途。
// 扩容和大对象路径仍用各自的分配方式，失败返回 NULL。
void *mp_nalloc(struct mp_pool_s *pool, size_t size);
// 分配 size 字节并清零。失败返回 NULL。
void *mp_calloc(struct mp_pool_s *pool, size_t size);
void *mp_memalign(struct mp_pool_s *pool, size_t size, size_t alignment);

// 释放由 pool 登记的大对象。小对象只能在重置或销毁池时一起回收。
void mp_free(struct mp_pool_s *pool, void *p);


#endif