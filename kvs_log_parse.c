// 逐行检查持久化日志，并打印解析出的原始命令和字段。
#define _DEFAULT_SOURCE

#include "kvs_log_parse.h"
#include <stdlib.h>
#include <sys/types.h>
#include <unistd.h>
#include <string.h>

struct log_record {
    const char *command;
    char *key;
    char *value;
};

// 用空字符替换行内的字段分隔符。字段指针借用同一个行缓冲区，
// 只在下一次 getline() 或释放缓冲区之前有效。
// strsep() 会保留空字段，因此可以发现连续空格，而不是把它们当成一个分隔符。
static const char *parse_record(char *line, struct log_record *record) {
    if (strpbrk(line, "\t\r\v\f")) return "unexpected whitespace in record";

    char *fields = line;
    record->command = strsep(&fields, " ");
    if (!*record->command) return "missing command";
    int needs_value = strcmp(record->command, "SDEL") != 0;
    if (needs_value && strcmp(record->command, "SSET") != 0 &&
        strcmp(record->command, "SMOD") != 0) {
        return "unknown command";
    }

    record->key = strsep(&fields, " ");
    if (!record->key || !*record->key) return "missing key";
    record->value = strsep(&fields, " ");
    if (needs_value && (!record->value || !*record->value)) return "missing value";
    if (fields || (!needs_value && record->value)) return "too many fields";
    return NULL;
}

enum kvs_log_result kvs_log_parse(FILE *input, const char *path,
                                  kvs_log_record_handler handler, void *context) {
    // 初次读取时由 getline() 分配缓冲区，之后复用，容量不足时自动扩展。
    char *line = NULL;
    size_t capacity = 0;
    size_t number = 0;
    ssize_t length;
    enum kvs_log_result result = KVS_LOG_OK;

    while ((length = getline(&line, &capacity, input)) >= 0) {
        ++number;
        // 写入端以 CRLF 结束记录。缺少 LF 的末行可能是一次未写完的追加。
        if (line[length - 1] != '\n') {
            fprintf(stderr, "%s:%zu: incomplete final line ignored\n", path, number);
            result = KVS_LOG_INCOMPLETE;
            break;
        }
        if (length < 2 || line[length - 2] != '\r') {
            fprintf(stderr, "%s:%zu: expected CRLF line ending\n", path, number);
            result = KVS_LOG_ERROR;
            break;
        }
        if (memchr(line, '\0', (size_t)length)) {
            fprintf(stderr, "%s:%zu: unexpected NUL byte\n", path, number);
            result = KVS_LOG_ERROR;
            break;
        }

        // 将 CR 的位置改为字符串结尾，传给字段解析的内容就不含 CRLF。
        line[length - 2] = '\0';
        struct log_record record;
        const char *error = parse_record(line, &record);
        // 只有格式正确的记录才交给引擎。应用失败时走同一条带行号的报错路径。
        if (!error && handler) {
            error = handler(record.command, record.key, record.value, context);
        }
        if (error) {
            fprintf(stderr, "%s:%zu: %s\n", path, number, error);
            result = KVS_LOG_ERROR;
            break;
        }

        // 只打印成功处理的记录，便于核对实际加载的内容。
        printf("line %zu  command=%s  key=%s", number, record.command, record.key);
        if (record.value) printf("  value=%s", record.value);
        putchar('\n');
    }

    if (ferror(input) || (length < 0 && !feof(input))) {
        perror(path);
        result = KVS_LOG_ERROR;
    }
    free(line);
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
