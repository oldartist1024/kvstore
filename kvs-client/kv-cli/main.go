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
	defaultHost = "127.0.0.1"
	defaultPort = 28888
)

var knownCommands = map[string]struct{}{
	"SET": {}, "GET": {}, "DEL": {}, "MOD": {}, "EXIST": {},
	"RSET": {}, "RGET": {}, "RDEL": {}, "RMOD": {}, "REXIST": {},
	"HSET": {}, "HGET": {}, "HDEL": {}, "HMOD": {}, "HEXIST": {},
	"SSET": {}, "SGET": {}, "SMOD": {}, "SDEL": {}, "SEXIST": {},
	"SAVE": {}, "PING": {}, "QUIT": {}, "EXIT": {},
}

// cliOptions 保存解析后的命令行连接目标、运行模式与待执行命令参数。
type cliOptions struct {
	host string
	port int
	pipe bool
	useX bool
	args []string
}

func isKnownKVCommand(token string) bool {
	_, ok := knownCommands[strings.ToUpper(token)]
	return ok
}

func parsePort(raw string) (int, bool) {
	port, err := strconv.Atoi(raw)
	if err != nil || port < 1 || port > 65535 {
		return 0, false
	}
	return port, true
}

func printUsage(prog string) {
	fmt.Fprintf(os.Stderr, "用法:\n")
	fmt.Fprintf(os.Stderr, "  %s <ip> <port> [命令 [参数...]]\n", prog)
	fmt.Fprintf(os.Stderr, "  %s <ip>:<port> [命令 [参数...]]\n", prog)
	fmt.Fprintf(os.Stderr, "  %s [-h ip] [-p port] [-pipe | -x] [命令 [参数...]]\n\n", prog)
	fmt.Fprintf(os.Stderr, "参数说明:\n")
	fmt.Fprintf(os.Stderr, "  -h string\n    \t服务端地址 (default %q)\n", defaultHost)
	fmt.Fprintf(os.Stderr, "  -p int\n    \t服务端端口 (default %d)\n", defaultPort)
	fmt.Fprintf(os.Stderr, "  -pipe\n    \t从 stdin 读取多行命令并流水线发送\n")
	fmt.Fprintf(os.Stderr, "  -x\n    \t将 stdin 原文作为最后一个参数\n")
}

// parseOptions 解析命令行参数，同时兼容传统 `-h/-p` 与直观的位置参数 `<ip> <port>`。
func parseOptions(rawArgs []string, prog string) (cliOptions, error) {
	opts := cliOptions{
		host: defaultHost,
		port: defaultPort,
	}

	fs := flag.NewFlagSet(prog, flag.ContinueOnError)
	fs.SetOutput(io.Discard)
	fs.StringVar(&opts.host, "h", defaultHost, "服务端地址")
	fs.IntVar(&opts.port, "p", defaultPort, "服务端端口")
	fs.BoolVar(&opts.pipe, "pipe", false, "从 stdin 读取多行命令并流水线发送")
	fs.BoolVar(&opts.useX, "x", false, "将 stdin 原文作为最后一个参数")

	if err := fs.Parse(rawArgs); err != nil {
		return opts, err
	}
	if opts.port < 1 || opts.port > 65535 {
		return opts, fmt.Errorf("无效端口号: %d", opts.port)
	}

	rest := fs.Args()

	// 支持 `<ip> <port> ...` 或 `<ip>:<port> ...` 位置参数，且不破坏直接传 `<CMD> ...` 的用法。
	if len(rest) >= 1 && strings.Contains(rest[0], ":") {
		if h, pStr, err := net.SplitHostPort(rest[0]); err == nil && h != "" {
			if p, ok := parsePort(pStr); ok {
				opts.host = h
				opts.port = p
				rest = rest[1:]
			}
		}
	} else if len(rest) >= 2 && !isKnownKVCommand(rest[0]) {
		if p, ok := parsePort(rest[1]); ok {
			opts.host = rest[0]
			opts.port = p
			rest = rest[2:]
		}
	}

	// 允许把 -pipe / -x / -h / -p 写在 `<ip> <port>` 之后，例如 `./build/kv-cli 127.0.0.1 28888 -pipe`。
	for len(rest) > 0 && strings.HasPrefix(rest[0], "-") {
		if rest[0] == "--" {
			rest = rest[1:]
			break
		}
		tailFs := flag.NewFlagSet(prog, flag.ContinueOnError)
		tailFs.SetOutput(io.Discard)
		tailFs.StringVar(&opts.host, "h", opts.host, "服务端地址")
		tailFs.IntVar(&opts.port, "p", opts.port, "服务端端口")
		tailFs.BoolVar(&opts.pipe, "pipe", opts.pipe, "从 stdin 读取多行命令并流水线发送")
		tailFs.BoolVar(&opts.useX, "x", opts.useX, "将 stdin 原文作为最后一个参数")
		if err := tailFs.Parse(rest); err != nil {
			return opts, err
		}
		rest = tailFs.Args()
		break
	}

	opts.args = rest
	if opts.pipe && opts.useX {
		return opts, errors.New("-x 须指定命令，且不能与 -pipe 同用")
	}
	if opts.pipe && len(opts.args) > 0 {
		return opts, errors.New("-pipe 从 stdin 读取命令，不接受位置参数")
	}
	if opts.useX && len(opts.args) == 0 {
		return opts, errors.New("-x 须指定命令，且不能与 -pipe 同用")
	}
	return opts, nil
}

// splitCommand 按空白拆分交互式输入行，支持双引号/单引号包裹和常见转义字符。
func splitCommand(line string) ([]string, error) {
	var args []string
	var cur strings.Builder
	inToken := false
	var quote byte

	for i := 0; i < len(line); i++ {
		ch := line[i]
		if quote != 0 {
			if ch == '\\' && quote == '"' && i+1 < len(line) {
				i++
				switch line[i] {
				case 'n':
					cur.WriteByte('\n')
				case 'r':
					cur.WriteByte('\r')
				case 't':
					cur.WriteByte('\t')
				default:
					cur.WriteByte(line[i])
				}
				continue
			}
			if ch == quote {
				quote = 0
				continue
			}
			cur.WriteByte(ch)
			continue
		}

		switch ch {
		case ' ', '\t', '\r', '\n':
			if inToken {
				args = append(args, cur.String())
				cur.Reset()
				inToken = false
			}
		case '"', '\'':
			quote = ch
			inToken = true
		case '\\':
			if i+1 < len(line) {
				i++
				cur.WriteByte(line[i])
				inToken = true
			} else {
				cur.WriteByte(ch)
				inToken = true
			}
		default:
			cur.WriteByte(ch)
			inToken = true
		}
	}

	if quote != 0 {
		return nil, errors.New("引号未闭合")
	}
	if inToken {
		args = append(args, cur.String())
	}
	return args, nil
}

// encodeCommand 按标准 RESP2 数组格式编码一条命令。
func encodeCommand(args []string) []byte {
	var buf bytes.Buffer
	buf.WriteByte('*')
	buf.WriteString(strconv.Itoa(len(args)))
	buf.WriteString("\r\n")
	for _, arg := range args {
		buf.WriteByte('$')
		buf.WriteString(strconv.Itoa(len(arg)))
		buf.WriteString("\r\n")
		buf.WriteString(arg)
		buf.WriteString("\r\n")
	}
	return buf.Bytes()
}

func readLineCRLF(r *bufio.Reader) (string, error) {
	line, err := r.ReadString('\n')
	if err != nil {
		return "", err
	}
	if !strings.HasSuffix(line, "\r\n") {
		return "", errors.New("响应头缺少 CRLF")
	}
	return line[:len(line)-2], nil
}

// readResponse 读取一条完整的 RESP2 响应并格式化为终端展示文本。
func readResponse(r *bufio.Reader) (string, error) {
	header, err := readLineCRLF(r)
	if err != nil {
		return "", err
	}
	if len(header) == 0 {
		return "", errors.New("空响应头")
	}

	prefix := header[0]
	payload := header[1:]

	switch prefix {
	case '+':
		return payload, nil
	case '-':
		return "(error) " + payload, nil
	case ':':
		return "(integer) " + payload, nil
	case '$':
		n, err := strconv.Atoi(payload)
		if err != nil {
			return "", fmt.Errorf("无效 Bulk 长度 %q: %w", payload, err)
		}
		if n < 0 {
			return "(nil)", nil
		}
		buf := make([]byte, n+2)
		if _, err := io.ReadFull(r, buf); err != nil {
			return "", err
		}
		if buf[n] != '\r' || buf[n+1] != '\n' {
			return "", errors.New("Bulk 响应缺少结尾 CRLF")
		}
		return string(buf[:n]), nil
	case '*':
		count, err := strconv.Atoi(payload)
		if err != nil {
			return "", fmt.Errorf("无效数组长度 %q: %w", payload, err)
		}
		if count < 0 {
			return "(nil)", nil
		}
		if count == 0 {
			return "(empty array)", nil
		}
		var out strings.Builder
		for i := 0; i < count; i++ {
			item, err := readResponse(r)
			if err != nil {
				return "", err
			}
			if i > 0 {
				out.WriteByte('\n')
			}
			fmt.Fprintf(&out, "%d) %s", i+1, item)
		}
		return out.String(), nil
	default:
		return "", fmt.Errorf("未知 RESP 类型前缀: %q", prefix)
	}
}

func sendCommand(w *bufio.Writer, r *bufio.Reader, args []string) (string, error) {
	if _, err := w.Write(encodeCommand(args)); err != nil {
		return "", err
	}
	if err := w.Flush(); err != nil {
		return "", err
	}
	return readResponse(r)
}

func runPipeMode(w *bufio.Writer, r *bufio.Reader) error {
	scanner := bufio.NewScanner(os.Stdin)
	// 放宽单行上限以支持大文本管道批量写入。
	scanner.Buffer(make([]byte, 64*1024), 16*1024*1024)

	pending := 0
	for scanner.Scan() {
		line := strings.TrimSpace(scanner.Text())
		if line == "" {
			continue
		}
		args, err := splitCommand(line)
		if err != nil {
			return err
		}
		if len(args) == 0 {
			continue
		}
		if _, err := w.Write(encodeCommand(args)); err != nil {
			return err
		}
		pending++
	}
	if err := scanner.Err(); err != nil {
		return err
	}
	if pending == 0 {
		return nil
	}
	if err := w.Flush(); err != nil {
		return err
	}
	for i := 0; i < pending; i++ {
		resp, err := readResponse(r)
		if err != nil {
			return err
		}
		fmt.Println(resp)
	}
	return nil
}

func runInteractiveMode(w *bufio.Writer, r *bufio.Reader, addr string) error {
	scanner := bufio.NewScanner(os.Stdin)
	scanner.Buffer(make([]byte, 64*1024), 16*1024*1024)
	isTTY := false
	if fi, err := os.Stdin.Stat(); err == nil {
		isTTY = (fi.Mode() & os.ModeCharDevice) != 0
	}

	for {
		if isTTY {
			fmt.Printf("%s> ", addr)
		}
		if !scanner.Scan() {
			if isTTY {
				fmt.Println()
			}
			return scanner.Err()
		}
		line := strings.TrimSpace(scanner.Text())
		if line == "" {
			continue
		}
		lower := strings.ToLower(line)
		if lower == "quit" || lower == "exit" {
			return nil
		}
		args, err := splitCommand(line)
		if err != nil {
			fmt.Fprintf(os.Stderr, "语法错误: %v\n", err)
			continue
		}
		if len(args) == 0 {
			continue
		}
		resp, err := sendCommand(w, r, args)
		if err != nil {
			return err
		}
		fmt.Println(resp)
	}
}

func runClient(opts cliOptions) error {
	addr := net.JoinHostPort(opts.host, strconv.Itoa(opts.port))
	conn, err := net.Dial("tcp", addr)
	if err != nil {
		return err
	}
	defer conn.Close()

	w := bufio.NewWriter(conn)
	r := bufio.NewReader(conn)

	if opts.pipe {
		return runPipeMode(w, r)
	}
	if opts.useX {
		raw, err := io.ReadAll(os.Stdin)
		if err != nil {
			return err
		}
		args := append(append([]string(nil), opts.args...), string(raw))
		resp, err := sendCommand(w, r, args)
		if err != nil {
			return err
		}
		fmt.Println(resp)
		return nil
	}
	if len(opts.args) > 0 {
		resp, err := sendCommand(w, r, opts.args)
		if err != nil {
			return err
		}
		fmt.Println(resp)
		return nil
	}
	return runInteractiveMode(w, r, addr)
}

func main() {
	opts, err := parseOptions(os.Args[1:], os.Args[0])
	if err != nil {
		if errors.Is(err, flag.ErrHelp) {
			printUsage(os.Args[0])
			return
		}
		fmt.Fprintf(os.Stderr, "参数错误: %v\n", err)
		printUsage(os.Args[0])
		os.Exit(2)
	}

	if err := runClient(opts); err != nil {
		fmt.Fprintf(os.Stderr, "执行失败: %v\n", err)
		os.Exit(1)
	}
}
