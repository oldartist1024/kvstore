#ifndef KVS_LOG_PARSE_H
#define KVS_LOG_PARSE_H

#include <stdio.h>

enum kvs_log_result {
    KVS_LOG_OK,
    KVS_LOG_INCOMPLETE,
    KVS_LOG_ERROR,
};

// 处理一条已通过字段结构检查的记录。字段只在调用期间借用，缺少 value 时传 NULL。
// 命令及其参数约束由 handler 检查。
// 返回 NULL 表示成功。失败时返回在回调结束后仍可读取的错误说明。
typedef const char *(*kvs_log_record_handler)(const char *command, char *key,
                                              char *value, void *context);

// 从 input 的当前位置逐条解析 RESP2 日志。成功后打印记录序号和字段长度，
// handler 为 NULL 时只解析和打印。context 原样传给 handler。
// path 用于诊断。调用方负责关闭 input。格式错误或回调失败返回 KVS_LOG_ERROR；末尾半条记录返回 KVS_LOG_INCOMPLETE。
enum kvs_log_result kvs_log_parse(FILE *input, const char *path,
                                  kvs_log_record_handler handler, void *context);

// 从 fd 的当前位置读取并调用 kvs_log_parse()，读取会推进共享的文件偏移。
// 函数关闭自己创建的读取流，原 fd 仍由调用方持有。
enum kvs_log_result kvs_log_read_fd(int fd, const char *path,
                                    kvs_log_record_handler handler, void *context);

#endif
