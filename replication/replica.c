// 单实例生命周期与从节点的同步进度。建连、断线和收发缓冲由网络层管理。
#include "internal.h"

static struct kvs_repl_storage repl_storage;

// 从节点全局复制进度（跨断线重连保持不变，直至进程退出）。
static struct {
    bool configured;    // 是否以从节点角色启动
    bool ready;         // 是否已完成至少一次 FULLSYNC 快照安装（为 true 后对外开放读）
    uint64_t last_seq;  // 本地已成功应用并落盘的最新主节点序号
} replica;

// 进程启动只初始化一次。重连时不能重置进度，否则每次都会请求全量快照。
void kvs_repl_init(bool is_replica, struct kvs_repl_storage storage) {
    if (is_replica) repl_storage = storage;
    else repl_master_init(storage.export_snapshot);
    replica.configured = is_replica;
}

// 网络停止后释放主节点持有的历史和会话，撤销存储回调。
void kvs_repl_shutdown(void) {
    repl_master_clear();
    repl_storage = (struct kvs_repl_storage){0};
    replica.configured = false;
    replica.ready = false;
    replica.last_seq = 0;
}

// 角色来自启动配置，暂时失去上游连接不会改变只读权限。
bool kvs_repl_is_replica(void) {
    return replica.configured;
}

// 首次安装快照后即可读。断线重连期间允许继续读取上一次同步的数据。
bool kvs_repl_is_ready(void) {
    return replica.ready;
}

// 初次连接发送 SYNC 0，重连时携带最后成功应用的序号。
int kvs_repl_request_sync(struct kvs_repl_output upstream) {
    if (!replica.configured) return -1;
    return repl_send_frame(upstream, REPL_SYNC, replica.last_seq, NULL, 0);
}

// 只有存储操作成功才推进位置。沿用旧协议的去重规则，不额外拒绝跳号。
static int apply_frame(char *input, const struct repl_frame *frame) {
    if (frame->kind == REPL_SNAPSHOT) {
        // 1. 全量快照帧：校验并原子替换本地快照与在线数据集，成功后开放读服务。
        if (repl_storage.install_snapshot(frame->payload.data, frame->payload.length) < 0)
            return -1;
        replica.ready = true;
    } else {
        // 2. 增量写帧：跳过已应用过的旧序号，解码内层写命令并同步更新内存与本地增量日志。
        if (frame->seq <= replica.last_seq) return 0;
        // payload 借用本帧输入。通过偏移取回可写地址，不改外层帧边界。
        char *command = input + (frame->payload.data - input);
        char *tokens[3];
        if (repl_decode_write(command, frame->payload.length, tokens) < 0) return -1;
        if (repl_storage.apply_write(tokens[0], tokens[1], tokens[2]) < 0) return -1;
    }
    replica.last_seq = frame->seq;
    return 0;
}

// 一次接收可包含多帧。重复记录也确认当前进度，避免对方重发时重复执行写入。
int kvs_repl_consume(char *data, size_t length, size_t *consumed,
                     struct kvs_repl_output upstream) {
    *consumed = 0;
    if (!replica.configured) return -1;
    while (*consumed < length) {
        struct repl_frame frame;
        size_t used;
        char *input = data + *consumed;
        kvs_resp_result_t rc = repl_parse_frame(input, length - *consumed, &frame, &used);
        if (rc == KVS_RESP_INCOMPLETE) break;
        if (rc == KVS_RESP_ERROR || apply_frame(input, &frame) < 0) return -1;
        // ACK 携带下一条期望序号。若入队失败，重连时仍使用刚刚应用成功的位置。
        *consumed += used;
        if (repl_send_frame(upstream, REPL_ACK, replica.last_seq + 1, NULL, 0) < 0)
            return -1;
    }
    return 0;
}
