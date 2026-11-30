#ifndef KVS_RESP_H_
#define KVS_RESP_H_

#include <stddef.h>

// 字段按字节长度描述，正文中的空格、换行和 NUL 都是普通数据。
typedef struct {
    const char *data;
    size_t length;
} kvs_resp_arg_t;

typedef enum {
    KVS_RESP_ERROR = -1,
    KVS_RESP_INCOMPLETE = 0,
    KVS_RESP_OK = 1
} kvs_resp_result_t;

// 解析一条 RESP2 命令（bulk string 数组），不修改输入或执行命令。
// args 由调用方提供，capacity 是可容纳的字段数。成功后字段借用 input，
// 在输入被修改、移动或释放前有效。count 和 consumed 是字段数及命令字节数。
// 未收全时保留 input 后继续追加再解析；失败或未收全时 count/consumed 为 0。
// 输出指针须有效，input 可在 length=0 时为 NULL。
kvs_resp_result_t kvs_resp_parse_command(const char *input, size_t length,
                                        kvs_resp_arg_t *args, size_t capacity,
                                        size_t *count, size_t *consumed);

// 编码至少含命令名的一条命令。成功返回 0，output 由调用方 free，
// length 为发送字节数。失败返回 -1 并设置 errno，output=NULL、length=0。
// 以下编码函数遵循相同的所有权和错误约定，output/length 指针须有效。
int kvs_resp_encode_command(const kvs_resp_arg_t *args, size_t count,
                           char **output, size_t *length);

// 编码 bulk string 响应，按 size 复制 value，可包含 NUL。
// size=0 时 value 可为 NULL，生成空字符串响应。
int kvs_resp_encode_bulk(const char *value, size_t size, char **output, size_t *length);

// 编码 +OK 一类简单响应，text 须为不含 CR/LF 的 NUL 结尾字符串。
int kvs_resp_encode_simple(const char *text, char **output, size_t *length);

// 编码 -ERR 一类错误响应，text 须为不含 CR/LF 的 NUL 结尾字符串。
int kvs_resp_encode_error(const char *text, char **output, size_t *length);

// 编码 $-1 响应，用于表示键不存在，与空字符串区分。
int kvs_resp_encode_null(char **output, size_t *length);

#endif  // KVS_RESP_H_
