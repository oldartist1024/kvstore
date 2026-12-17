// 主节点决定发什么、从哪里补发。网络层持有连接和待发送字节。
#include "internal.h"
#include <stdlib.h>
#include <string.h>

// 调用方保证队列非空。删除最后一个节点时同步清空尾指针。
static void remove_oldest(struct repl_backlog *log) {
    struct repl_entry *entry = log->head;
    log->head = entry->next;
    if (!log->head) log->tail = NULL;
    log->bytes -= entry->length;
    free(entry->data);
    free(entry);
}

// 沿用原来的序号分配时机。分配失败不推进序号，无从节点时超大记录只推进序号。
const struct repl_entry *repl_backlog_append(struct repl_backlog *log, char *data,
                                             size_t length, bool has_peers) {
    // 1. 分配节点并推进全局序号；无在线从机且单条命令超过上限时，只推进序号不驻留内存。
    struct repl_entry *entry = malloc(sizeof(*entry));
    if (!entry) {
        free(data);
        return NULL;
    }
    uint64_t seq = ++log->latest;
    if (!has_peers && length > KVS_REPL_MAX_BACKLOG_BYTES) {
        free(data);
        free(entry);
        return NULL;
    }

    // 2. 尾插进入积压链表并累加正文总字节数。
    *entry = (struct repl_entry){.seq = seq, .data = data, .length = length};
    if (log->tail) log->tail->next = entry;
    else log->head = entry;
    log->tail = entry;
    log->bytes += length;

    // 3. 超出 64MB 上限时从队头淘汰旧记录，但始终保留刚插入的当前记录供本轮广播。
    while (log->bytes > KVS_REPL_MAX_BACKLOG_BYTES && log->head != entry)
        remove_oldest(log);
    return entry;
}

// 位置相同时无需补发。其余情况沿用旧协议，只根据队首判断所需起点是否仍在。
bool repl_backlog_can_resume(const struct repl_backlog *log, uint64_t last) {
    if (last == 0 || last > log->latest) return false;
    return last == log->latest || (log->head && last + 1 >= log->head->seq);
}

// ACK 表示下一条期望记录，等于 next 的记录仍需保留。
void repl_backlog_trim(struct repl_backlog *log, uint64_t next) {
    while (log->head && log->head->seq < next) remove_oldest(log);
}

// 退出时释放所有命令副本，下一次初始化从序号零开始。
void repl_backlog_clear(struct repl_backlog *log) {
    while (log->head) remove_oldest(log);
    log->latest = 0;
}

// 主节点视角下单个下游从机的复制会话。
struct kvs_repl_peer {
    struct kvs_repl_output output; // 向该从机排队发送帧的网络回调
    uint64_t next_ack;             // 旧协议的清理边界，严格小于此序号的记录可被该会话放弃
    bool failed;                   // 入队失败后等待网络层关闭，后续广播跳过本会话
    struct kvs_repl_peer *next;    // 挂入全局 peers 广播单链表
};

static struct kvs_repl_peer *peers;        // 所有在线从机链表
static struct repl_backlog history;        // 主节点全局增量积压队列
static repl_export_fn export_snapshot;     // 存储层提供的全量快照导出回调

// 导出由存储层负责。主节点只关心返回的字节及其长度，不持有引擎或文件句柄。
void repl_master_init(repl_export_fn export_fn) {
    export_snapshot = export_fn;
}

// 只有连接仍在线时才参与最小确认位置的计算。旧协议忽略重复或倒退的确认。
static void acknowledge(struct kvs_repl_peer *peer, uint64_t next) {
    if (next > peer->next_ack) peer->next_ack = next;
    uint64_t minimum = UINT64_MAX;
    for (struct kvs_repl_peer *p = peers; p; p = p->next) {
        if (p->next_ack < minimum) minimum = p->next_ack;
    }
    if (minimum != UINT64_MAX) repl_backlog_trim(&history, minimum);
}

// 同一轮事件内同步导出快照并确定序号。入队回调复制字节后即可释放原文件内容。
static int send_snapshot(struct kvs_repl_peer *peer) {
    char *data;
    size_t length;
    if (export_snapshot(&data, &length) < 0) return -1;
    int rc = repl_send_frame(peer->output, REPL_SNAPSHOT, history.latest, data, length);
    free(data);
    if (rc < 0) return -1;
    // 保持现有清理策略，快照一入队就设置边界。此时尚未收到真实的 REPLACK。
    peer->next_ack = history.latest + 1;
    return 0;
}

// 找不到续传起点则发送完整快照。双方序号一致时直接成功，旧协议没有握手完成帧。
static int synchronize(struct kvs_repl_peer *peer, uint64_t last) {
    if (!repl_backlog_can_resume(&history, last)) return send_snapshot(peer);
    for (const struct repl_entry *e = history.head; e; e = e->next) {
        if (e->seq <= last) continue;
        if (repl_send_frame(peer->output, REPL_WRITE, e->seq, e->data, e->length) < 0)
            return -1;
    }
    peer->next_ack = last + 1;
    return 0;
}

// 首次 SYNC 出错仍按普通连接回复。错误本身也无法入队时才要求关闭连接。
static enum kvs_repl_dispatch reject_sync(struct kvs_repl_output out, const char *error) {
    return repl_send_error(out, error) < 0 ? KVS_REPL_CLOSE : KVS_REPL_HANDLED;
}

// 同步内容准备好后再登记会话，避免失败路径需要撤销链表和连接角色两处状态。
static enum kvs_repl_dispatch attach_peer(struct kvs_repl_peer **slot,
                                          struct kvs_repl_output out, uint64_t last) {
    struct kvs_repl_peer *peer = calloc(1, sizeof(*peer));
    if (!peer) return reject_sync(out, "ERR out of memory attaching replica");
    peer->output = out;
    if (synchronize(peer, last) < 0) {
        free(peer);
        return reject_sync(out, "ERR failed to prepare sync data");
    }
    peer->next = peers;
    peers = peer;
    *slot = peer;
    return KVS_REPL_HANDLED;
}

// 普通连接仅拦截 SYNC。升级后的连接只允许请求重新同步或报告进度。
enum kvs_repl_dispatch kvs_repl_dispatch(struct kvs_repl_peer **slot,
                                        struct kvs_repl_output out,
                                        char **tokens, size_t count) {
    if (!count) return KVS_REPL_BUSINESS;
    bool sync = strcmp(tokens[0], "SYNC") == 0;
    struct kvs_repl_peer *peer = *slot;

    // 1. 尚未升级的普通连接：非 SYNC 直接放行回业务层；若收到 SYNC 则校验角色与参数个数。
    if (!peer) {
        if (!sync) return KVS_REPL_BUSINESS;
        if (kvs_repl_is_replica()) return reject_sync(out, "ERR cannot SYNC from a replica");
        if (count != 2) return reject_sync(out, "ERR wrong number of arguments for 'SYNC'");
    }

    // 2. 解析第二参数序号；首次 SYNC 合法则升级并挂入 peers 链表。
    uint64_t seq;
    if (count != 2 || repl_parse_sequence(tokens[1], strlen(tokens[1]), &seq) < 0)
        return peer ? KVS_REPL_CLOSE : reject_sync(out, "ERR invalid SYNC sequence");
    if (!peer) return attach_peer(slot, out, seq);

    // 3. 已升级的从机连接：仅接受重新 SYNC 或 REPLACK 进度确认，其余命令直接断开。
    if (sync) return synchronize(peer, seq) < 0 ? KVS_REPL_CLOSE : KVS_REPL_HANDLED;
    if (strcmp(tokens[0], "REPLACK") != 0) return KVS_REPL_CLOSE;
    acknowledge(peer, seq);
    return KVS_REPL_HANDLED;
}

// 解绑只释放复制会话。连接和缓冲区仍由网络层随后释放。
void kvs_repl_detach(struct kvs_repl_peer *peer) {
    if (!peer) return;
    for (struct kvs_repl_peer **link = &peers; *link; link = &(*link)->next) {
        if (*link != peer) continue;
        *link = peer->next;
        free(peer);
        return;
    }
}

// 退出时释放尚未解绑的会话以及全部积压记录。
void repl_master_clear(void) {
    while (peers) kvs_repl_detach(peers);
    repl_backlog_clear(&history);
    export_snapshot = NULL;
}

// 成功写入后编码一次内层命令，由积压队列接管。沿用原行为，编码或分配失败不补发。
// 广播只安排发送，不等待从节点回复，也不改变客户端写入结果。
void kvs_repl_feed(const char *command, const char *key, const char *value) {
    if (kvs_repl_is_replica() || !command || !key) return;

    // 1. 一次编码原始写命令并入队积压链表，生成全局递增 seq。
    char *data;
    size_t length;
    if (repl_encode_write(command, key, value, &data, &length) < 0) return;
    const struct repl_entry *entry = repl_backlog_append(&history, data, length, peers != NULL);
    if (!entry) return;

    // 2. 向所有健康从机异步广播 REPL 帧；单个从机入队失败仅标记该从机并安排排空关闭，不影响其他从机。
    for (struct kvs_repl_peer *p = peers; p; p = p->next) {
        if (p->failed) continue;
        int rc = repl_send_frame(p->output, REPL_WRITE, entry->seq, entry->data, entry->length);
        p->failed = rc < 0;
        if (p->failed && p->output.finish) p->output.finish(p->output.context);
    }
}
