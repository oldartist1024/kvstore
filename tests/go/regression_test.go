package main

import (
	"bytes"
	"context"
	"io"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"testing"
	"time"
)

// 默认使用仓库 build 目录。独立构建时由 CTest 传入实际路径。
func binaryPath(name string) string {
	dir := os.Getenv("KVS_BUILD_DIR")
	if dir == "" {
		dir = "../../build"
	}
	return filepath.Join(dir, name)
}

// 向系统申请临时端口，服务端启动前释放监听器。
func freePort(t *testing.T) int {
	t.Helper()
	ln, err := net.Listen("tcp4", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	defer ln.Close()
	return ln.Addr().(*net.TCPAddr).Port
}

func TestCommandRegression(t *testing.T) {
	root := t.TempDir()
	port := strconv.Itoa(freePort(t))
	startKVStore(t, binaryPath("kvstore"), filepath.Join(root, "server.log"),
		"--port", port, "--data-dir", root)
	addr := "127.0.0.1:" + port
	waitTCPReady(t, addr, 3*time.Second)

	ctx, cancel := context.WithTimeout(context.Background(), 12*time.Second)
	defer cancel()
	cmd := exec.CommandContext(ctx, binaryPath("testcase"), "127.0.0.1", port, "7")
	if output, err := cmd.CombinedOutput(); err != nil {
		t.Fatalf("command regression: %v\n%s", err, output)
	}

	// 分两次发送第一帧，再把第二帧拼到其尾部，检查响应顺序。
	conn, err := net.DialTimeout("tcp", addr, time.Second)
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	conn.SetDeadline(time.Now().Add(3 * time.Second))
	set := EncodeCommand("SET", "fragment", "a b")
	if _, err := conn.Write(set[:len(set)-1]); err != nil {
		t.Fatal(err)
	}
	if _, err := conn.Write(append(set[len(set)-1:], EncodeCommand("GET", "fragment")...)); err != nil {
		t.Fatal(err)
	}
	client := NewClient(conn, conn)
	reply, err := client.ReadReply()
	if err != nil || reply.Type != ReplySimpleString || reply.Value != "OK" {
		t.Fatalf("SET: %+v %v", reply, err)
	}
	bulk, err := client.ReadReply()
	if err != nil || bulk.Type != ReplyBulkString || bulk.Value != "a b" {
		t.Fatalf("GET: %+v %v", bulk, err)
	}
}

// 用可控的上游断开连接，核对从节点重连时报告的序号及随后应用的增量。
func TestReplicaReconnect(t *testing.T) {
	root := t.TempDir()
	upstream, err := net.ListenTCP("tcp4", &net.TCPAddr{IP: net.IPv4(127, 0, 0, 1)})
	if err != nil {
		t.Fatal(err)
	}
	defer upstream.Close()
	port := strconv.Itoa(freePort(t))
	startKVStore(t, binaryPath("kvstore"), filepath.Join(root, "replica.log"),
		"--port", port, "--data-dir", root, "--replicaof", "127.0.0.1", strconv.Itoa(upstream.Addr().(*net.TCPAddr).Port))

	exchange := func(last, ack string, frame []byte) {
		t.Helper()
		deadline := time.Now().Add(5 * time.Second)
		upstream.SetDeadline(deadline)
		conn, err := upstream.Accept()
		if err != nil {
			t.Fatal(err)
		}
		defer conn.Close()
		conn.SetDeadline(deadline)
		expect := func(cmd, seq string) {
			t.Helper()
			want := EncodeCommand(cmd, seq)
			got := make([]byte, len(want))
			if _, err := io.ReadFull(conn, got); err != nil || !bytes.Equal(got, want) {
				t.Fatalf("expected %q, got %q (%v)", want, got, err)
			}
		}
		expect("SYNC", last)
		if _, err := conn.Write(frame); err != nil {
			t.Fatal(err)
		}
		if ack == "" {
			var reply [1]byte
			if n, err := conn.Read(reply[:]); n != 0 || err != io.EOF {
				t.Fatalf("expected disconnect without ACK, got %d bytes (%v)", n, err)
			}
			return
		}
		expect("REPLACK", ack)
	}
	exchange("0", "2", EncodeCommand("FULLSYNC", "1", string(EncodeCommand("HSET", "resume", "old"))))
	// 重复插入使第二条记录失败。旧快照、在线键和重连序号都必须保留。
	duplicate := string(EncodeCommand("HSET", "other", "bad"))
	exchange("1", "", EncodeCommand("FULLSYNC", "9", duplicate+duplicate))
	snapshot, err := os.ReadFile(filepath.Join(root, "snapshot.log"))
	if err != nil || !bytes.Equal(snapshot, EncodeCommand("HSET", "resume", "old")) {
		t.Fatalf("old snapshot was lost: %q (%v)", snapshot, err)
	}
	exchange("1", "3", EncodeCommand("REPL", "2", string(EncodeCommand("HMOD", "resume", "new"))))
	client := waitReplicaReady(t, "127.0.0.1:"+port, 3*time.Second)
	defer client.Close()
	waitBulkValue(t, client, "HGET", "resume", "new", time.Second)
}

// 客户端关闭写端后仍应收到所有响应。用多批大响应覆盖部分写入和发送期间的断开。
func TestPipelineHalfClose(t *testing.T) {
	root := t.TempDir()
	port := strconv.Itoa(freePort(t))
	cmd, log := startKVStore(t, binaryPath("kvstore"), filepath.Join(root, "server.log"),
		"--port", port, "--data-dir", root)
	addr := "127.0.0.1:" + port
	waitTCPReady(t, addr, 3*time.Second)
	conn, err := net.DialTimeout("tcp", addr, time.Second)
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	conn.SetDeadline(time.Now().Add(8 * time.Second))
	value := string(bytes.Repeat([]byte("abcdefgh"), 8192))
	request := EncodeCommand("SET", "pipeline", value)
	request = append(request, bytes.Repeat(EncodeCommand("GET", "pipeline"), 80)...)
	if _, err := conn.Write(request); err != nil {
		t.Fatal(err)
	}
	if err := conn.(*net.TCPConn).CloseWrite(); err != nil {
		t.Fatal(err)
	}
	client := NewClient(conn, conn)
	if reply, err := client.ReadReply(); err != nil || reply.Value != "OK" {
		t.Fatalf("SET: %v", err)
	}
	for i := 0; i < 80; i++ {
		reply, err := client.ReadReply()
		if err != nil || reply.Type != ReplyBulkString || reply.Value != value {
			t.Fatalf("GET %d: length=%d err=%v", i, len(reply.Value), err)
		}
	}
	if _, err := conn.Read(make([]byte, 1)); err != io.EOF {
		t.Fatalf("expected EOF, got %v", err)
	}
	stopGracefully(t, cmd, log)
	data, err := os.ReadFile(filepath.Join(root, "snapshot.log"))
	if err != nil || !bytes.Equal(data, EncodeCommand("SET", "pipeline", value)) {
		t.Fatalf("shutdown snapshot: length=%d err=%v", len(data), err)
	}
}
