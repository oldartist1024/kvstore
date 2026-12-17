#pragma once
#include "kvs_replication.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "kvs_resp.h"

// 启动时只把快照导出能力交给主节点。会话、历史和复制进度各自由所属文件管理。
typedef int (*repl_export_fn)(char **data, size_t *length);
void repl_master_init(repl_export_fn export_snapshot);
// 停止广播并释放所有下游会话和历史记录。
void repl_master_clear(void);

#ifndef KVS_REPL_MAX_BACKLOG_BYTES
#define KVS_REPL_MAX_BACKLOG_BYTES (64UL * 1024 * 1024)
#endif

// 每条记录独占一条内层 RESP 命令，供实时发送和断线补发共同使用。
struct repl_entry {
    uint64_t seq;             // 全局单调递增复制序号（从 1 开始）
    char *data;               // 内层写命令 RESP2 字节流（由积压队列接管并释放）
    size_t length;            // data 字节长度
    struct repl_entry *next;  // 指向下一条更新的积压节点
};

// 主节点增量积压队列：按 FIFO 保留近期写命令以支持从节点断线续传。
struct repl_backlog {
    struct repl_entry *head;  // 最旧记录（淘汰/确认清理从这里弹出）
    struct repl_entry *tail;  // 最新记录（新写命令 O(1) 尾插）
    size_t bytes;             // 仅统计命令正文，不计节点及各连接的发送缓冲
    uint64_t latest;          // 即使历史已清空，也保留当前进程的最新序号
};

// 始终接管 data。成功返回借用的最新节点，淘汰或清空后失效。
const struct repl_entry *repl_backlog_append(struct repl_backlog *log, char *data,
                                             size_t length, bool has_peers);
// 按既有规则检查续传起点。last 为零时请求全量快照。
bool repl_backlog_can_resume(const struct repl_backlog *log, uint64_t last);
// 释放序号严格小于 next 的记录。clear 用于退出，同时重置序号。
void repl_backlog_trim(struct repl_backlog *log, uint64_t next);
void repl_backlog_clear(struct repl_backlog *log);

// SYNC 和 REPLACK 只有序号。FULLSYNC 和 REPL 的第三个字段分别是快照和内层命令。
enum repl_kind { REPL_SYNC, REPL_ACK, REPL_SNAPSHOT, REPL_WRITE };
struct repl_frame {
    enum repl_kind kind;
    uint64_t seq;
    kvs_resp_arg_t payload;
};

// 解析定长十进制序号，非法字符和溢出返回 -1。成功时写入 seq。
int repl_parse_sequence(const char *data, size_t length, uint64_t *seq);
// 同步编码并入队，成功返回 0。长度为零的快照仍占一个字段。
int repl_send_frame(struct kvs_repl_output out, enum repl_kind kind, uint64_t seq,
                    const char *payload, size_t length);
// 首次 SYNC 校验失败时返回普通 RESP 错误，入队失败返回 -1。
int repl_send_error(struct kvs_repl_output out, const char *message);
// 仅解析主节点下发的一帧。payload 借用 data，不完整时调用方保留全部输入。
kvs_resp_result_t repl_parse_frame(const char *data, size_t length,
                                   struct repl_frame *frame, size_t *consumed);
// 编码可存入积压队列的内层命令。成功后调用方持有 *data，失败返回 -1。
int repl_encode_write(const char *command, const char *key, const char *value,
                      char **data, size_t *length);
// 将单条内层命令转成三个借用字段。DEL 的第三项为 NULL，空值为非空指针。
int repl_decode_write(char *data, size_t length, char *tokens[3]);
