# Go 客户端

[源码导读](../README.md#源码导读)

[客户端源码](../kvs-client/kv-cli/main.go) · [服务端协议](resp.md)

## 从一行输入到一次收发

```text
交互输入 → splitCommand → sendCommand → encodeCommand → Write → Flush
                             ↑                                   ↓
单条命令参数 ─────────────────┘                            readResponse
```

`runClient` 选择输入方式。交互输入需要分词，单条命令已有参数数组。`sendCommand` 将各参数按字节长度编码，刷新写缓冲，再读取一条响应。

## 为什么读取响应时需要两种读法

| 服务端返回 | 客户端怎样读 |
|---|---|
| `+` 或 `-` | 读取到 CRLF，取得状态或错误文本 |
| `:` | 将整数响应标为 `(integer)` |
| `$` | 先读长度，再用 `io.ReadFull` 读正文和末尾两个字节，检查 CRLF |
| `*` | 读取元素数量，递归调用 `readResponse` 解析各项 |

以 `HGET city` 为例，返回 `$8` 时还需读取 10 字节，其中 8 字节是 `Hangzhou`。返回 `$0` 时仍需读取结尾的 CRLF。返回 `$-1` 时没有正文，客户端显示 `(nil)`。
