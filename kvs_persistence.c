// 把服务端已成功执行的写命令按文本行追加到日志。
#define _GNU_SOURCE
#include "kvs_persistence.h"

#if ENABLE_SKIPTABLE

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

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

int kvs_persistence_append(kvs_persistence_t *log, const char *command,
                           const char *key, const char *value) {
    // 先用 asprintf() 分配并组装整行，避免逐字段写入产生多次系统调用。
    // write_full() 只借用缓冲区，写完或失败后都由这里释放。
    char *line;
    int size;
    if (value) {
        size = asprintf(&line, "%s %s %s\r\n", command, key, value);
    } else {
        size = asprintf(&line, "%s %s\r\n", command, key);
    }
    if (size < 0) return -1;

    int result = write_full(log->fd, line, (size_t)size);
    free(line);
    return result;
}

int kvs_persistence_append_if_enabled(kvs_persistence_t *log, const char *command,
                                      const char *key, const char *value) {
    if (log->fd < 0) return 0;
    return kvs_persistence_append(log, command, key, value);
}

void kvs_persistence_close(kvs_persistence_t *log) {
    close(log->fd);
    log->fd = -1;
}

#endif
