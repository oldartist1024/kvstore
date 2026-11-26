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

#include <stdio.h>
#include <stdlib.h>
#include <string.h>


#include "kvstore.h"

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


/* 普通二叉搜索树插入：按 key 比较找到叶子位置，再将新节点染红并调用修复函数。 */
void rbtree_insert(rbtree *T, rbtree_node *z) {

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

/*
 * z 有两个孩子时，选择中序后继 y 摘链。字符串模式下交换两者的键值指针，
 * 让仍在树中的 z 持有后继的键值，摘下的 y 持有被删除的键值。
 * 返回实际摘下的节点，由调用方回收。摘下黑色节点时需要恢复黑高。
 */
rbtree_node *rbtree_delete(rbtree *T, rbtree_node *z) {

	rbtree_node *y = T->nil;
	rbtree_node *x = T->nil;

	if ((z->left == T->nil) || (z->right == T->nil)) {
		y = z;
	} else {
		y = rbtree_successor(T, z);
	}

	if (y->left != T->nil) {
		x = y->left;
	} else if (y->right != T->nil) {
		x = y->right;
	}

	// x 可以是共享的 nil。修复过程仍需要通过其 parent 定位兄弟节点。
	x->parent = y->parent;
	if (y->parent == T->nil) {
		T->root = x;
	} else if (y == y->parent->left) {
		y->parent->left = x;
	} else {
		y->parent->right = x;
	}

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

	if (y->color == BLACK) {
		rbtree_delete_fixup(T, x);
	}

	return y;
}

/* 按二叉搜索树规则比较 key；未找到时返回 nil 哨兵，而不是 NULL。 */
rbtree_node *rbtree_search(rbtree *T, KEY_TYPE key) {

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

// 当前服务进程的红黑树实例，所有 R* 命令共享它。
kvs_rbtree_t global_rbtree;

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

/* KV 插入封装：只有确实插入新节点才返回 0，供在线追加和严格回放判断。 */
int kvs_rbtree_set(kvs_rbtree_t *inst, char *key, char *value) {
	if (!inst || !key || !value) return -1;
	if (rbtree_search(inst, key) != inst->nil) return 1;

	rbtree_node *node = kvs_malloc(sizeof(rbtree_node));
	if (!node) return -2;
	node->key = kvs_malloc(strlen(key) + 1);
	if (!node->key) {
		kvs_free(node);
		return -2;
	}
	node->value = kvs_malloc(strlen(value) + 1);
	if (!node->value) {
		kvs_free(node->key);
		kvs_free(node);
		return -2;
	}

	strcpy(node->key, key);
	strcpy(node->value, value);
	rbtree_insert(inst, node);
	return 0;
}

/* KV 查询封装：把 nil 哨兵转换为 NULL，命中时返回节点内部 value 指针。 */
char* kvs_rbtree_get(kvs_rbtree_t *inst, char *key)  {

	if (!inst || !key) return NULL;
	rbtree_node *node = rbtree_search(inst, key);
	if (!node) return NULL; // no exist
	if (node == inst->nil) return NULL;

	return node->value;
	
}

/* 搜索未命中返回 nil。哨兵是树的一部分，不能交给删除算法。 */
int kvs_rbtree_del(kvs_rbtree_t *inst, char *key) {
	if (!inst || !key) return -1;
	rbtree_node *node = rbtree_search(inst, key);
	if (node == inst->nil) return 1;

	free_kv_node(rbtree_delete(inst, node));
	return 0;
}

int kvs_rbtree_mod(kvs_rbtree_t *inst, char *key, char *value) {
	if (!inst || !key || !value) return -1;
	rbtree_node *node = rbtree_search(inst, key);
	if (node == inst->nil) return 1;

	char *kvalue = kvs_malloc(strlen(value) + 1);
	if (!kvalue) return -2;
	strcpy(kvalue, value);
	kvs_free(node->value);
	node->value = kvalue;
	return 0;
}

int kvs_rbtree_exist(kvs_rbtree_t *inst, char *key) {

	if (!inst || !key) return -1;

	rbtree_node *node = rbtree_search(inst, key);
	if (!node) return 1; // no exist
	if (node == inst->nil) return 1;

	return 0;
}

// 中序扫描子树并输出 RSET 记录。nil 是空子树，回调或字段校验失败时停止。
static int visit_subtree(const rbtree_node *node, const rbtree_node *nil,
                         int fd, kvs_snapshot_append_fn append) {
	if (node == nil) return 0;
	int result = visit_subtree(node->left, nil, fd, append);
	if (result != 0) return result;
	if (kvs_snapshot_validate_entry(node->key, node->value) < 0) return -1;
	result = append(fd, "RSET", node->key, node->value);
	if (result != 0) return result;
	return visit_subtree(node->right, nil, fd, append);
}

int kvs_rbtree_foreach(const kvs_rbtree_t *inst, int fd, kvs_snapshot_append_fn append) {
	return visit_subtree(inst->root, inst->nil, fd, append);
}
