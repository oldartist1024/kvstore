package main

import (
	"fmt"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"testing"
	"time"
)

func startKVStore(t *testing.T, binPath, logPath string, args ...string) (*exec.Cmd, *os.File) {
	t.Helper()
	logFile, err := os.OpenFile(logPath, os.O_CREATE|os.O_WRONLY|os.O_APPEND, 0o644)
	if err != nil {
		t.Fatalf("open log %s: %v", logPath, err)
	}
	cmd := exec.Command(binPath, args...)
	cmd.Stdout = logFile
	cmd.Stderr = logFile
	if err := cmd.Start(); err != nil {
		logFile.Close()
		t.Fatalf("start %s %v: %v", binPath, args, err)
	}
	t.Cleanup(func() {
		if cmd.Process != nil && cmd.ProcessState == nil {
			_ = cmd.Process.Signal(os.Interrupt)
			done := make(chan error, 1)
			go func() { done <- cmd.Wait() }()
			select {
			case <-done:
			case <-time.After(3 * time.Second):
				_ = cmd.Process.Kill()
				<-done
			}
		}
		_ = logFile.Close()
	})
	return cmd, logFile
}

func waitTCPReady(t *testing.T, addr string, timeout time.Duration) {
	t.Helper()
	deadline := time.Now().Add(timeout)
	for time.Now().Before(deadline) {
		c, err := Dial(addr)
		if err == nil {
			c.Close()
			return
		}
		time.Sleep(30 * time.Millisecond)
	}
	t.Fatalf("server at %s did not become ready within %v", addr, timeout)
}

func waitReplicaReady(t *testing.T, addr string, timeout time.Duration) *Client {
	t.Helper()
	deadline := time.Now().Add(timeout)
	for time.Now().Before(deadline) {
		c, err := Dial(addr)
		if err != nil {
			time.Sleep(30 * time.Millisecond)
			continue
		}
		reply, err := c.Do("GET", blogKey)
		if err == nil && !(reply.Type == ReplyError && strings.HasPrefix(reply.Value, "LOADING")) {
			return c
		}
		c.Close()
		time.Sleep(30 * time.Millisecond)
	}
	t.Fatalf("replica at %s stayed in LOADING or unreachable after %v", addr, timeout)
	return nil
}

func stopGracefully(t *testing.T, cmd *exec.Cmd, logFile *os.File) {
	t.Helper()
	if err := cmd.Process.Signal(os.Interrupt); err != nil {
		t.Fatalf("signal SIGINT: %v", err)
	}
	done := make(chan error, 1)
	go func() { done <- cmd.Wait() }()
	select {
	case err := <-done:
		if err != nil {
			t.Fatalf("process exited with error on SIGINT: %v", err)
		}
	case <-time.After(5 * time.Second):
		_ = cmd.Process.Kill()
		<-done
		t.Fatalf("timed out waiting for process exit on SIGINT")
	}
	_ = logFile.Close()
}

func waitBulkValue(t *testing.T, client *Client, getCmd, key, want string, timeout time.Duration) {
	t.Helper()
	deadline := time.Now().Add(timeout)
	for {
		reply, err := client.Do(getCmd, key)
		if err == nil && reply.Type == ReplyBulkString && !reply.IsNull && reply.Value == want {
			return
		}
		if time.Now().After(deadline) {
			t.Fatalf("%s %s did not converge within %v (last reply=%+v err=%v)",
				getCmd, key, timeout, reply, err)
		}
		time.Sleep(20 * time.Millisecond)
	}
}

func waitDeleted(t *testing.T, client *Client, getCmd, key string, timeout time.Duration) {
	t.Helper()
	deadline := time.Now().Add(timeout)
	for {
		reply, err := client.Do(getCmd, key)
		if err == nil && reply.Type == ReplyBulkString && reply.IsNull {
			return
		}
		if time.Now().After(deadline) {
			t.Fatalf("%s %s deletion did not converge within %v (last reply=%+v err=%v)",
				getCmd, key, timeout, reply, err)
		}
		time.Sleep(20 * time.Millisecond)
	}
}

func TestMasterSlaveReplication(t *testing.T) {
	replMasterPort := freePort(t)
	replSlavePort := freePort(t)
	for replSlavePort == replMasterPort {
		replSlavePort = freePort(t)
	}
	binPath := binaryPath("kvstore")
	rootDir := t.TempDir()

	masterDir := filepath.Join(rootDir, "master")
	slaveDir := filepath.Join(rootDir, "slave")
	if err := os.MkdirAll(masterDir, 0o700); err != nil {
		t.Fatalf("mkdir master: %v", err)
	}
	if err := os.MkdirAll(slaveDir, 0o700); err != nil {
		t.Fatalf("mkdir slave: %v", err)
	}

	masterAddr := net.JoinHostPort("127.0.0.1", strconv.Itoa(replMasterPort))
	slaveAddr := net.JoinHostPort("127.0.0.1", strconv.Itoa(replSlavePort))

	// 1. 启动主节点（监听临时端口，同时服务客户端与从节点 SYNC 连接）并写入 50KB+ 博客与 10 条跨引擎批量数据。
	masterCmd, masterLog := startKVStore(
		t, binPath, filepath.Join(rootDir, "master.log"),
		"--port", strconv.Itoa(replMasterPort),
		"--data-dir", masterDir,
	)
	waitTCPReady(t, masterAddr, 3*time.Second)

	masterClient, err := Dial(masterAddr)
	if err != nil {
		t.Fatalf("dial master: %v", err)
	}
	defer masterClient.Close()

	blog := buildBlogPost()
	reply, err := masterClient.Do("SET", blogKey, blog)
	if err != nil {
		t.Fatalf("SET blog on master: %v", err)
	}
	if err := expectSimpleOK(reply, "master SET blog"); err != nil {
		t.Fatal(err)
	}

	batchCases := pipelineTestCases()
	for _, tc := range batchCases {
		if err := masterClient.WriteCommand(tc.setCmd, tc.key, tc.value); err != nil {
			t.Fatalf("master pipeline write %s: %v", tc.key, err)
		}
	}
	if err := masterClient.Flush(); err != nil {
		t.Fatalf("master pipeline flush: %v", err)
	}
	for _, tc := range batchCases {
		r, err := masterClient.ReadReply()
		if err != nil {
			t.Fatalf("master pipeline read %s: %v", tc.key, err)
		}
		if err := expectSimpleOK(r, "master "+tc.setCmd+" "+tc.key); err != nil {
			t.Fatal(err)
		}
	}

	// 2. 启动从节点直连主节点端口，验证全量同步。
	slaveCmd, slaveLog := startKVStore(
		t, binPath, filepath.Join(rootDir, "slave.log"),
		"--port", strconv.Itoa(replSlavePort),
		"--replicaof", "127.0.0.1", strconv.Itoa(replMasterPort),
		"--data-dir", slaveDir,
	)
	slaveClient := waitReplicaReady(t, slaveAddr, 5*time.Second)
	defer slaveClient.Close()

	t.Run("FullSync", func(t *testing.T) {
		r, err := slaveClient.Do("GET", blogKey)
		if err != nil {
			t.Fatalf("slave GET blog: %v", err)
		}
		if err := expectBulkEqual(r, blog, "slave GET blog"); err != nil {
			t.Fatal(err)
		}
		for _, tc := range batchCases {
			r, err := slaveClient.Do(tc.getCmd, tc.key)
			if err != nil {
				t.Fatalf("slave %s %s: %v", tc.getCmd, tc.key, err)
			}
			if err := expectBulkEqual(r, tc.value, "slave "+tc.getCmd+" "+tc.key); err != nil {
				t.Fatal(err)
			}
		}
	})

	// 3. 主从均在线时验证 SET/MOD/DEL 实时增量同步（500ms 内生效）。
	t.Run("IncrementalSync", func(t *testing.T) {
		ops := [][]string{
			{"SET", "repl:arr", "v1"},
			{"MOD", "repl:arr", "v2\r\nline2"},
			{"HSET", "repl:hash", "h1"},
			{"HMOD", "repl:hash", "h2"},
			{"SSET", "repl:skip", "s1"},
			{"SMOD", "repl:skip", "s2"},
			{"RSET", "repl:rb", "r1"},
			{"RDEL", "repl:rb"},
			{"SDEL", batchCases[6].key},
		}
		for _, op := range ops {
			r, err := masterClient.Do(op...)
			if err != nil {
				t.Fatalf("master %v: %v", op, err)
			}
			if err := expectSimpleOK(r, fmt.Sprintf("master %v", op)); err != nil {
				t.Fatal(err)
			}
		}

		waitBulkValue(t, slaveClient, "GET", "repl:arr", "v2\r\nline2", 500*time.Millisecond)
		waitBulkValue(t, slaveClient, "HGET", "repl:hash", "h2", 500*time.Millisecond)
		waitBulkValue(t, slaveClient, "SGET", "repl:skip", "s2", 500*time.Millisecond)
		waitDeleted(t, slaveClient, "RGET", "repl:rb", 500*time.Millisecond)
		waitDeleted(t, slaveClient, "SGET", batchCases[6].key, 500*time.Millisecond)
	})

	// 4. 验证从节点只读权限隔离。
	t.Run("ReplicaReadOnly", func(t *testing.T) {
		for _, op := range [][]string{
			{"SET", "ro:test", "bad"},
			{"MOD", "repl:arr", "tamper"},
			{"DEL", blogKey},
		} {
			r, err := slaveClient.Do(op...)
			if err != nil {
				t.Fatalf("slave %v: %v", op, err)
			}
			if r.Type != ReplyError || !strings.Contains(r.Value, "READONLY") {
				t.Fatalf("expected READONLY error for %v, got %+v", op, r)
			}
		}
		r, err := slaveClient.Do("GET", "repl:arr")
		if err != nil {
			t.Fatalf("slave GET repl:arr: %v", err)
		}
		if err := expectBulkEqual(r, "v2\r\nline2", "replica data intact"); err != nil {
			t.Fatal(err)
		}
	})

	// 5. 验证从节点 SAVE、增量落盘与重启恢复。
	t.Run("ReplicaPersistenceRecovery", func(t *testing.T) {
		r, err := slaveClient.Do("SAVE")
		if err != nil {
			t.Fatalf("slave SAVE: %v", err)
		}
		if err := expectSimpleOK(r, "slave SAVE"); err != nil {
			t.Fatal(err)
		}

		// SAVE 后继续从主节点同步一条增量，验证从节点同时保留快照与增量日志。
		r, err = masterClient.Do("SSET", "repl:after_save", "persisted_val")
		if err != nil {
			t.Fatalf("master SSET repl:after_save: %v", err)
		}
		if err := expectSimpleOK(r, "master SSET repl:after_save"); err != nil {
			t.Fatal(err)
		}
		waitBulkValue(t, slaveClient, "SGET", "repl:after_save", "persisted_val", 500*time.Millisecond)

		slaveClient.Close()
		masterClient.Close()

		stopGracefully(t, slaveCmd, slaveLog)
		stopGracefully(t, masterCmd, masterLog)

		// 独立重启从节点（不连接主节点），校验所有数据从本地快照与增量日志恢复。
		standaloneCmd, standaloneLog := startKVStore(
			t, binPath, filepath.Join(rootDir, "slave-standalone.log"),
			"--port", strconv.Itoa(replSlavePort),
			"--data-dir", slaveDir,
		)
		waitTCPReady(t, slaveAddr, 3*time.Second)

		verifyClient, err := Dial(slaveAddr)
		if err != nil {
			t.Fatalf("dial standalone slave: %v", err)
		}
		defer verifyClient.Close()

		r, err = verifyClient.Do("GET", blogKey)
		if err != nil {
			t.Fatalf("standalone GET blog: %v", err)
		}
		if err := expectBulkEqual(r, blog, "standalone GET blog"); err != nil {
			t.Fatal(err)
		}
		for i, tc := range batchCases {
			r, err := verifyClient.Do(tc.getCmd, tc.key)
			if err != nil {
				t.Fatalf("standalone %s %s: %v", tc.getCmd, tc.key, err)
			}
			if i == 6 {
				if r.Type != ReplyBulkString || !r.IsNull {
					t.Fatalf("expected deleted key %s to stay deleted, got %+v", tc.key, r)
				}
				continue
			}
			if err := expectBulkEqual(r, tc.value, "standalone "+tc.key); err != nil {
				t.Fatal(err)
			}
		}
		for _, chk := range []struct {
			cmd, key, want string
		}{
			{"GET", "repl:arr", "v2\r\nline2"},
			{"HGET", "repl:hash", "h2"},
			{"SGET", "repl:skip", "s2"},
			{"SGET", "repl:after_save", "persisted_val"},
		} {
			r, err := verifyClient.Do(chk.cmd, chk.key)
			if err != nil {
				t.Fatalf("standalone %s %s: %v", chk.cmd, chk.key, err)
			}
			if err := expectBulkEqual(r, chk.want, "standalone "+chk.key); err != nil {
				t.Fatal(err)
			}
		}

		verifyClient.Close()
		stopGracefully(t, standaloneCmd, standaloneLog)
	})
}
