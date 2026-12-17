#pragma once

#include <stddef.h>

// 一条命令的字段总数上限，包含命令名。
#define KVS_MAX_TOKENS 128

// 执行已分帧且以 NUL 结尾的 RESP 参数，支持四个已启用引擎的命令。
// tokens 仅在调用期间借用。成功返回 0，response 由调用方 free，length 是字节数；
// 参数错误和引擎冲突也编码为 RESP 响应。编码分配失败返回 -1。
int kvs_resp_protocol(char **tokens, size_t count, char **response, size_t *length);
