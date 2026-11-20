/*
 * 文件职责：独立的跳表（Skip List）演示程序，不属于当前 KV Server 的主构建目标。
 *
 * 每个节点除了第 0 层 next 指针外，还可能拥有更高层的 forward 指针；
 * 高层链表跨越更多节点，用于加速查找。随机层高使平均查找/插入复杂度接近 O(log n)。
 * 本文件只演示 int key/value 的插入、查找和打印，没有删除、持久化或并发控制。
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>

#define MAX_LEVEL 6

typedef struct Node {
    int key;
    int value;
    struct Node** forward;
} Node;

typedef struct SkipList {
    int level;
    Node* header;
} SkipList;

/* 创建拥有 level + 1 层 forward 指针的节点；第 0 层是基础有序链表。 */
Node* createNode(int level, int key, int value) {
    Node* newNode = (Node*)malloc(sizeof(Node));
    newNode->key = key;
    newNode->value = value;
    newNode->forward = (Node**)malloc((level + 1) * sizeof(Node*));
    
    return newNode;
}

SkipList* createSkipList() {
    SkipList* skipList = (SkipList*)malloc(sizeof(SkipList));
    skipList->level = 0;
    
    skipList->header = createNode(MAX_LEVEL, -1, -1);
    
    for (int i = 0; i <= MAX_LEVEL; ++i) {
        skipList->header->forward[i] = NULL;
    }
    
   return skipList; 
}

/* 以约 1/2 的概率逐层提升节点高度，最高不超过 MAX_LEVEL。 */
int randomLevel() {
   int level = 0;
   while (rand() < RAND_MAX / 2 && level < MAX_LEVEL)
      level++;
   return level;
}

/* 插入前从最高层向下查找每一层的前驱节点，再一次性调整新节点的各层指针。 */
bool insert(SkipList* skipList, int key, int value) {
   Node* update[MAX_LEVEL + 1];
   Node* current = skipList->header;

   for (int i = skipList->level; i >= 0; --i) {
      while (current->forward[i] != NULL && current->forward[i]->key < key)
         current = current->forward[i];
      update[i] = current;
   }

   current = current->forward[0];

   if (current == NULL || current->key != key) {
      int level = randomLevel();

      if (level > skipList->level) {
         for (int i = skipList->level + 1; i <= level; ++i)
            update[i] = skipList->header;
         skipList->level = level;
      }

      Node* newNode = createNode(level, key, value);

      for (int i = 0; i <= level; ++i) {
         newNode->forward[i] = update[i]->forward[i];
         update[i]->forward[i] = newNode;
      }
      
      printf("Inserted key %d\n", key);
      
      return true;
   } else {
       printf("Key %d already exists\n", key);
       return false;
   }
}

void display(SkipList* skipList) {
    printf("Skip List:\n");
    
    for (int i = 0; i <= skipList->level; ++i) {
        Node* node = skipList->header->forward[i];
        printf("Level %d: ", i);
        
        while (node != NULL) {
            printf("%d ", node->key);
            node = node->forward[i];
        }
        
        printf("\n");
    }
}

/* 从最高层开始向右跳过小于目标 key 的节点，逐层下降，最后在第 0 层确认。 */
bool search(SkipList* skipList, int key) {
    Node* current = skipList->header;

    for (int i = skipList->level; i >= 0; --i) {
        while (current->forward[i] != NULL && current->forward[i]->key < key)
            current = current->forward[i];
    }

    current = current -> forward[0];

    if(current && current -> key == key){
        printf("Key %d found with value %d\n", key, current->value);
        return true;
    }else{
        printf("Key %d not found\n", key);
        return false;
    }
}

int main() {
    SkipList* skipList = createSkipList();
    
    insert(skipList, 3, 30);
    insert(skipList, 6, 60);
    insert(skipList, 2, 20);
    insert(skipList, 4, 40);

    display(skipList);

    search(skipList, 3);
    search(skipList, 7);

   return 0;
}




