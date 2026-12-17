#ifndef KVS_RESP_H_
#define KVS_RESP_H_

#include <stddef.h>

// 单个 RESP2 参数切片（借用调用方输入缓冲区，不以 NUL 判定边界，空格/换行/NUL 均为普通字节）。
typedef struct {
    const char *data;  // 参数正文起始地址
    size_t length;     // 参数正文字节长度
} kvs_resp_arg_t;

// RESP2 命令解析状态。
typedef enum {
    KVS_RESP_ERROR = -1,      // 协议格式非法或长度溢出
    KVS_RESP_INCOMPLETE = 0,  // 数据尚未收齐，保留缓冲继续读取
    KVS_RESP_OK = 1           // 成功解析出一条完整命令
} kvs_resp_result_t;

// 解析一条 RESP2 命令（bulk string 数组），不修改输入或执行命令。
// args 由调用方提供，capacity 是可容纳的字段数。成功后字段借用 input，
// 在输入被修改、移动或释放前有效。count 和 consumed 是字段数及命令字节数。
// 未收全时保留 input 后继续追加再解析；失败或未收全时 count/consumed 为 0。
// 输出指针须有效，input 可在 length=0 时为 NULL。
kvs_resp_result_t kvs_resp_parse_command(const char *input, size_t length,
                                        kvs_resp_arg_t *args, size_t capacity,
                                        size_t *count, size_t *consumed);

// RESP2 编码接口的共同约定
// output 和 length 必须是有效指针。编码过程只读取输入，生成独立的缓冲区。
// 成功返回 0，调用方用完后须 free(*output)。发送或写文件时使用 *length 字节，
// 其中包含协议规定的 CRLF，不含缓冲区末尾额外添加的 '\0'。
// 失败返回 -1 并设置 errno，此时 *output 为 NULL，*length 为 0。

// 将 args 中的 count 个字段编码为一条命令，用于客户端请求、持久化记录和主从复制。
// count 至少为 1，包含命令名。每个字段按自身的 length 字节读取，无须以 NUL 结尾。
// 输出以数组头开头，随后每个字段分别编码为带长度的 Bulk String。
// 例如 GET name 编码为 "*2\r\n$3\r\nGET\r\n$4\r\nname\r\n"，共 23 字节。
int kvs_resp_encode_command(const kvs_resp_arg_t *args, size_t count,
                           char **output, size_t *length);

// 将 value 的前 size 个字节编码为 Bulk String，常用于返回 GET 命中的值。
// 正文可以包含换行和 NUL。例如 "Alice" 编码为 "$5\r\nAlice\r\n"，共 11 字节。
// size 为 0 时允许 value 为 NULL，输出 "$0\r\n\r\n"，表示键存在且值为空字符串。
int kvs_resp_encode_bulk(const char *value, size_t size, char **output, size_t *length);

// 将状态文本编码为 Simple String。text 须以 NUL 结尾，不能包含 CR 或 LF。
// 输出以 '+' 开头，以 CRLF 结束，不带长度头。例如 "OK" 编码为 "+OK\r\n"，共 5 字节。
int kvs_resp_encode_simple(const char *text, char **output, size_t *length);

// 将错误文本编码为 Error。text 须以 NUL 结尾，不能包含 CR 或 LF。
// 使用 '-' 前缀区别于简单状态响应。例如 "ERR key exists" 编码为 "-ERR key exists\r\n"。
// 返回 0 仅表示错误响应编码成功，客户端收到的仍是业务错误。
int kvs_resp_encode_error(const char *text, char **output, size_t *length);

// GET 未命中时使用 Null Bulk String，无需传入正文，固定输出 "$-1\r\n"，共 5 字节。
// 键存在但值为空时应调用 kvs_resp_encode_bulk，输出 "$0\r\n\r\n"。
int kvs_resp_encode_null(char **output, size_t *length);

#endif  // KVS_RESP_H_
