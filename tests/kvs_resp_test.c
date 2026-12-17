// RESP2 接口演示。每段按“输入 -> 调用 -> 输出”的顺序打印，不需要启动服务端。
#include "../kvs_resp.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// 按明确长度显示字节，把真实 CR/LF/NUL 转成可见转义，便于观察协议边界。
static void print_bytes(const char *data, size_t length) {
    putchar('"');
    for (size_t i = 0; i < length; ++i) {
        switch ((unsigned char)data[i]) {
        case '\r': fputs("\\r", stdout); break;
        case '\n': fputs("\\n", stdout); break;
        case '\t': fputs("\\t", stdout); break;
        case '\0': fputs("\\0", stdout); break;
        case '\\': fputs("\\\\", stdout); break;
        case '"': fputs("\\\"", stdout); break;
        default: putchar((unsigned char)data[i]); break;
        }
    }
    putchar('"');
}

// 展示解析结果。args 借用 input 的字节，只有解析成功时才读取这些字段。
static void demo_parse(const char *label, const char *input, size_t length,
                       kvs_resp_result_t expected) {
    kvs_resp_arg_t args[3] = {0};
    // 用非零初值检查失败路径是否把两个输出都清零，防止调用方误消费半条命令。
    size_t count = 99;
    size_t consumed = 99;

    printf("\n%s\n输入 input = ", label);
    print_bytes(input, length);
    printf("\n输入 length = %zu，capacity = 3\n", length);
    puts("调用前 count = 99，consumed = 99");
    puts("调用 kvs_resp_parse_command(input, length, args, 3, &count, &consumed)");

    kvs_resp_result_t result =
        kvs_resp_parse_command(input, length, args, 3, &count, &consumed);

    printf("输出 result = %d（1=成功，0=未收全，-1=格式错误）\n", result);
    printf("输出 count = %zu，consumed = %zu\n", count, consumed);
    assert(result == expected);
    if (result != KVS_RESP_OK) {
        assert(count == 0 && consumed == 0);
        return;
    }

    for (size_t i = 0; i < count; ++i) {
        printf("args[%zu].length = %zu，data = ", i, args[i].length);
        print_bytes(args[i].data, args[i].length);
        putchar('\n');
    }
    printf("尚未消费的字节 = ");
    print_bytes(input + consumed, length - consumed);
    putchar('\n');
}

// 展示编码后的字节。output 由各编码函数分配，展示后由调用方 free。
static void print_encoded(int result, const char *output, size_t length) {
    printf("输出 result = %d，length = %zu，output = ", result, length);
    assert(result == 0);
    print_bytes(output, length);
    putchar('\n');
}

// 依次演示命令编解码、拆包、连续命令，以及四类响应编码。
int main(void) {
    kvs_resp_arg_t args[] = {
        {"SSET", 4},
        {"blog 1", 6},
        {"hello\nworld", 11}
    };
    char *output = NULL;
    size_t length = 0;

    puts("1. 编码命令，key 含空格，value 含真实换行");
    for (size_t i = 0; i < 3; ++i) {
        printf("输入 args[%zu] = { data = ", i);
        print_bytes(args[i].data, args[i].length);
        printf(", length = %zu }\n", args[i].length);
    }
    puts("调用前 output = NULL，length = 0");
    puts("调用 kvs_resp_encode_command(args, 3, &output, &length)");
    int result = kvs_resp_encode_command(args, 3, &output, &length);
    print_encoded(result, output, length);
    const char expected[] =
        "*3\r\n$4\r\nSSET\r\n$6\r\nblog 1\r\n$11\r\nhello\nworld\r\n";
    assert(length == sizeof(expected) - 1);
    assert(memcmp(output, expected, length) == 0);

    demo_parse("2. 解析上面编码出的完整命令", output, length, KVS_RESP_OK);
    // 少收最后一个 LF，正文已到齐，但字段结束符尚未完整。
    demo_parse("3. 模拟拆包，只收到前 length-1 字节",
               output, length - 1, KVS_RESP_INCOMPLETE);
    free(output);

    const char pipeline[] =
        "*2\r\n$4\r\nSGET\r\n$1\r\na\r\n"
        "*2\r\n$4\r\nSDEL\r\n$1\r\nb\r\n";
    demo_parse("4. 一次收到两条命令，观察 consumed 和剩余数据",
               pipeline, sizeof(pipeline) - 1, KVS_RESP_OK);

    const char invalid[] = "*1\r\n$3\r\nSETX\n";
    demo_parse("5. 格式错误：SET 后应该是 CRLF，实际却是 X 和 LF",
               invalid, sizeof(invalid) - 1, KVS_RESP_ERROR);

    puts("\n6. 编码 GET 正文，输入 value = \"hello\\nworld\"，size = 11");
    puts("调用 kvs_resp_encode_bulk(\"hello\\nworld\", 11, &output, &length)");
    result = kvs_resp_encode_bulk("hello\nworld", 11, &output, &length);
    print_encoded(result, output, length);
    free(output);

    puts("\n7. 编码成功响应，输入 text = \"OK\"");
    puts("调用 kvs_resp_encode_simple(\"OK\", &output, &length)");
    result = kvs_resp_encode_simple("OK", &output, &length);
    print_encoded(result, output, length);
    free(output);

    puts("\n8. 编码错误响应，输入 text = \"ERR bad command\"");
    puts("调用 kvs_resp_encode_error(\"ERR bad command\", &output, &length)");
    result = kvs_resp_encode_error("ERR bad command", &output, &length);
    print_encoded(result, output, length);
    free(output);

    puts("\n9. 编码键不存在的响应");
    puts("调用 kvs_resp_encode_null(&output, &length)");
    result = kvs_resp_encode_null(&output, &length);
    print_encoded(result, output, length);
    free(output);

    puts("\n10. 编码空 value，与键不存在的响应比较");
    puts("调用 kvs_resp_encode_bulk(NULL, 0, &output, &length)");
    result = kvs_resp_encode_bulk(NULL, 0, &output, &length);
    print_encoded(result, output, length);
    free(output);
    return 0;
}
