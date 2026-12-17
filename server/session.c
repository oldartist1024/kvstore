// 连接的业务状态只存在于会话中。网络后端无需知道 RESP、SYNC 或复制角色。
#include "kvs_server.h"
#include <stdlib.h>
#include <string.h>
#include "kvstore.h"
#include "kvs_resp.h"
#include "replication/kvs_replication.h"

// 单条 TCP 连接对应的业务会话上下文，由网络层在建连时创建、断连时释放。
struct session {
    struct connection *connection;  // 借用的底层网络发送/控制句柄
    struct kvs_repl_peer *peer;     // 仅当被动连接经 SYNC 升级为下游从机后非空
    struct kvs_repl_output output;  // 适配给复制模块的输出回调包（queue/finish）
    bool outbound;                  // true 表示从节点主动连向主节点的上游复制链路
};

// 新连接建立时创建会话：绑定输出回调；若为主动连上游链路，则开启全双工并立即发送 SYNC 握手。
void *session_open(struct connection *connection, bool outbound) {
    // 1. 分配会话并记录底层连接与统一输出回调（供握手、增量推送和 ACK 共用）。
    struct session *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->connection = connection;
    s->outbound = outbound;
    s->output = (struct kvs_repl_output){
        .queue = connection_send, .context = connection, .finish = connection_finish
    };

    // 2. 主动连接上游主节点时开启全双工收发并入队首包 SYNC，失败则立即释放避免半初始化残留。
    if (outbound) {
        connection_enable_duplex(connection);
        if (kvs_repl_request_sync(s->output) < 0) {
            free(s);
            return NULL;
        }
    }
    return s;
}

// 连接关闭前调用：若已升级为下游从机，先从主节点广播链表摘除再释放会话。
void session_close(void *context) {
    struct session *s = context;
    if (s->peer) kvs_repl_detach(s->peer);
    free(s);
}

// 分发单条已解析的 RESP2 命令：先拒绝嵌 NUL 并构造 C 字符串，再按“复制控制 -> 普通 KV 业务”路由。
static int dispatch_command(struct session *s, char *frame, kvs_resp_arg_t *args, size_t count,
                            char **reply, size_t *length) {
    // 1. 校验字段不含内嵌 NUL，并借用每个字段末尾的 CR 原地写入 '\0' 构造 tokens 数组（零拷贝）。
    char *tokens[KVS_MAX_TOKENS] = {0};
    for (size_t i = 0; i < count; i++) {
        if (memchr(args[i].data, 0, args[i].length)) {
            if (s->peer) return -1;
            return kvs_resp_encode_error("ERR embedded NUL is not supported", reply, length);
        }
        tokens[i] = frame + (args[i].data - frame);
        tokens[i][args[i].length] = 0;
    }

    // 2. 先交由复制模块拦截 SYNC/REPLACK；若升级为从机则开启全双工，否则进入普通 KV 协议分发。
    switch (kvs_repl_dispatch(&s->peer, s->output, tokens, count)) {
        case KVS_REPL_CLOSE:
            return -1;
        case KVS_REPL_HANDLED:
            if (s->peer) connection_enable_duplex(s->connection);
            return 0;
        case KVS_REPL_BUSINESS:
            return kvs_resp_protocol(tokens, count, reply, length);
    }
    return -1;
}

// 网络层收到字节流时的回调：返回本次消费的字节数（末尾半帧保留待续），返回 -1 表示应关闭连接。
ptrdiff_t session_receive(void *context, char *data, size_t length) {
    struct session *s = context;
    size_t offset = 0;

    // 1. 主动连向主节点的上游链路，直接把原始字节流交由从节点复制状态机消费（FULLSYNC / REPL）。
    if (s->outbound) {
        if (kvs_repl_consume(data, length, &offset, s->output) < 0) return -1;
        return offset;
    }

    // 2. 被动接入连接（客户端或下游从机）：循环拆解所有完整 RESP2 帧并按序排队响应（支持 Pipeline）。
    while (offset < length) {
        kvs_resp_arg_t args[KVS_MAX_TOKENS];
        size_t count, used;
        char *reply = NULL;
        size_t size = 0;
        kvs_resp_result_t result = kvs_resp_parse_command(data + offset, length - offset, args,
                                                          KVS_MAX_TOKENS, &count, &used);
        // 半帧未收齐，停止消费并由网络层保留尾部等待下一次读事件。
        if (result == KVS_RESP_INCOMPLETE) break;
        if (result == KVS_RESP_ERROR) {
            // 帧损坏后无法可靠定位下一帧边界，生成错误响应并消费掉剩余全部字节，发完即断连。
            if (kvs_resp_encode_error("ERR invalid RESP command", &reply, &size) < 0) return -1;
            used = length - offset;
        } else if (dispatch_command(s, data + offset, args, count, &reply, &size) < 0)
            return -1;

        // 3. 将业务层编码出的响应入队底层写缓冲；若本帧格式损坏则标记写完后关闭连接。
        if (reply) {
            int rc = connection_send(s->connection, reply, size);
            free(reply);
            if (rc < 0) return -1;
        }
        offset += used;
        if (result == KVS_RESP_ERROR) connection_finish(s->connection);
    }
    return offset;
}
