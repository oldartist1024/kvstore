// 管理数据目录、快照和增量日志。
#define _GNU_SOURCE
#include "kvs_persistence.h"
#include "kvstore.h"
#include "kvs_log_parse.h"
#include "kvs_resp.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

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
    int fd;
    do {
        fd = open(path, O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW, 0600);
    } while (fd < 0 && errno == EINTR);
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
    log->incre_bytes = (size_t)file.st_size;
    log->dirty_count = 0;
    log->last_save_time = time(NULL);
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
    if (result < 0) {
        errno = saved_errno;
        return result;
    }

    // 仅在线写命令追加到全局增量日志时累计阈值计数，避免写快照复用同一函数时误统计。
    if (fd == command_log.fd) {
        command_log.incre_bytes += size;
        command_log.dirty_count += 1;
    }
    return 0;
}

void kvs_persistence_close(kvs_persistence_t *log) {
    close(log->fd);
    log->fd = -1;
    log->incre_bytes = 0;
    log->dirty_count = 0;
    log->last_save_time = 0;
}

#ifndef KVS_DEFAULT_DATA_DIR
#define KVS_DEFAULT_DATA_DIR "/home/oldartist/kvstore-data"
#endif

#define KVS_SNAPSHOT_FILE "snapshot.log"
#define KVS_SNAPSHOT_TMP_FILE "snapshot.log.tmp"
#define KVS_INCREMENTAL_FILE "incre.log"

// 优先读取环境变量 KVS_DATA_DIR，未设置或为空时回退默认目录，便于测试隔离数据路径。
static const char *get_data_dir(void) {
	const char *dir = getenv("KVS_DATA_DIR");
	return (dir && dir[0] != '\0') ? dir : KVS_DEFAULT_DATA_DIR;
}

static int build_data_path(char *buffer, size_t size, const char *filename) {
	int written = snprintf(buffer, size, "%s/%s", get_data_dir(), filename);
	if (written < 0 || (size_t)written >= size) {
		errno = ENAMETOOLONG;
		return -1;
	}
	return 0;
}

// 创建数据目录并取得进程运行期间的独占锁，成功返回目录 fd，失败设置 errno。
// 目录锁覆盖快照和增量日志，避免两个实例同时操作这两个文件。
int lock_data_directory(void) {
	const char *data_dir = get_data_dir();
	if (mkdir(data_dir, 0700) < 0 && errno != EEXIST) return -1;
	int fd = open(data_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0) return -1;
	if (flock(fd, LOCK_EX | LOCK_NB) == 0) return fd;

	int saved_errno = errno;
	close(fd);
	errno = saved_errno;
	return -1;
}

// 先加载快照，再回放增量日志。不存在的文件会以空文件创建。
int restore_data_files(void) {
	char snapshot_path[PATH_MAX];
	char incre_path[PATH_MAX];
	if (build_data_path(snapshot_path, sizeof(snapshot_path), KVS_SNAPSHOT_FILE) < 0) {
		perror("snapshot path");
		return -1;
	}
	if (build_data_path(incre_path, sizeof(incre_path), KVS_INCREMENTAL_FILE) < 0) {
		perror("incremental path");
		return -1;
	}

	//打开快照文件
	int snapshot_fd;
	do {
		snapshot_fd = open(snapshot_path, O_RDONLY | O_CREAT | O_CLOEXEC, 0600);
	} while (snapshot_fd < 0 && errno == EINTR);
	if (snapshot_fd < 0) {
		perror(snapshot_path);
		return -1;
	}
	//加载快照文件
	enum kvs_log_result result = kvs_log_read_fd(
		snapshot_fd, snapshot_path, apply_command_record, NULL);
	close(snapshot_fd);
	fflush(stdout);
	if (result != KVS_LOG_OK) return -1;

	// 快照加载成功后回放增量。原日志 fd 继续留给在线写入。
	if (kvs_persistence_open(&command_log, incre_path) < 0) {
		perror(incre_path);
		return -1;
	}
	result = kvs_log_read_fd(command_log.fd, incre_path, apply_command_record, NULL);
	fflush(stdout);
	if (result == KVS_LOG_OK) return 0;
	kvs_persistence_close(&command_log);
	return -1;
}

// 先写临时快照并 fsync 刷盘，再 rename 原子替换正式快照，确保失败时不损坏已有快照。
int save_snapshot(void) {
	struct stat log_info;
	if (fstat(command_log.fd, &log_info) < 0) {
		perror("Failed to stat incremental log");
		return -1;
	}
	// 增量为空时，现有快照已是最终状态，无需再次扫描引擎。
	if (log_info.st_size == 0) return 0;
	
	char tmp_path[PATH_MAX];
	char snapshot_path[PATH_MAX];
	char incre_path[PATH_MAX];
	if (build_data_path(tmp_path, sizeof(tmp_path), KVS_SNAPSHOT_TMP_FILE) < 0 ||
	    build_data_path(snapshot_path, sizeof(snapshot_path), KVS_SNAPSHOT_FILE) < 0 ||
	    build_data_path(incre_path, sizeof(incre_path), KVS_INCREMENTAL_FILE) < 0) {
		perror("snapshot path");
		return -1;
	}

	int snapshot_fd;
	do {
		snapshot_fd = open(tmp_path,
		                   O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
	} while (snapshot_fd < 0 && errno == EINTR);
	if (snapshot_fd < 0) {
		perror(tmp_path);
		return -1;
	}

	// 将所有引擎中的全量数据写入临时快照文件。
	if (dump_snapshot(snapshot_fd) < 0) {
		perror(tmp_path);
		close(snapshot_fd);
		unlink(tmp_path);
		return -1;
	}

	// 确保临时文件数据落盘后再关闭并原子替换，避免掉电留下空文件或半截快照。
	while (fsync(snapshot_fd) < 0) {
		if (errno == EINTR) continue;
		perror(tmp_path);
		close(snapshot_fd);
		unlink(tmp_path);
		return -1;
	}

	if (close(snapshot_fd) < 0) {
		perror(tmp_path);
		unlink(tmp_path);
		return -1;
	}

	if (rename(tmp_path, snapshot_path) < 0) {
		perror(snapshot_path);
		unlink(tmp_path);
		return -1;
	}

	// 只在正式快照原子替换完成后清空增量文件，保留原 fd 继续按 O_APPEND 追加。
	if (command_log.fd >= 0) {
		while (ftruncate(command_log.fd, 0) < 0) {
			if (errno == EINTR) continue;
			perror(incre_path);
			return -1;
		}
	}

	command_log.incre_bytes = 0;
	command_log.dirty_count = 0;
	command_log.last_save_time = time(NULL);

	printf("Snapshot saved: %s\n", snapshot_path);
	fflush(stdout);
	return 0;
}

// 由事件循环每次唤醒后调用，在增量体积过大或达到周期修改条件时自动保存快照。
void kvs_persistence_cron_check(void) {
	if (command_log.fd < 0) return;

	if (command_log.incre_bytes >= KVS_SNAPSHOT_INCRE_THRESHOLD) {
		save_snapshot();
		return;
	}

	time_t now = time(NULL);
	if (command_log.dirty_count >= KVS_SNAPSHOT_DIRTY_THRESHOLD &&
	    now != (time_t)-1 &&
	    difftime(now, command_log.last_save_time) >= KVS_SNAPSHOT_INTERVAL_SEC) {
		save_snapshot();
	}
}
