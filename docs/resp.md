# RESP 编解码

[源码导读](../README.md#源码导读) · [下一篇：命令与存储](storage.md)

[接口约定](../kvs_resp.h) · [实现](../kvs_resp.c) · [调用方](../server/session.c)

## 一个请求如何拆成三个字段

`HSET city Hangzhou` 在 TCP 中占 38 字节。下图每行末尾的 `\r\n` 表示两个字节，排版换行不参与传输。

```text
*3\r\n                 共 3 个字段，包含命令名
$4\r\nHSET\r\n         args[0] → HSET
$4\r\ncity\r\n         args[1] → city
$8\r\nHangzhou\r\n     args[2] → Hangzhou
```

1. `parse_header` 从当前位置读前缀、十进制数字和 CRLF。校验成功才更新位置和数字。读完 `*3` 后位置指向第一个 `$`，读完 `$4` 后指向正文。
2. `kvs_resp_parse_command` 先检查字段数在 1 到 `capacity` 之间，再按每个长度头定位正文，检查正文后的 CRLF。正文里即使有换行也按字节数读取。
3. 成功返回 `KVS_RESP_OK`，`count=3`，`consumed=38`。`args` 中的地址借用输入缓冲，调用方移动缓冲前要用完这些字段。

若只收到前 37 字节，最后一个 LF 还没到，返回 `KVS_RESP_INCOMPLETE`，保留整帧。若末字节是 X，返回 `KVS_RESP_ERROR`。两种情况下 `count` 和 `consumed` 都为 0。若后面紧跟下一条命令，从 `input + consumed` 继续解析。

## 五个编码函数怎么选

| 函数 | 输入 | 输出示例 |
|---|---|---|
| `kvs_resp_encode_command` | 字段数组和数量 | 上面的完整请求，也用于日志记录 |
| `kvs_resp_encode_bulk` | 正文和字节数 | `$8\r\nHangzhou\r\n` |
| `kvs_resp_encode_simple` | 单行状态文本 | `+OK\r\n` |
| `kvs_resp_encode_error` | 单行错误文本 | `-ERR key already exists\r\n` |
| `kvs_resp_encode_null` | 无正文 | `$-1\r\n`，键不存在 |

键存在且值为空时编码为 `$0\r\n\r\n`。五个函数都通过 `output` 和 `length` 返回独立缓冲区和有效字节数。成功返回 0，用完调用 `free`。失败返回 -1，输出为 NULL 和 0。
