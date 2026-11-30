#include "kvs_resp.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// 读取 *数量或 $长度头部。仅头部寻找 CRLF，正文由调用方按长度读取。
// 数字溢出即报错，避免超大长度回绕后被当成短字段。
static kvs_resp_result_t parse_header(const char *input, size_t length,
                                      size_t *position, char prefix, size_t *number) {
    size_t cursor = *position;
    if (cursor == length) return KVS_RESP_INCOMPLETE;
    if (input[cursor++] != prefix) return KVS_RESP_ERROR;

    size_t digits = 0;
    size_t value = 0;
    while (cursor < length && input[cursor] >= '0' && input[cursor] <= '9') {
        unsigned int digit = (unsigned int)(input[cursor++] - '0');
        if (value > (SIZE_MAX - digit) / 10) return KVS_RESP_ERROR;
        value = value * 10 + digit;
        ++digits;
    }
    if (cursor == length) return KVS_RESP_INCOMPLETE;
    if (!digits || input[cursor++] != '\r') return KVS_RESP_ERROR;
    if (cursor == length) return KVS_RESP_INCOMPLETE;
    if (input[cursor++] != '\n') return KVS_RESP_ERROR;
    *position = cursor;
    *number = value;
    return KVS_RESP_OK;
}

kvs_resp_result_t kvs_resp_parse_command(const char *input, size_t length,
                                        kvs_resp_arg_t *args, size_t capacity,
                                        size_t *count, size_t *consumed) {
    *count = 0;
    *consumed = 0;
    size_t position = 0;
    size_t fields;
    kvs_resp_result_t result = parse_header(input, length, &position, '*', &fields);
    if (result != KVS_RESP_OK) return result;
    if (!fields || fields > capacity) return KVS_RESP_ERROR;

    for (size_t i = 0; i < fields; ++i) {
        size_t size;
        result = parse_header(input, length, &position, '$', &size);
        if (result != KVS_RESP_OK) return result;
        // 使用减法检查剩余字节，避免 position+size 溢出。
        if (size > length - position) return KVS_RESP_INCOMPLETE;
        args[i].data = input + position;
        args[i].length = size;
        position += size;
        // 读满正文后才检查结尾，正文中的 CRLF 不参与边界判断。
        if (position == length) return KVS_RESP_INCOMPLETE;
        if (input[position++] != '\r') return KVS_RESP_ERROR;
        if (position == length) return KVS_RESP_INCOMPLETE;
        if (input[position++] != '\n') return KVS_RESP_ERROR;
    }
    *count = fields;
    *consumed = position;
    return KVS_RESP_OK;
}

// 计算长度的十进制位数，用于准确预留头部空间。
static size_t decimal_digits(size_t value) {
    size_t digits = 1;
    while (value >= 10) {
        value /= 10;
        ++digits;
    }
    return digits;
}

// 累加编码大小，始终保留尾部 NUL 的空间。
static int add_size(size_t *total, size_t amount) {
    if (amount >= SIZE_MAX - *total) {
        errno = EOVERFLOW;
        return -1;
    }
    *total += amount;
    return 0;
}

// 写入 *或$头部，返回字节数。output 须已预留足够空间。
static size_t write_header(char *output, char prefix, size_t number) {
    char header[3 * sizeof(size_t) + 4];
    int size = snprintf(header, sizeof(header), "%c%zu\r\n", prefix, number);
    memcpy(output, header, (size_t)size);
    return (size_t)size;
}

int kvs_resp_encode_command(const kvs_resp_arg_t *args, size_t count,
                           char **output, size_t *length) {
    *output = NULL;
    *length = 0;
    if (!count || !args) {
        errno = EINVAL;
        return -1;
    }
    size_t total = decimal_digits(count) + 3;
    for (size_t i = 0; i < count; ++i) {
        if (!args[i].data && args[i].length) {
            errno = EINVAL;
            return -1;
        }
        if (add_size(&total, decimal_digits(args[i].length) + 5) < 0 ||
            add_size(&total, args[i].length) < 0) return -1;
    }
    char *buffer = malloc(total + 1);
    if (!buffer) return -1;
    size_t position = write_header(buffer, '*', count);
    for (size_t i = 0; i < count; ++i) {
        position += write_header(buffer + position, '$', args[i].length);
        if (args[i].length) memcpy(buffer + position, args[i].data, args[i].length);
        position += args[i].length;
        memcpy(buffer + position, "\r\n", 2);
        position += 2;
    }
    buffer[total] = '\0';
    *output = buffer;
    *length = total;
    return 0;
}

int kvs_resp_encode_bulk(const char *value, size_t size, char **output, size_t *length) {
    *output = NULL;
    *length = 0;
    if (!value && size) {
        errno = EINVAL;
        return -1;
    }
    size_t total = decimal_digits(size) + 5;
    if (add_size(&total, size) < 0) return -1;
    char *buffer = malloc(total + 1);
    if (!buffer) return -1;
    size_t position = write_header(buffer, '$', size);
    if (size) memcpy(buffer + position, value, size);
    memcpy(buffer + position + size, "\r\n", 2);
    buffer[total] = '\0';
    *output = buffer;
    *length = total;
    return 0;
}

// 编码单行响应，拒绝 CR/LF，避免把一条响应变成多个协议片段。
static int encode_line(char prefix, const char *text, char **output, size_t *length) {
    *output = NULL;
    *length = 0;
    if (!text || strpbrk(text, "\r\n")) {
        errno = EINVAL;
        return -1;
    }
    size_t size = strlen(text);
    size_t total = 3;
    if (add_size(&total, size) < 0) return -1;
    char *buffer = malloc(total + 1);
    if (!buffer) return -1;
    buffer[0] = prefix;
    memcpy(buffer + 1, text, size);
    memcpy(buffer + 1 + size, "\r\n", 3);
    *output = buffer;
    *length = total;
    return 0;
}

int kvs_resp_encode_simple(const char *text, char **output, size_t *length) {
    return encode_line('+', text, output, length);
}

int kvs_resp_encode_error(const char *text, char **output, size_t *length) {
    return encode_line('-', text, output, length);
}

int kvs_resp_encode_null(char **output, size_t *length) {
    return encode_line('$', "-1", output, length);
}
