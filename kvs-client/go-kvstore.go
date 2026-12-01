// KVStore RESP2 客户端。交互输入支持引号和转义；-x 从 stdin 读取最后一个参数，
// -pipe 将多行命令编码后一起发送。客户端只使用 Go 标准库。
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

// splitCommand 将终端输入变成参数；引号只用于分组，不会作为正文发给服务端。
// 双引号和未加引号的内容支持 \n、\r、\t、\\、\"、\'、\xHH。
// 单引号中只转义单引号和反斜杠。返回错误时不发送半条命令。
func splitCommand(line string) ([]string, error) {
	var args []string
	var token strings.Builder
	var quote byte
	started := false
	for i := 0; i < len(line); i++ {
		ch := line[i]
		if ch == '\\' {
			if i+1 == len(line) {
				return nil, errors.New("末尾的反斜杠缺少转义字符")
			}
			next := line[i+1]
			if quote == '\'' && next != '\'' && next != '\\' {
				token.WriteByte(ch)
				started = true
				continue
			}
			i++
			switch next {
			case 'n':
				token.WriteByte('\n')
			case 'r':
				token.WriteByte('\r')
			case 't':
				token.WriteByte('\t')
			case '\\', '\'', '"', ' ':
				token.WriteByte(next)
			case 'x':
				if i+2 >= len(line) {
					return nil, errors.New("\\x 后需要两个十六进制数字")
				}
				value, err := strconv.ParseUint(line[i+1:i+3], 16, 8)
				if err != nil {
					return nil, errors.New("无效的 \\xHH 转义")
				}
				token.WriteByte(byte(value))
				i += 2
			default:
				return nil, fmt.Errorf("不支持的转义 \\%c", next)
			}
			started = true
			continue
		}
		if quote != 0 {
			if ch == quote {
				quote = 0
			} else {
				token.WriteByte(ch)
			}
		} else if ch == '"' || ch == '\'' {
			quote = ch
			started = true
		} else if ch == ' ' || ch == '\t' {
			if started {
				args = append(args, token.String())
				token.Reset()
				started = false
			}
		} else {
			token.WriteByte(ch)
			started = true
		}
	}
	if quote != 0 {
		return nil, errors.New("引号未闭合")
	}
	if started {
		args = append(args, token.String())
	}
	return args, nil
}

// encodeCommand 按 UTF-8 字节数编码参数，正文里的 CR/LF 和协议符号原样保留。
// Go string 可以保存任意字节，但本阶段服务端引擎明确拒绝嵌入 NUL。
func encodeCommand(args []string) []byte {
	var output bytes.Buffer
	fmt.Fprintf(&output, "*%d\r\n", len(args))
	for i, arg := range args {
		if i == 0 {
			arg = strings.ToUpper(arg)
		}
		fmt.Fprintf(&output, "$%d\r\n", len(arg))
		output.WriteString(arg)
		output.WriteString("\r\n")
	}
	return output.Bytes()
}

// readResponse 读取并展示一条完整响应，保留连接里后续响应供下一次调用。
// bulk 正文严格按长度读取，不能用 ReadString('\n') 读取正文或假设一次 Read 就够。
// 服务端 -ERR 作为业务结果展示；网络中断或协议损坏才返回 error。
func readResponse(input *bufio.Reader, output io.Writer) error {
	kind, err := input.ReadByte()
	if err != nil {
		return err
	}
	header, err := input.ReadString('\n')
	if err != nil {
		return err
	}
	if !strings.HasSuffix(header, "\r\n") {
		return errors.New("响应头缺少 CRLF")
	}
	header = strings.TrimSuffix(header, "\r\n")
	switch kind {
	case '+':
		_, err = fmt.Fprintln(output, header)
	case '-':
		_, err = fmt.Fprintln(output, "(error)", header)
	case '$':
		if header == "-1" {
			_, err = fmt.Fprintln(output, "(nil)")
			return err
		}
		size, parseErr := strconv.Atoi(header)
		if parseErr != nil || size < 0 || size > int(^uint(0)>>1)-2 {
			return errors.New("无效的 bulk string 长度")
		}
		body := make([]byte, size+2)
		if _, err := io.ReadFull(input, body); err != nil {
			return err
		}
		if string(body[size:]) != "\r\n" {
			return errors.New("bulk string 缺少结尾 CRLF")
		}
		_, err = fmt.Fprintln(output, string(body[:size]))
	default:
		return fmt.Errorf("本客户端不支持响应类型 %q", kind)
	}
	return err
}

// sendCommand 完整发送一条已编码的请求。io.Copy 处理短写，避免长博客只发出前一部分。
func sendCommand(conn net.Conn, request []byte) error {
	_, err := io.Copy(conn, bytes.NewReader(request))
	return err
}

// runClient 管理一条持续连接。单次命令、交互模式和流水线共用同一编解码逻辑。
// -pipe 先检查全部输入，再集中发送并依次读取响应；它不提供事务或原子性。
func runClient(address string, args []string, fromStdin, pipeline bool) error {
	if fromStdin && (pipeline || len(args) == 0) {
		return errors.New("-x 须指定命令，且不能与 -pipe 同用")
	}
	if pipeline && len(args) != 0 {
		return errors.New("-pipe 从 stdin 读取命令，不接受位置参数")
	}
	conn, err := net.Dial("tcp", address)
	if err != nil {
		return err
	}
	defer conn.Close()
	responses := bufio.NewReader(conn)
	if len(args) > 0 {
		if fromStdin {
			body, err := io.ReadAll(os.Stdin)
			if err != nil {
				return err
			}
			args = append(args, string(body))
		}
		if err := sendCommand(conn, encodeCommand(args)); err != nil {
			return err
		}
		return readResponse(responses, os.Stdout)
	}

	info, err := os.Stdin.Stat()
	if err != nil {
		return err
	}
	interactive := !pipeline && info.Mode()&os.ModeCharDevice != 0
	input := bufio.NewReader(os.Stdin) // ReadString 可扩展，不受 Scanner 默认行长限制。
	var batch bytes.Buffer
	commandCount := 0
	for {
		if interactive {
			fmt.Printf("%s> ", address)
		}
		line, readErr := input.ReadString('\n')
		if readErr != nil && readErr != io.EOF {
			return readErr
		}
		line = strings.TrimSuffix(strings.TrimSuffix(line, "\n"), "\r")
		if interactive && (strings.EqualFold(line, "quit") || strings.EqualFold(line, "exit")) {
			return nil
		}
		fields, parseErr := splitCommand(line)
		if parseErr != nil {
			if !interactive {
				return parseErr
			}
			fmt.Fprintln(os.Stderr, parseErr)
		} else if len(fields) > 0 {
			request := encodeCommand(fields)
			if pipeline {
				batch.Write(request)
				commandCount++
			} else {
				if err := sendCommand(conn, request); err != nil {
					return err
				}
				if err := readResponse(responses, os.Stdout); err != nil {
					return err
				}
			}
		}
		if readErr == io.EOF {
			break
		}
	}
	if pipeline && commandCount > 0 {
		// 发送和读取并行推进，避免很大的批次让双方都阻塞在写 socket 上。
		sent := make(chan error, 1)
		go func() { sent <- sendCommand(conn, batch.Bytes()) }()
		for i := 0; i < commandCount; i++ {
			if err := readResponse(responses, os.Stdout); err != nil {
				return err
			}
		}
		return <-sent
	}
	return nil
}

// main 解析连接选项后运行客户端。没有位置参数时显示交互提示符，exit/quit 退出。
// 例：./build/kv-cli -x SSET blog:1 < article.md；多行命令用 -pipe < commands.txt。
func main() {
	host := flag.String("h", "127.0.0.1", "服务端地址")
	port := flag.Int("p", 28888, "服务端端口")
	fromStdin := flag.Bool("x", false, "将 stdin 原文作为最后一个参数")
	pipeline := flag.Bool("pipe", false, "从 stdin 读取多行命令并流水线发送")
	flag.Parse()
	address := net.JoinHostPort(*host, strconv.Itoa(*port))
	if err := runClient(address, flag.Args(), *fromStdin, *pipeline); err != nil {
		fmt.Fprintln(os.Stderr, "kv-cli:", err)
		os.Exit(1)
	}
}
