/*
 * 文件职责：红黑树 KV 引擎。
 *
 * 红黑树是一棵带颜色约束的二叉搜索树：通过插入/删除后的旋转和重新着色，
 * 将树高维持在 O(log n) 量级，因此查找、插入和删除都可以在 O(log n) 时间完成。
 * 本实现用一个共享的黑色 nil 哨兵节点表示所有空孩子，避免大量 NULL 判断。
 *
 * 文件前半部分实现通用红黑树算法，后半部分 kvs_rbtree_* 函数把 char* key/value
 * 封装成项目统一的 KV 引擎接口。当前代码存在若干资源释放和边界问题，注释中会标明。
 */

#include "rbtree.h"
#include "mempool/kvs_alloc.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#define RED				1
#define BLACK 			2

#define ENABLE_KEY_CHAR		1

#if ENABLE_KEY_CHAR
typedef char* KEY_TYPE;
#else
typedef int KEY_TYPE; // key
#endif

typedef struct _rbtree_node {
	unsigned char color;          // 节点颜色：RED 或 BLACK
	struct _rbtree_node *right;   // 右子节点（无子节点时指向树的 nil 哨兵）
	struct _rbtree_node *left;    // 左子节点（无子节点时指向树的 nil 哨兵）
	struct _rbtree_node *parent;  // 父节点（根节点的 parent 指向 nil 哨兵）
	KEY_TYPE key;                 // 键字符串（引擎堆分配持有）
	void *value;                  // 值字符串（引擎堆分配持有）
} rbtree_node;


/* 沿左孩子一路向下，得到以 x 为根的子树中的最小节点。 */
rbtree_node *rbtree_mini(rbtree *T, rbtree_node *x) {
	while (x->left != T->nil) {
		x = x->left;
	}
	return x;
}

/* 沿右孩子一路向下，得到以 x 为根的子树中的最大节点。 */
rbtree_node *rbtree_maxi(rbtree *T, rbtree_node *x) {
	while (x->right != T->nil) {
		x = x->right;
	}
	return x;
}

/* 求中序遍历中 x 的后继：优先取右子树最小节点，否则向父节点回溯。 */
rbtree_node *rbtree_successor(rbtree *T, rbtree_node *x) {
	rbtree_node *y = x->parent;

	if (x->right != T->nil) {
		return rbtree_mini(T, x->right);
	}

	while ((y != T->nil) && (x == y->right)) {
		x = y;
		y = y->parent;
	}
	return y;
}


/* 左旋：把 x 的右孩子 y 提升为该子树根，x 变成 y 的左孩子，保持中序顺序不变。 */
void rbtree_left_rotate(rbtree *T, rbtree_node *x) {

	rbtree_node *y = x->right;  // x  --> y  ,  y --> x,   right --> left,  left --> right

	x->right = y->left; //1 1
	if (y->left != T->nil) { //1 2
		y->left->parent = x;
	}

	y->parent = x->parent; //1 3
	if (x->parent == T->nil) { //1 4
		T->root = y;
	} else if (x == x->parent->left) {
		x->parent->left = y;
	} else {
		x->parent->right = y;
	}

	y->left = x; //1 5
	x->parent = y; //1 6
}


/* 右旋是左旋的镜像操作：把 y 的左孩子提升，y 下沉为右孩子。 */
void rbtree_right_rotate(rbtree *T, rbtree_node *y) {

	rbtree_node *x = y->left;

	y->left = x->right;
	if (x->right != T->nil) {
		x->right->parent = y;
	}

	x->parent = y->parent;
	if (y->parent == T->nil) {
		T->root = x;
	} else if (y == y->parent->right) {
		y->parent->right = x;
	} else {
		y->parent->left = x;
	}

	x->right = y;
	y->parent = x;
}

/*
 * 插入修复：新节点先按 BST 规则插入并染红；若父节点也是红色，就根据叔叔节点颜色
 * 选择重新着色或旋转，最终恢复“根黑、红节点不能相邻、各路径黑高一致”等红黑树约束。
 */
void rbtree_insert_fixup(rbtree *T, rbtree_node *z) {

	while (z->parent->color == RED) { //z ---> RED
		if (z->parent == z->parent->parent->left) {
			rbtree_node *y = z->parent->parent->right;
			if (y->color == RED) {
				z->parent->color = BLACK;
				y->color = BLACK;
				z->parent->parent->color = RED;

				z = z->parent->parent; //z --> RED
			} else {

				if (z == z->parent->right) {
					z = z->parent;
					rbtree_left_rotate(T, z);
				}

				z->parent->color = BLACK;
				z->parent->parent->color = RED;
				rbtree_right_rotate(T, z->parent->parent);
			}
		}else {
			rbtree_node *y = z->parent->parent->left;
			if (y->color == RED) {
				z->parent->color = BLACK;
				y->color = BLACK;
				z->parent->parent->color = RED;

				z = z->parent->parent; //z --> RED
			} else {
				if (z == z->parent->left) {
					z = z->parent;
					rbtree_right_rotate(T, z);
				}

				z->parent->color = BLACK;
				z->parent->parent->color = RED;
				rbtree_left_rotate(T, z->parent->parent);
			}
		}
		
	}

	T->root->color = BLACK;
}


// 普通二叉搜索树插入：按 key 找到挂载位置，染红后调用 rbtree_insert_fixup 恢复红黑性质。
void rbtree_insert(rbtree *T, rbtree_node *z) {

	// 1. 从根向下查找插入父节点 y；若 key 已存在则直接返回。
	rbtree_node *y = T->nil;
	rbtree_node *x = T->root;

	while (x != T->nil) {
		y = x;
#if ENABLE_KEY_CHAR

		if (strcmp(z->key, x->key) < 0) {
			x = x->left;
		} else if (strcmp(z->key, x->key) > 0) {
			x = x->right;
		} else {
			return ;
		}

#else
		if (z->key < x->key) {
			x = x->left;
		} else if (z->key > x->key) {
			x = x->right;
		} else { //Exist
			return ;
		}
#endif
	}

	// 2. 将新节点 z 挂到父节点 y 的对应分支（空树则成为新根）。
	z->parent = y;
	if (y == T->nil) {
		T->root = z;
#if ENABLE_KEY_CHAR
	} else if (strcmp(z->key, y->key) < 0) {
#else
	} else if (z->key < y->key) {
#endif
		y->left = z;
	} else {
		y->right = z;
	}

	// 3. 初始化哨兵子节点并染红，再执行旋转/变色修复。
	z->left = T->nil;
	z->right = T->nil;
	z->color = RED;

	rbtree_insert_fixup(T, z);
}

/* 删除修复：删除黑色节点可能破坏黑高，围绕兄弟节点执行重新着色和旋转恢复性质。 */
void rbtree_delete_fixup(rbtree *T, rbtree_node *x) {

	while ((x != T->root) && (x->color == BLACK)) {
		if (x == x->parent->left) {

			rbtree_node *w= x->parent->right;
			if (w->color == RED) {
				w->color = BLACK;
				x->parent->color = RED;

				rbtree_left_rotate(T, x->parent);
				w = x->parent->right;
			}

			if ((w->left->color == BLACK) && (w->right->color == BLACK)) {
				w->color = RED;
				x = x->parent;
			} else {

				if (w->right->color == BLACK) {
					w->left->color = BLACK;
					w->color = RED;
					rbtree_right_rotate(T, w);
					w = x->parent->right;
				}

				w->color = x->parent->color;
				x->parent->color = BLACK;
				w->right->color = BLACK;
				rbtree_left_rotate(T, x->parent);

				x = T->root;
			}

		} else {

			rbtree_node *w = x->parent->left;
			if (w->color == RED) {
				w->color = BLACK;
				x->parent->color = RED;
				rbtree_right_rotate(T, x->parent);
				w = x->parent->left;
			}

			if ((w->left->color == BLACK) && (w->right->color == BLACK)) {
				w->color = RED;
				x = x->parent;
			} else {

				if (w->left->color == BLACK) {
					w->right->color = BLACK;
					w->color = RED;
					rbtree_left_rotate(T, w);
					w = x->parent->left;
				}

				w->color = x->parent->color;
				x->parent->color = BLACK;
				w->left->color = BLACK;
				rbtree_right_rotate(T, x->parent);

				x = T->root;
			}

		}
	}

	x->color = BLACK;
}

// 摘除目标节点 z 并返回实际从树中剥离的节点 y（由调用方释放）；若摘除黑节点则执行平衡修复。
rbtree_node *rbtree_delete(rbtree *T, rbtree_node *z) {

	rbtree_node *y = T->nil;
	rbtree_node *x = T->nil;

	// 1. 确定实际摘链节点 y：z 最多只有一个非空孩子时直接摘 z，否则改摘 z 的中序后继。
	if ((z->left == T->nil) || (z->right == T->nil)) {
		y = z;
	} else {
		y = rbtree_successor(T, z);
	}

	// 2. 取出 y 唯一可能的非空孩子 x（无孩子时为共享 nil 哨兵），并将 x 顶替到 y 的位置。
	if (y->left != T->nil) {
		x = y->left;
	} else if (y->right != T->nil) {
		x = y->right;
	}

	// x 可以是共享的 nil；rbtree_delete_fixup 依赖 x->parent 定位兄弟节点。
	x->parent = y->parent;
	if (y->parent == T->nil) {
		T->root = x;
	} else if (y == y->parent->left) {
		y->parent->left = x;
	} else {
		y->parent->right = x;
	}

	// 3. 若实际摘下的是后继 y，交换 z/y 键值指针：留在树中的 z 持有后继数据，摘下的 y 携带待释放的旧数据。
	if (y != z) {
#if ENABLE_KEY_CHAR

		void *tmp = z->key;
		z->key = y->key;
		y->key = tmp;

		tmp = z->value;
		z->value= y->value;
		y->value = tmp;

#else
		z->key = y->key;
		z->value = y->value;
#endif
	}

	// 4. 摘除黑色节点会减少路径黑高，需要以顶替节点 x 为起点修复平衡。
	if (y->color == BLACK) {
		rbtree_delete_fixup(T, x);
	}

	return y;
}

/* 按二叉搜索树规则比较 key；未找到时返回 nil 哨兵，而不是 NULL。 */
rbtree_node *rbtree_search(rbtree *T, const char *key) {

	rbtree_node *node = T->root;
	while (node != T->nil) {
#if ENABLE_KEY_CHAR

		if (strcmp(key, node->key) < 0) {
			node = node->left;
		} else if (strcmp(key, node->key) > 0) {
			node = node->right;
		} else {
			return node;
		}

#else
		if (key < node->key) {
			node = node->left;
		} else if (key > node->key) {
			node = node->right;
		} else {
			return node;
		}	
#endif
	}
	return T->nil;
}


/* 中序遍历：按 key 从小到大输出节点，用于算法调试。 */
void rbtree_traversal(rbtree *T, rbtree_node *node) {
	if (node != T->nil) {
		rbtree_traversal(T, node->left);
#if ENABLE_KEY_CHAR
		printf("key:%s, value:%s\n", node->key, (char *)node->value);
#else
		printf("key:%d, color:%d\n", node->key, node->color);
#endif
		rbtree_traversal(T, node->right);
	}
}


#if 0

int main() {

#if ENABLE_KEY_CHAR

	char* keyArray[10] = {"King", "Darren", "Mark", "Vico", "Nick", "qiuxiang", "youzi", "taozi", "123", "234"};
	char* valueArray[10] = {"1King", "2Darren", "3Mark", "4Vico", "5Nick", "6qiuxiang", "7youzi", "8taozi", "9123", "10234"};

	rbtree *T = (rbtree *)malloc(sizeof(rbtree));
	if (T == NULL) {
		printf("malloc failed\n");
		return -1;
	}
	
	T->nil = (rbtree_node*)malloc(sizeof(rbtree_node));
	T->nil->color = BLACK;
	T->root = T->nil;

	rbtree_node *node = T->nil;
	int i = 0;
	for (i = 0;i < 10;i ++) {
		node = (rbtree_node*)malloc(sizeof(rbtree_node));
		
		node->key = malloc(strlen(keyArray[i]) + 1);
		memset(node->key, 0, strlen(keyArray[i]) + 1);
		strcpy(node->key, keyArray[i]);
		
		node->value = malloc(strlen(valueArray[i]) + 1);
		memset(node->value, 0, strlen(valueArray[i]) + 1);
		strcpy(node->value, valueArray[i]);

		rbtree_insert(T, node);
		
	}

	rbtree_traversal(T, T->root);
	printf("----------------------------------------\n");

	for (i = 0;i < 10;i ++) {

		rbtree_node *node = rbtree_search(T, keyArray[i]);
		rbtree_node *cur = rbtree_delete(T, node);
		free(cur);

		rbtree_traversal(T, T->root);
		printf("----------------------------------------\n");
	}

#else


	int keyArray[20] = {24,25,13,35,23, 26,67,47,38,98, 20,19,17,49,12, 21,9,18,14,15};

	rbtree *T = (rbtree *)malloc(sizeof(rbtree));
	if (T == NULL) {
		printf("malloc failed\n");
		return -1;
	}
	
	T->nil = (rbtree_node*)malloc(sizeof(rbtree_node));
	T->nil->color = BLACK;
	T->root = T->nil;

	rbtree_node *node = T->nil;
	int i = 0;
	for (i = 0;i < 20;i ++) {
		node = (rbtree_node*)malloc(sizeof(rbtree_node));
		node->key = keyArray[i];
		node->value = NULL;

		rbtree_insert(T, node);
		
	}

	rbtree_traversal(T, T->root);
	printf("----------------------------------------\n");

	for (i = 0;i < 20;i ++) {

		rbtree_node *node = rbtree_search(T, keyArray[i]);
		rbtree_node *cur = rbtree_delete(T, node);
		free(cur);

		rbtree_traversal(T, T->root);
		printf("----------------------------------------\n");
	}
#endif

	
}

#endif


typedef struct _rbtree kvs_rbtree_t; 

// 5 + 2
/* 创建红黑树实例：分配黑色 nil 哨兵，并让初始 root 指向 nil。 */
int kvs_rbtree_create(kvs_rbtree_t *inst) {

	if (inst == NULL) return 1;

	inst->nil = (rbtree_node*)kvs_malloc(sizeof(rbtree_node));
	if (!inst->nil) return -1;
	inst->nil->color = BLACK;
	// 删除修复会读取哨兵的子节点颜色，把哨兵的链接初始化为自身。
	inst->nil->left = inst->nil;
	inst->nil->right = inst->nil;
	inst->nil->parent = inst->nil;
	inst->root = inst->nil;

	return 0;

}

// 释放 rbtree_delete() 返回的已摘链节点及其持有的键值。
static void free_kv_node(rbtree_node *node) {
	kvs_free(node->key);
	kvs_free(node->value);
	kvs_free(node);
}

// 每轮摘下当前最小节点再释放，等整棵树为空后才能释放删除算法依赖的 nil。
void kvs_rbtree_destory(kvs_rbtree_t *inst) {
	if (!inst || !inst->nil) return;
	while (inst->root != inst->nil) {
		rbtree_node *node = rbtree_mini(inst, inst->root);
		free_kv_node(rbtree_delete(inst, node));
	}
	kvs_free(inst->nil);
	inst->nil = NULL;
	inst->root = NULL;
}

/* KV 插入封装：只有确实插入新节点才返回 KVS_OK，供在线追加和严格回放判断。 */
enum kvs_status kvs_rbtree_set(kvs_rbtree_t *inst, const char *key, const char *value) {
	if (!inst || !inst->nil || !key || !value) return KVS_INVALID_ARGUMENT;
	if (rbtree_search(inst, key) != inst->nil) return KVS_ALREADY_EXISTS;

	// 节点接入树前独立完成所有分配，任一步失败都只需释放尚未接入的对象。
	rbtree_node *node = kvs_malloc(sizeof(rbtree_node));
	if (!node) return KVS_NOMEM;
	node->key = kvs_malloc(strlen(key) + 1);
	if (!node->key) {
		kvs_free(node);
		return KVS_NOMEM;
	}
	node->value = kvs_malloc(strlen(value) + 1);
	if (!node->value) {
		kvs_free(node->key);
		kvs_free(node);
		return KVS_NOMEM;
	}

	strcpy(node->key, key);
	strcpy(node->value, value);
	rbtree_insert(inst, node);
	return KVS_OK;
}

/* nil 是树的哨兵，不能作为查询结果返回。 */
enum kvs_status kvs_rbtree_get(kvs_rbtree_t *inst, const char *key, const char **out) {
	if (!out) return KVS_INVALID_ARGUMENT;
	*out = NULL;
	if (!inst || !inst->nil || !key) return KVS_INVALID_ARGUMENT;

	rbtree_node *node = rbtree_search(inst, key);
	if (!node || node == inst->nil) return KVS_NOT_FOUND;
	*out = node->value;
	return KVS_OK;
}

/* 搜索未命中返回 nil。哨兵是树的一部分，不能交给删除算法。 */
enum kvs_status kvs_rbtree_del(kvs_rbtree_t *inst, const char *key) {
	if (!inst || !inst->nil || !key) return KVS_INVALID_ARGUMENT;
	rbtree_node *node = rbtree_search(inst, key);
	if (node == inst->nil) return KVS_NOT_FOUND;

	// 释放删除算法实际摘下的节点，它可能与搜索命中的节点不同。
	free_kv_node(rbtree_delete(inst, node));
	return KVS_OK;
}

// 仅替换已有节点的值。键和树形不变，分配新值失败时原值仍有效。
enum kvs_status kvs_rbtree_mod(kvs_rbtree_t *inst, const char *key, const char *value) {
	if (!inst || !inst->nil || !key || !value) return KVS_INVALID_ARGUMENT;
	rbtree_node *node = rbtree_search(inst, key);
	if (node == inst->nil) return KVS_NOT_FOUND;

	char *kvalue = kvs_malloc(strlen(value) + 1);
	if (!kvalue) return KVS_NOMEM;
	strcpy(kvalue, value);
	kvs_free(node->value);
	node->value = kvalue;
	return KVS_OK;
}

// 通过查询判断键是否存在，避免在引擎外处理 nil 哨兵。
enum kvs_status kvs_rbtree_exist(kvs_rbtree_t *inst, const char *key) {
	const char *value;
	return kvs_rbtree_get(inst, key, &value);
}

// 中序遍历子树。nil 是空子树，回调失败时停止。
static int visit_subtree(const rbtree_node *node, const rbtree_node *nil,
                         kvs_visit_fn visit, void *context) {
	if (node == nil) return 0;
	int result = visit_subtree(node->left, nil, visit, context);
	if (result != 0) return result;
	result = visit(node->key, node->value, context);
	if (result != 0) return result;
	return visit_subtree(node->right, nil, visit, context);
}

// 从根节点按键序访问每个键值对。回调失败时沿递归栈原样返回错误。
int kvs_rbtree_foreach(const kvs_rbtree_t *inst, kvs_visit_fn visit, void *context) {
	return visit_subtree(inst->root, inst->nil, visit, context);
}
