// 读写 RESP2 持久化记录。文件分块读取，命令解析与网络入口复用同一协议函数。
#define _DEFAULT_SOURCE

#include "internal.h"
#include "kvs_resp.h"

#include <errno.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// 把一条记录编码为 RESP 并写入指定文件。written 可省略，提供时只在成功后返回编码字节数。
int persistence_write_record(int fd, const kvs_record_t *record, size_t *written) {
    if (!record || !record->command || !record->key) {
        errno = EINVAL;
        return -1;
    }
    // DEL 省略第三个字段。空串有非空指针，仍会编码成长度为零的第三个字段。
    kvs_resp_arg_t args[] = {
        {record->command, strlen(record->command)},
        {record->key, strlen(record->key)},
        {record->value, record->value ? strlen(record->value) : 0}
    };
    char *bytes;
    size_t length;
    if (kvs_resp_encode_command(args, record->value ? 3 : 2, &bytes, &length) < 0) return -1;
    int rc = persistence_write_all(fd, bytes, length);
    int error = errno;
    free(bytes);
    if (rc < 0) errno = error;
    else if (written) *written = length;
    return rc;
}

// RESP2 日志流式解析结果。
enum kvs_log_result {
    KVS_LOG_OK,          // 全部记录格式合法且回调执行成功
    KVS_LOG_INCOMPLETE,  // 文件末尾存在未写完的半条记录
    KVS_LOG_ERROR,       // 语法损坏、含非法 NUL、I/O 失败或回放回调报错
};

// 顺序回放完整记录。缓冲区只保留尚未解析的尾部，容量随实际读入的数据增长。
// 解析出的字段借用 buffer；引擎回调完成后才能移动它。源文件始终只读。
static enum kvs_log_result parse_stream(FILE *input, const char *path,
                                        kvs_apply_fn handler, void *context) {
    size_t capacity = 4096;
    char *buffer = malloc(capacity);
    size_t length = 0;
    size_t number = 0;
    enum kvs_log_result result = KVS_LOG_OK;
    if (!buffer) return KVS_LOG_ERROR;

    for (;;) {
        // 1. 按需倍增缓冲容量并从文件流续读数据（若上一轮残留半条长记录占满缓冲，须先扩容再 fread）。
        if (length == capacity) {
            if (capacity > SIZE_MAX / 2) {
                result = KVS_LOG_ERROR;
                break;
            }
            char *grown = realloc(buffer, capacity * 2);
            if (!grown) {
                result = KVS_LOG_ERROR;
                break;
            }
            buffer = grown;
            capacity *= 2;
        }
        size_t received = fread(buffer + length, 1, capacity - length, input);
        length += received;
        if (ferror(input)) {
            perror(path);
            result = KVS_LOG_ERROR;
            break;
        }

        // 2. 循环拆解缓冲中所有完整的 RESP2 记录，校验合法性后交由 handler 回放。
        size_t offset = 0;
        while (offset < length) {
            kvs_resp_arg_t args[3];
            size_t count, consumed;
            kvs_resp_result_t parsed = kvs_resp_parse_command(
                buffer + offset, length - offset, args, 3, &count, &consumed);
            if (parsed == KVS_RESP_INCOMPLETE) break;
            if (parsed == KVS_RESP_ERROR || count < 2) {
                fprintf(stderr, "%s: record %zu: invalid RESP command\n", path, number + 1);
                result = KVS_LOG_ERROR;
                goto cleanup;
            }

            // 回调接收 C 字符串：先拒绝字段内部嵌 NUL，再原地把字段末尾的 CR 覆写为 '\0'（仅改内存副本）。
            char *tokens[3] = {0};
            for (size_t i = 0; i < count; ++i) {
                if (memchr(args[i].data, '\0', args[i].length)) {
                    fprintf(stderr, "%s: record %zu: embedded NUL is not supported\n",
                            path, number + 1);
                    result = KVS_LOG_ERROR;
                    goto cleanup;
                }
                tokens[i] = buffer + (args[i].data - buffer);
                tokens[i][args[i].length] = '\0';
            }
            kvs_record_t record = {tokens[0], tokens[1], tokens[2]};
            // 回调失败就报告当前记录号并停止，后续命令可能依赖这条写入。
            const char *error = handler ? handler(&record, context) : NULL;
            if (error) {
                fprintf(stderr, "%s: record %zu: %s\n", path, number + 1, error);
                result = KVS_LOG_ERROR;
                goto cleanup;
            }
            ++number;
            offset += consumed;
        }

        // 3. 将末尾未读全的半条记录前移至缓冲开头；若已到 EOF 仍有残留字节，则判定尾部截断。
        length -= offset;
        memmove(buffer, buffer + offset, length);
        if (feof(input)) {
            if (length) {
                fprintf(stderr, "%s: record %zu: incomplete final record\n", path, number + 1);
                result = KVS_LOG_INCOMPLETE;
            }
            break;
        }
    }

cleanup:
    free(buffer);
    return result;
}

// 借用已打开的 fd 进行流式回放。关闭读取流后原 fd 仍可用，但文件偏移已改变。
int persistence_replay_records(int fd, const char *path, kvs_apply_fn handler, void *context) {
    // 刚写完的临时快照位于文件末尾，校验前必须和启动恢复一样回到文件开头。
    if (lseek(fd, 0, SEEK_SET) < 0) return -1;
    // dup() 复制描述符编号，共享文件偏移。fdopen() 再把副本包装成读取流。
    int read_fd = dup(fd);
    if (read_fd < 0) {
        perror(path);
        return -1;
    }

    FILE *input = fdopen(read_fd, "r");
    if (!input) {
        perror(path);
        close(read_fd);
        return -1;
    }

    enum kvs_log_result result = parse_stream(input, path, handler, context);
    // 关闭流会同时关闭副本，原 fd 留给调用方持锁和追加。
    fclose(input);
    return result == KVS_LOG_OK ? 0 : -1;
}
