// 读取 RESP2 持久化记录。文件分块读取，命令解析与网络入口复用同一协议函数。
#define _DEFAULT_SOURCE

#include "kvs_log_parse.h"
#include "kvs_resp.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// 顺序回放完整记录。缓冲区只保留尚未解析的尾部，容量随实际读入的数据增长。
// 解析出的字段借用 buffer；引擎回调完成后才能移动它。源文件始终只读。
enum kvs_log_result kvs_log_parse(FILE *input, const char *path,
                                  kvs_log_record_handler handler, void *context) {
    size_t capacity = 4096;
    char *buffer = malloc(capacity);
    size_t length = 0;
    size_t number = 0;
    enum kvs_log_result result = KVS_LOG_OK;
    if (!buffer) return KVS_LOG_ERROR;

    for (;;) {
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

            // 旧引擎使用 C 字符串。确认没有内嵌 NUL 后，复用每个字段末尾的 CR
            // 放置字符串终止符；正文中的空格和换行保持原样，不需要复制整篇博客。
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
            const char *error = handler ? handler(tokens[0], tokens[1], tokens[2], context) : NULL;
            if (error) {
                fprintf(stderr, "%s: record %zu: %s\n", path, number + 1, error);
                result = KVS_LOG_ERROR;
                goto cleanup;
            }
            ++number;
            // 按长度展示摘要，避免多行正文混入启动信息或打印整篇长文。
            printf("%s: record %zu  command=%s  key_bytes=%zu  value_bytes=%zu\n",
                   path, number, tokens[0], args[1].length, count == 3 ? args[2].length : 0);
            offset += consumed;
        }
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

enum kvs_log_result kvs_log_read_fd(int fd, const char *path,
                                    kvs_log_record_handler handler, void *context) {
    // dup() 复制描述符编号，共享文件偏移。fdopen() 再把副本包装成读取流。
    int read_fd = dup(fd);
    if (read_fd < 0) {
        perror(path);
        return KVS_LOG_ERROR;
    }

    FILE *input = fdopen(read_fd, "r");
    if (!input) {
        perror(path);
        close(read_fd);
        return KVS_LOG_ERROR;
    }

    enum kvs_log_result result = kvs_log_parse(input, path, handler, context);
    // 关闭流会同时关闭副本，原 fd 留给调用方持锁和追加。
    fclose(input);
    return result;
}

/*

#include "kvs_log_parse.h"

#include <stdlib.h>

int main(int argc, char *argv[]) {
    if (argc != 2) {
        fprintf(stderr, "Usage: %s <log-path>\n", argv[0]);
        return EXIT_FAILURE;
    }

    const char *path = argv[1];
    FILE *input = fopen(path, "r");
    if (!input) {
        perror(path);
        return EXIT_FAILURE;
    }

    enum kvs_log_result result = kvs_log_parse(input, path, NULL, NULL);
    fclose(input);
    return result == KVS_LOG_ERROR ? EXIT_FAILURE : EXIT_SUCCESS;
}
*/
