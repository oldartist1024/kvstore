package main

import (
	"bufio"
	"bytes"
	"strconv"
	"strings"
	"testing"
)

func TestEncodeCommand(t *testing.T) {
	got := string(EncodeCommand("sset", "a b", "中\r\n"))
	want := "*3\r\n$4\r\nSSET\r\n$3\r\na b\r\n$5\r\n中\r\n\r\n"
	if got != want {
		t.Fatalf("EncodeCommand() = %q, want %q", got, want)
	}

	saveWire := string(EncodeCommand("save"))
	if saveWire != "*1\r\n$4\r\nSAVE\r\n" {
		t.Fatalf("EncodeCommand(save) = %q", saveWire)
	}
}

func TestReadReply(t *testing.T) {
	blog := buildBlogPost()
	if len(blog) <= minBlogSizeBytes {
		t.Fatalf("blog size %d <= %d", len(blog), minBlogSizeBytes)
	}

	var wire bytes.Buffer
	wire.WriteString("+OK\r\n-ERR key already exists\r\n$-1\r\n$0\r\n\r\n")
	wire.WriteString("$" + strconv.Itoa(len(blog)) + "\r\n" + blog + "\r\n")

	client := &Client{
		reader: bufio.NewReaderSize(&wire, 16),
		writer: bufio.NewWriter(&bytes.Buffer{}),
	}

	r1, err := client.ReadReply()
	if err != nil || r1.Type != ReplySimpleString || r1.Value != "OK" {
		t.Fatalf("reply 1 = %+v, err=%v", r1, err)
	}
	r2, err := client.ReadReply()
	if err != nil || r2.Type != ReplyError || r2.Value != "ERR key already exists" {
		t.Fatalf("reply 2 = %+v, err=%v", r2, err)
	}
	r3, err := client.ReadReply()
	if err != nil || r3.Type != ReplyBulkString || !r3.IsNull {
		t.Fatalf("reply 3 = %+v, err=%v", r3, err)
	}
	r4, err := client.ReadReply()
	if err != nil || r4.Type != ReplyBulkString || r4.IsNull || r4.Value != "" {
		t.Fatalf("reply 4 = %+v, err=%v", r4, err)
	}
	r5, err := client.ReadReply()
	if err != nil || r5.Type != ReplyBulkString || r5.IsNull || r5.Value != blog {
		t.Fatalf("reply 5 mismatch: err=%v len=%d want=%d", err, len(r5.Value), len(blog))
	}

	for _, bad := range []string{"+OK\n", "$-2\r\n", "$4\r\nab", "$1\r\naXX", ":1\r\n"} {
		badClient := NewClient(strings.NewReader(bad), &bytes.Buffer{})
		if _, err := badClient.ReadReply(); err == nil {
			t.Fatalf("expected error for malformed reply %q", bad)
		}
	}
}
