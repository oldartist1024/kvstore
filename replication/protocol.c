// 仅处理复制协议的字节布局。通用 RESP 分帧与编码仍由 kvs_resp 完成。

#include "internal.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// 数据来自 RESP 切片，不能假定末尾有 NUL。先检查乘加是否会越界。
int repl_parse_sequence(const char *data, size_t length, uint64_t *seq) {
    if (!length) return -1;
    uint64_t value = 0;
    for (size_t i = 0; i < length; ++i) {
        if (data[i] < '0' || data[i] > '9') return -1;
        unsigned digit = data[i] - '0';
        if (value > (UINT64_MAX - digit) / 10) return -1;
        value = value * 10 + digit;
    }
    *seq = value;
    return 0;
}

// 网络层在回调内复制字节，因此无论入队是否成功都释放编码缓冲。
static int queue_encoded(struct kvs_repl_output out, char *bytes, size_t length) {
    int rc = out.queue(out.context, bytes, length);
    free(bytes);
    return rc;
}

// 四种帧共用前两个字段，第三个字段是否存在取决于消息类型。
int repl_send_frame(struct kvs_repl_output out, enum repl_kind kind, uint64_t seq,
                    const char *payload, size_t length) {
    static const char *const names[] = {
        [REPL_SYNC] = "SYNC", [REPL_ACK] = "REPLACK",
        [REPL_SNAPSHOT] = "FULLSYNC", [REPL_WRITE] = "REPL"
    };
    char number[32];
    int n = snprintf(number, sizeof(number), "%" PRIu64, seq);
    if (n < 0 || (size_t)n >= sizeof(number)) return -1;
    kvs_resp_arg_t args[] = {
        {names[kind], strlen(names[kind])}, {number, (size_t)n}, {payload, length}
    };
    size_t count = (kind == REPL_SYNC || kind == REPL_ACK) ? 2 : 3;
    char *bytes;
    size_t size;
    if (kvs_resp_encode_command(args, count, &bytes, &size) < 0) return -1;
    return queue_encoded(out, bytes, size);
}

// 首次握手失败时给普通连接返回一条 RESP 错误。
int repl_send_error(struct kvs_repl_output out, const char *message) {
    char *bytes;
    size_t length;
    if (kvs_resp_encode_error(message, &bytes, &length) < 0) return -1;
    return queue_encoded(out, bytes, length);
}

// 保留旧解析容量。完整帧必须恰好有三个字段，先验证类型和序号再交给业务层。
kvs_resp_result_t repl_parse_frame(const char *data, size_t length,
                                   struct repl_frame *frame, size_t *consumed) {
    // 1. 按标准 RESP2 解析外层数组帧（不完整直接返回 INCOMPLETE 等待续读）。
    kvs_resp_arg_t args[4];
    size_t count;
    kvs_resp_result_t rc = kvs_resp_parse_command(data, length, args, 4, &count, consumed);
    if (rc != KVS_RESP_OK) return rc;

    // 2. 校验字段数恰好为 3 且第 2 字段为合法 uint64 序号。
    if (count != 3 || repl_parse_sequence(args[1].data, args[1].length, &frame->seq) < 0)
        return KVS_RESP_ERROR;

    // 3. 识别主节点下发帧类型（FULLSYNC 全量快照 / REPL 增量写）并借用第 3 字段载荷。
    if (args[0].length == 8 && !memcmp(args[0].data, "FULLSYNC", 8))
        frame->kind = REPL_SNAPSHOT;
    else if (args[0].length == 4 && !memcmp(args[0].data, "REPL", 4))
        frame->kind = REPL_WRITE;
    else return KVS_RESP_ERROR;
    frame->payload = args[2];
    return KVS_RESP_OK;
}

// 内层只包含原始写命令，广播或补发时再套上 REPL 和序号。
// DEL 没有第三个字段，写入空串时则保留一个零长度字段。
int repl_encode_write(const char *command, const char *key, const char *value,
                      char **data, size_t *length) {
    kvs_resp_arg_t args[] = {
        {command, strlen(command)}, {key, strlen(key)}, {value, value ? strlen(value) : 0}
    };
    return kvs_resp_encode_command(args, value ? 3 : 2, data, length);
}

// 外层已经完整，内层必须恰好容纳一条命令。借用每个字段后的 CR 存放结束符，
// 避免复制整条命令。调用者在应用完成前不得移动接收缓冲。
int repl_decode_write(char *data, size_t length, char *tokens[3]) {
    kvs_resp_arg_t args[3];
    size_t count, used;
    if (kvs_resp_parse_command(data, length, args, 3, &count, &used) != KVS_RESP_OK ||
        used != length || count < 2) return -1;
    tokens[2] = NULL;
    for (size_t i = 0; i < count; ++i) {
        if (memchr(args[i].data, '\0', args[i].length)) return -1;
        tokens[i] = data + (args[i].data - data);
        tokens[i][args[i].length] = '\0';
    }
    return 0;
}
