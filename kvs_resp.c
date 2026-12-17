#include "kvs_resp.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// 解析 RESP 数组头（*数量\r\n）或字段长度头（$长度\r\n）。
// 从 *position 开始读取，校验前缀、十进制数字及结尾 CRLF，并检查数字是否溢出。
// 解析成功后，*number 保存字段数量或正文长度，*position 更新为头部结束后的下标：
//   - 解析 * 头部后，指向第一个字段的 $ 前缀。
//   - 解析 $ 头部后，指向当前字段的正文起始位置。
// 本函数只校验头部，正文及其末尾的 CRLF 由调用方处理。
// 返回 KVS_RESP_OK 表示成功，KVS_RESP_INCOMPLETE 表示数据不足，
// KVS_RESP_ERROR 表示格式非法或数字溢出。解析未成功时，两个输出参数保持不变。
static kvs_resp_result_t parse_header(const char *input, size_t length,
                                      size_t *position, char prefix, size_t *number) {
    size_t cursor = *position;
    if (cursor == length) return KVS_RESP_INCOMPLETE;
    if (input[cursor++] != prefix) return KVS_RESP_ERROR;

    size_t digits = 0;
    size_t value = 0;
    // 先在局部游标上试读，直到数字和 CRLF 都完整才更新调用方的位置。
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

// 从 input 缓冲区的起始位置解析一条完整的 RESP2 命令。
// 1. 调用 parse_header() 解析数组头（*数量\r\n），获取字段总数并校验是否超过 capacity。
// 2. 依次解析各字段的长度头（$长度\r\n），检查正文是否完整。
// 3. 将正文的起始地址和字节长度保存到 args[i]，跳过正文并校验末尾的 CRLF。
// 4. 全部解析成功后，*count 返回字段总数（包含命令名），*consumed 返回本条命令占用的字节数。
//
// args 中的字段直接借用 input 的内存，不复制正文，也不保证以 '\0' 结尾。
// 调用方须在移动、修改或释放 input 缓冲区前使用完解析结果。
// 每次调用仅解析一条命令，后续命令可从 input + *consumed 处继续解析。
//
// 返回 KVS_RESP_OK 表示解析成功，KVS_RESP_INCOMPLETE 表示数据尚未收全，
// KVS_RESP_ERROR 表示协议格式非法、数字溢出或字段数量不合法。
// 解析未成功时，*count 和 *consumed 均为 0，调用方不得使用 args 中的部分解析结果。
kvs_resp_result_t kvs_resp_parse_command(const char *input, size_t length,
                                        kvs_resp_arg_t *args, size_t capacity,
                                        size_t *count, size_t *consumed) {
    *count = 0;
    *consumed = 0;

    // 1. 解析数组头 *<fields>\r\n，校验字段数非零且不超过调用方容量。
    size_t position = 0;
    size_t fields;
    kvs_resp_result_t result = parse_header(input, length, &position, '*', &fields);
    if (result != KVS_RESP_OK) return result;
    if (!fields || fields > capacity) return KVS_RESP_ERROR;

    // 2. 逐个解析 $<size>\r\n<payload>\r\n；任一字段未收齐时 consumed 保持 0，由调用方继续攒包。
    for (size_t i = 0; i < fields; ++i) {
        size_t size;
        result = parse_header(input, length, &position, '$', &size);
        if (result != KVS_RESP_OK) return result;
        // 使用减法检查剩余字节，避免 position + size 发生整数溢出。
        if (size > length - position) return KVS_RESP_INCOMPLETE;
        args[i].data = input + position;
        args[i].length = size;
        position += size;
        // 读满正文后才检查结尾 CRLF，确保正文内部的 CRLF 不参与协议边界判断。
        if (position == length) return KVS_RESP_INCOMPLETE;
        if (input[position++] != '\r') return KVS_RESP_ERROR;
        if (position == length) return KVS_RESP_INCOMPLETE;
        if (input[position++] != '\n') return KVS_RESP_ERROR;
    }

    // 3. 全部字段完整且合法后，才一次性提交输出字段数和已消费总字节数。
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

// 将字段数组编码成一条 RESP 命令。返回的缓冲区由调用方释放，length 不含末尾 NUL。
int kvs_resp_encode_command(const kvs_resp_arg_t *args, size_t count,
                           char **output, size_t *length) {
    *output = NULL;
    *length = 0;
    if (!count || !args) {
        errno = EINVAL;
        return -1;
    }

    // 1. 第一遍计算总字节数（带溢出保护），一次性 malloc 精确内存避免反复 realloc。
    //    数组头额外占 3 字节（"*" + "\r\n"），每个字段额外占 5 字节（"$" + "\r\n" + "\r\n"）。
    size_t total = decimal_digits(count) + 3;
    for (size_t i = 0; i < count; ++i) {
        if (!args[i].data && args[i].length) {
            errno = EINVAL;
            return -1;
        }
        if (add_size(&total, decimal_digits(args[i].length) + 5) < 0 ||
            add_size(&total, args[i].length) < 0) return -1;
    }

    // 2. 第二遍写入数组头并按长度逐段 memcpy 正文（兼容内嵌换行或 NUL 字节）。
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

// 把 size 字节编码为 bulk string。长度为零仍表示一个存在的空值。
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

// 以加号开头编码单行成功响应，例如 OK。
int kvs_resp_encode_simple(const char *text, char **output, size_t *length) {
    return encode_line('+', text, output, length);
}

// 以减号开头编码单行错误响应，错误文本由命令层提供。
int kvs_resp_encode_error(const char *text, char **output, size_t *length) {
    return encode_line('-', text, output, length);
}

// 用 RESP 的负一长度表示查询未命中，区别于长度为零的空字符串。
int kvs_resp_encode_null(char **output, size_t *length) {
    return encode_line('$', "-1", output, length);
}
