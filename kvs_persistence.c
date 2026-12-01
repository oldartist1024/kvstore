// 管理数据目录、快照和增量日志。
#define _GNU_SOURCE
#include "kvs_persistence.h"
#include "kvstore.h"
#include "kvs_log_parse.h"
#include "kvs_resp.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

// 将 buffer 中的 size 个字节全部写到已打开的 fd。成功返回 0，失败返回 -1 并设置 errno。
// write() 可能只接收一部分字节。每次只推进已写入的长度，避免重写行首。
// EINTR 表示本次调用在写入任何字节前被信号打断，可以重试剩余数据。
static int write_full(int fd, const char *buffer, size_t size) {
    while (size > 0) {
        ssize_t written = write(fd, buffer, size);
        if (written < 0 && errno == EINTR) continue;
        if (written < 0) return -1;
        // 还有数据待写却没有进展，返回错误以免无限循环。
        if (written == 0) {
            errno = EIO;
            return -1;
        }
        buffer += written;
        size -= (size_t)written;
    }
    return 0;
}

int kvs_persistence_open(kvs_persistence_t *log, const char *path) {
    // O_RDWR 以读写方式打开。O_CREAT 在文件不存在时创建；0600 仅授予
    // 文件所有者读写权限，且只在创建时使用。O_APPEND 让每次 write() 从
    // 文件末尾开始，已有内容会保留。
    // O_CLOEXEC 在 exec 时关闭描述符，O_NOFOLLOW 拒绝路径末尾是符号链接。
    int fd = open(path, O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return -1;

    // 用 fstat() 检查已打开的对象，只把普通文件当作日志。
    struct stat file;
    int result = fstat(fd, &file);
    if (result == 0 && !S_ISREG(file.st_mode)) {
        errno = EINVAL;
        result = -1;
    }
    // 锁随打开的文件描述符持有，防止本服务的多个实例交错追加。
    // LOCK_NB 让第二个实例在锁被占用时立即失败，启动过程不用等待。
    if (result == 0) result = flock(fd, LOCK_EX | LOCK_NB);
    if (result < 0) {
        // 清理描述符时保留最初的 errno，便于调用方定位打开失败的原因。
        int saved_errno = errno;
        close(fd);
        errno = saved_errno;
        return -1;
    }

    log->fd = fd;
    return 0;
}

int kvs_persistence_append(int fd, const char *command, const char *key, const char *value) {
    if (fd < 0) return 0;

    // 快照和增量日志使用同一种 RESP 命令编码；正文按长度写入，换行不再分隔记录。
    kvs_resp_arg_t args[] = {
        {command, strlen(command)},
        {key, strlen(key)},
        {value, value ? strlen(value) : 0}
    };
    char *record;
    size_t size;
    if (kvs_resp_encode_command(args, value ? 3 : 2, &record, &size) < 0) return -1;

    int result = write_full(fd, record, size);
    int saved_errno = errno;
    free(record);
    if (result < 0) errno = saved_errno;
    return result;
}

void kvs_persistence_close(kvs_persistence_t *log) {
    close(log->fd);
    log->fd = -1;
}

#define KVS_DATA_DIR "/home/oldartist/kvstore-data"
#define KVS_SNAPSHOT_PATH KVS_DATA_DIR "/snapshot.log"
#define KVS_INCREMENTAL_PATH KVS_DATA_DIR "/incre.log"

// 创建数据目录并取得进程运行期间的独占锁，成功返回目录 fd，失败设置 errno。
// 目录锁覆盖快照和增量日志，避免两个实例同时操作这两个文件。
int lock_data_directory(void) {
	if (mkdir(KVS_DATA_DIR, 0700) < 0 && errno != EEXIST) return -1;
	int fd = open(KVS_DATA_DIR, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0) return -1;
	if (flock(fd, LOCK_EX | LOCK_NB) == 0) return fd;

	int saved_errno = errno;
	close(fd);
	errno = saved_errno;
	return -1;
}

// 先加载快照，再回放增量日志。不存在的文件会以空文件创建。
int restore_data_files(void) {
	//打开快照文件
	int snapshot_fd = open(KVS_SNAPSHOT_PATH, O_RDONLY | O_CREAT | O_CLOEXEC, 0600);
	if (snapshot_fd < 0) {
		perror(KVS_SNAPSHOT_PATH);
		return -1;
	}
	//加载快照文件
	enum kvs_log_result result = kvs_log_read_fd(
		snapshot_fd, KVS_SNAPSHOT_PATH, apply_command_record, NULL);
	close(snapshot_fd);
	fflush(stdout);
	if (result != KVS_LOG_OK) return -1;

	// 快照加载成功后回放增量。原日志 fd 继续留给在线写入。
	if (kvs_persistence_open(&command_log, KVS_INCREMENTAL_PATH) < 0) {
		perror(KVS_INCREMENTAL_PATH);
		return -1;
	}
	result = kvs_log_read_fd(command_log.fd, KVS_INCREMENTAL_PATH, apply_command_record, NULL);
	fflush(stdout);
	if (result == KVS_LOG_OK) return 0;
	kvs_persistence_close(&command_log);
	return -1;
}

// 在 Reactor 收到信号时写全量快照。扫描期间事件循环暂停处理网络写请求。
void save_snapshot(void) {
	int snapshot_fd = open(KVS_SNAPSHOT_PATH, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (snapshot_fd < 0) {
		perror(KVS_SNAPSHOT_PATH);
		return;
	}
	//将所有引擎中的数据形成快照
	if (dump_snapshot(snapshot_fd) < 0) {
		perror(KVS_SNAPSHOT_PATH);
		close(snapshot_fd);
		return;
	}
	if (close(snapshot_fd) < 0) {
		perror(KVS_SNAPSHOT_PATH);
		return;
	}

	// 只在快照完整写出后清空增量文件。保留原 fd，后续按 O_APPEND 继续写入。
	if (ftruncate(command_log.fd, 0) < 0) {
		perror(KVS_INCREMENTAL_PATH);
		return;
	}
	printf("Snapshot saved: %s\n", KVS_SNAPSHOT_PATH);
	fflush(stdout);
}
