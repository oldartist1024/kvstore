// KVStore RESP2 客户端与端到端测试套件，仅使用 Go 标准库。
package main

import (
	"bufio"
	"bytes"
	"errors"
	"flag"
	"fmt"
	"io"
	"net"
	"os"
	"strconv"
	"strings"
)

const (
	defaultAddr       = "127.0.0.1:28888"
	blogKey           = "blog_post"
	minBlogSizeBytes  = 50 * 1024
	pipelineBatchSize = 10
	crlf              = "\r\n"
	maxBulkSize       = int(^uint(0)>>1) - 2
)

// ReplyType 表示 RESP2 响应的类型前缀字节。
type ReplyType byte

const (
	ReplySimpleString ReplyType = '+'
	ReplyError        ReplyType = '-'
	ReplyBulkString   ReplyType = '$'
)

// Reply 表示一条完整的 RESP2 响应。IsNull 为 true 时代表 $-1\r\n 空响应。
type Reply struct {
	Type   ReplyType
	Value  string
	IsNull bool
}

// Client 封装基于 bufio.Reader 和 bufio.Writer 的 RESP2 协议客户端。
type Client struct {
	conn   net.Conn
	reader *bufio.Reader
	writer *bufio.Writer
}

// Dial 建立到 KVStore 服务端的 TCP 连接并返回客户端实例。
func Dial(addr string) (*Client, error) {
	conn, err := net.Dial("tcp", addr)
	if err != nil {
		return nil, err
	}
	return &Client{
		conn:   conn,
		reader: bufio.NewReader(conn),
		writer: bufio.NewWriter(conn),
	}, nil
}

// NewClient 基于任意读写流构造 RESP2 客户端，便于单元测试复用。
func NewClient(r io.Reader, w io.Writer) *Client {
	return &Client{
		reader: bufio.NewReader(r),
		writer: bufio.NewWriter(w),
	}
}

// Close 关闭底层 TCP 连接。
func (c *Client) Close() error {
	if c.conn == nil {
		return nil
	}
	return c.conn.Close()
}

// EncodeCommand 严格按照 RESP2 协议编码命令参数，使用 UTF-8 字节长度计算。
func EncodeCommand(args ...string) []byte {
	var buf bytes.Buffer
	buf.WriteByte('*')
	buf.WriteString(strconv.Itoa(len(args)))
	buf.WriteString(crlf)
	for i, arg := range args {
		if i == 0 {
			arg = strings.ToUpper(arg)
		}
		buf.WriteByte('$')
		buf.WriteString(strconv.Itoa(len(arg)))
		buf.WriteString(crlf)
		buf.WriteString(arg)
		buf.WriteString(crlf)
	}
	return buf.Bytes()
}

// WriteCommand 将一条编码后的 RESP2 命令写入发送缓冲区，不立即 Flush，用于 Pipeline。
func (c *Client) WriteCommand(args ...string) error {
	if len(args) == 0 {
		return errors.New("empty command")
	}
	_, err := c.writer.Write(EncodeCommand(args...))
	return err
}

// Flush 将缓冲区中的命令一次性写入底层连接。
func (c *Client) Flush() error {
	return c.writer.Flush()
}

// Do 发送单条命令、刷新缓冲区并读取一条响应。
func (c *Client) Do(args ...string) (Reply, error) {
	if err := c.WriteCommand(args...); err != nil {
		return Reply{}, err
	}
	if err := c.Flush(); err != nil {
		return Reply{}, err
	}
	return c.ReadReply()
}

// ReadReply 解析一条 RESP2 响应，支持 Simple String (+)、Error (-) 与 Bulk String ($)。
func (c *Client) ReadReply() (Reply, error) {
	kind, err := c.reader.ReadByte()
	if err != nil {
		return Reply{}, err
	}
	header, err := c.reader.ReadString('\n')
	if err != nil {
		return Reply{}, err
	}
	if !strings.HasSuffix(header, crlf) {
		return Reply{}, errors.New("resp header missing CRLF")
	}
	header = strings.TrimSuffix(header, crlf)

	switch ReplyType(kind) {
	case ReplySimpleString:
		return Reply{Type: ReplySimpleString, Value: header}, nil
	case ReplyError:
		return Reply{Type: ReplyError, Value: header}, nil
	case ReplyBulkString:
		if header == "-1" {
			return Reply{Type: ReplyBulkString, IsNull: true}, nil
		}
		size, parseErr := strconv.Atoi(header)
		if parseErr != nil || size < 0 || size > maxBulkSize {
			return Reply{}, fmt.Errorf("invalid bulk string length %q", header)
		}
		payload := make([]byte, size+len(crlf))
		if _, err := io.ReadFull(c.reader, payload); err != nil {
			return Reply{}, err
		}
		if string(payload[size:]) != crlf {
			return Reply{}, errors.New("bulk string missing trailing CRLF")
		}
		return Reply{
			Type:  ReplyBulkString,
			Value: string(payload[:size]),
		}, nil
	default:
		return Reply{}, fmt.Errorf("unsupported RESP reply type %q", kind)
	}
}

type kvTestCase struct {
	setCmd string
	getCmd string
	delCmd string
	key    string
	value  string
}

// buildBlogPost 构造超过 50KB、包含多行空格、\r\n、Markdown 代码块与中文的确定性博客正文。
func buildBlogPost() string {
	var section strings.Builder
	section.WriteString("# KVStore 持久化与 RESP2 协议实践\r\n")
	section.WriteString("正文包含  连续空格、中文内容、以及 RESP 控制字符 *3 $4 +OK -ERR。\r\n")
	section.WriteString("```go\r\n")
	section.WriteString("func main() {\r\n")
	section.WriteString("    fmt.Println(\"Hello, 零声 KVStore!\")\r\n")
	section.WriteString("}\r\n")
	section.WriteString("```\r\n\r\n")

	unit := section.String()
	var blog strings.Builder
	for i := 0; blog.Len() <= minBlogSizeBytes; i++ {
		fmt.Fprintf(&blog, "## 第 %03d 节：原子快照与管道读写\r\n", i+1)
		blog.WriteString(unit)
	}
	return blog.String()
}

// pipelineTestCases 构造 10 条覆盖数组、哈希与跳表三种引擎的批量测试数据。
func pipelineTestCases() []kvTestCase {
	return []kvTestCase{
		{setCmd: "SET", getCmd: "GET", delCmd: "DEL", key: "pipe:arr:0", value: "array value 0\r\n第二行"},
		{setCmd: "SET", getCmd: "GET", delCmd: "DEL", key: "pipe:arr:1", value: "array value 1  with spaces"},
		{setCmd: "SET", getCmd: "GET", delCmd: "DEL", key: "pipe:arr:2", value: "array *3\r\n$2\r\nok"},
		{setCmd: "HSET", getCmd: "HGET", delCmd: "HDEL", key: "pipe:hash:0", value: "hash 中文值 0"},
		{setCmd: "HSET", getCmd: "HGET", delCmd: "HDEL", key: "pipe:hash:1", value: "hash\r\nmultiline\r\n1"},
		{setCmd: "HSET", getCmd: "HGET", delCmd: "HDEL", key: "pipe:hash:2", value: "hash `code` block 2"},
		{setCmd: "SSET", getCmd: "SGET", delCmd: "SDEL", key: "pipe:skip:0", value: "skip value 0"},
		{setCmd: "SSET", getCmd: "SGET", delCmd: "SDEL", key: "pipe:skip:1", value: "skip value 1\r\n第三行"},
		{setCmd: "SSET", getCmd: "SGET", delCmd: "SDEL", key: "pipe:skip:2", value: "skip +OK -ERR $0"},
		{setCmd: "SSET", getCmd: "SGET", delCmd: "SDEL", key: "pipe:skip:3", value: "skip final value 3"},
	}
}

func expectSimpleOK(reply Reply, label string) error {
	if reply.Type == ReplyError {
		return fmt.Errorf("%s failed with server error: %s", label, reply.Value)
	}
	if reply.Type != ReplySimpleString || reply.Value != "OK" {
		return fmt.Errorf("%s unexpected reply: type=%q value=%q", label, reply.Type, reply.Value)
	}
	return nil
}

func expectBulkEqual(reply Reply, want, label string) error {
	if reply.Type == ReplyError {
		return fmt.Errorf("%s failed with server error: %s", label, reply.Value)
	}
	if reply.Type != ReplyBulkString || reply.IsNull {
		return fmt.Errorf("%s expected non-null bulk string, got type=%q isNull=%v", label, reply.Type, reply.IsNull)
	}
	if reply.Value != want {
		return fmt.Errorf("%s mismatch: got %d bytes, want %d bytes", label, len(reply.Value), len(want))
	}
	return nil
}

// cleanupTestKeys 在写入前清理同名旧测试键，使端到端测试支持重复执行。
func cleanupTestKeys(client *Client, cases []kvTestCase) error {
	if _, err := client.Do("DEL", blogKey); err != nil {
		return fmt.Errorf("cleanup %s: %w", blogKey, err)
	}
	for _, tc := range cases {
		if _, err := client.Do(tc.delCmd, tc.key); err != nil {
			return fmt.Errorf("cleanup %s: %w", tc.key, err)
		}
	}
	return nil
}

func runWriteAndSnapshotTests(client *Client) error {
	blog := buildBlogPost()
	if len(blog) <= minBlogSizeBytes {
		return fmt.Errorf("generated blog size %d <= %d", len(blog), minBlogSizeBytes)
	}
	cases := pipelineTestCases()
	if len(cases) != pipelineBatchSize {
		return fmt.Errorf("pipeline case count %d != %d", len(cases), pipelineBatchSize)
	}

	if err := cleanupTestKeys(client, cases); err != nil {
		return err
	}

	// 1. 长博客与特殊字符读写校验。
	reply, err := client.Do("SET", blogKey, blog)
	if err != nil {
		return fmt.Errorf("SET %s: %w", blogKey, err)
	}
	if err := expectSimpleOK(reply, "SET "+blogKey); err != nil {
		return err
	}
	reply, err = client.Do("GET", blogKey)
	if err != nil {
		return fmt.Errorf("GET %s: %w", blogKey, err)
	}
	if err := expectBulkEqual(reply, blog, "GET "+blogKey); err != nil {
		return err
	}
	fmt.Printf("[PASS] Long blog test (%d bytes verified byte-for-byte)\n", len(blog))

	// 2. Pipeline 批量写入：连续写入缓冲区，最后一次 Flush 并读取全部响应。
	for _, tc := range cases {
		if err := client.WriteCommand(tc.setCmd, tc.key, tc.value); err != nil {
			return fmt.Errorf("pipeline write %s %s: %w", tc.setCmd, tc.key, err)
		}
	}
	if err := client.Flush(); err != nil {
		return fmt.Errorf("pipeline flush: %w", err)
	}
	for i, tc := range cases {
		reply, err := client.ReadReply()
		if err != nil {
			return fmt.Errorf("pipeline read #%d (%s %s): %w", i, tc.setCmd, tc.key, err)
		}
		if err := expectSimpleOK(reply, fmt.Sprintf("pipeline #%d %s %s", i, tc.setCmd, tc.key)); err != nil {
			return err
		}
	}
	fmt.Printf("[PASS] Pipeline batch test (%d commands flushed together, all OK)\n", len(cases))

	// 3. 手动触发快照。
	reply, err = client.Do("SAVE")
	if err != nil {
		return fmt.Errorf("SAVE: %w", err)
	}
	if err := expectSimpleOK(reply, "SAVE"); err != nil {
		return err
	}
	fmt.Println("[PASS] Manual SAVE command returned OK")
	return nil
}

func runVerifyTests(client *Client) error {
	blog := buildBlogPost()
	reply, err := client.Do("GET", blogKey)
	if err != nil {
		return fmt.Errorf("verify GET %s: %w", blogKey, err)
	}
	if err := expectBulkEqual(reply, blog, "verify GET "+blogKey); err != nil {
		return err
	}
	fmt.Printf("[PASS] Verify long blog (%d bytes matched after restart)\n", len(blog))

	cases := pipelineTestCases()
	for _, tc := range cases {
		reply, err := client.Do(tc.getCmd, tc.key)
		if err != nil {
			return fmt.Errorf("verify %s %s: %w", tc.getCmd, tc.key, err)
		}
		if err := expectBulkEqual(reply, tc.value, "verify "+tc.getCmd+" "+tc.key); err != nil {
			return err
		}
	}
	fmt.Printf("[PASS] Verify pipeline keys (%d keys matched after restart)\n", len(cases))
	return nil
}

func main() {
	addr := flag.String("addr", defaultAddr, "KVStore server address")
	verify := flag.Bool("verify", false, "Verify persisted blog and pipeline keys without writing")
	flag.Parse()

	client, err := Dial(*addr)
	if err != nil {
		fmt.Fprintf(os.Stderr, "connect %s failed: %v\n", *addr, err)
		os.Exit(1)
	}
	defer client.Close()

	if *verify {
		err = runVerifyTests(client)
	} else {
		err = runWriteAndSnapshotTests(client)
	}
	if err != nil {
		fmt.Fprintf(os.Stderr, "test failed: %v\n", err)
		os.Exit(1)
	}
}
