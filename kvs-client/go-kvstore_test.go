package main

import (
	"bufio"
	"bytes"
	"reflect"
	"strconv"
	"strings"
	"testing"
)

// TestSplitCommand 验证终端引用、空参数和转义，确保输入不会按正文中的空格误拆。
func TestSplitCommand(t *testing.T) {
	cases := []struct {
		line string
		want []string
	}{
		{`SSET "blog 1" "第一行\n第二行\r\n$*+"`, []string{"SSET", "blog 1", "第一行\n第二行\r\n$*+"}},
		{`SSET '' ""`, []string{"SSET", "", ""}},
		{`SSET a 'hello\nworld'`, []string{"SSET", "a", `hello\nworld`}},
		{`SSET a "quote\"slash\\tab\t\x21"`, []string{"SSET", "a", "quote\"slash\\tab\t!"}},
		{`SGET hello\ world`, []string{"SGET", "hello world"}},
		{"  \t ", nil},
	}
	for _, tc := range cases {
		got, err := splitCommand(tc.line)
		if err != nil || !reflect.DeepEqual(got, tc.want) {
			t.Fatalf("splitCommand(%q) = %#v, %v; want %#v", tc.line, got, err, tc.want)
		}
	}
	for _, line := range []string{`SSET a "open`, `SSET a \`, `SSET a \x0`, `SSET a \xZZ`} {
		if _, err := splitCommand(line); err == nil {
			t.Fatalf("expected error for %q", line)
		}
	}
}

// TestEncodeCommand 用固定线格式检查中文按字节计数，大小写只调整命令名。
func TestEncodeCommand(t *testing.T) {
	got := string(encodeCommand([]string{"sset", "a b", "中\n"}))
	want := "*3\r\n$4\r\nSSET\r\n$3\r\na b\r\n$4\r\n中\n\r\n"
	if got != want {
		t.Fatalf("got %q, want %q", got, want)
	}
}

// TestReadResponse 验证同一连接的连续响应和跨缓冲区长正文，缺失值与空值分开显示。
func TestReadResponse(t *testing.T) {
	body := strings.Repeat("博客\r\n$*", 20000)
	wire := "+OK\r\n-ERR duplicate\r\n$-1\r\n$0\r\n\r\n"
	wire += "$" + strconv.Itoa(len(body)) + "\r\n" + body + "\r\n"
	reader := bufio.NewReaderSize(strings.NewReader(wire), 16)
	var out bytes.Buffer
	for i := 0; i < 5; i++ {
		if err := readResponse(reader, &out); err != nil {
			t.Fatal(err)
		}
	}
	if out.String() != "OK\n(error) ERR duplicate\n(nil)\n\n"+body+"\n" {
		t.Fatal("response content changed")
	}
	for _, invalid := range []string{"+OK\n", "$-2\r\n", "$4\r\nab", "$1\r\naXX"} {
		if err := readResponse(bufio.NewReader(strings.NewReader(invalid)), &out); err == nil {
			t.Fatalf("expected response error for %q", invalid)
		}
	}
}
