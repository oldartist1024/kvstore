// 只有本文件理解快照临时文件、提交标记和正式文件之间的关系。
#define _GNU_SOURCE

#include "internal.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

#define SNAPSHOT "snapshot.log"
#define TEMP_FILE "snapshot.log.tmp"
#define PENDING "snapshot.log.pending"

// 完成已发布快照的清理。正常提交和中断恢复都调用此函数。
static int finish_snapshot(const struct persistence_files *files) {
    // 1. 先确保 rename 后的新 snapshot.log 目录项已落盘，才允许清空旧增量日志。
    if (persistence_sync_fd(files->dir_fd) < 0) return -1;

    // 2. 保留已加锁的 log_fd，直接原地截断为 0 字节（保持原文件锁不失效，恢复时重复执行也幂等安全）。
    while (ftruncate(files->log_fd, 0) < 0) {
        if (errno != EINTR) return -1;
    }

    // 3. 依次落盘截断结果 -> 删除 pending 标记 -> 落盘目录项，防止重启时看到残留 pending 误删后续新增量。
    if (persistence_sync_fd(files->log_fd) < 0 || unlinkat(files->dir_fd, PENDING, 0) < 0 ||
        persistence_sync_fd(files->dir_fd) < 0) return -1;

    return 0;
}

// 处理上次崩溃遗留的 pending 硬链接标记，判断快照 rename 是否已完成。
// 须在正式快照回放成功后调用，避免未验证新快照完整前就清空旧增量。
static int recover_snapshot(const struct persistence_files *files, int snapshot_fd) {
    // 1. 无 pending 标记说明上次没有中断的快照提交，直接返回。
    struct stat marker, snapshot;
    if (fstatat(files->dir_fd, PENDING, &marker, AT_SYMLINK_NOFOLLOW) < 0)
        return errno == ENOENT ? 0 : -1;
    if (!S_ISREG(marker.st_mode) || fstat(snapshot_fd, &snapshot) < 0) return -1;

    // 2. 通过设备号 + inode 比对硬链接：与 snapshot.log 同 inode 说明 rename 已生效、旧增量已合入，补做收尾截断。
    if (marker.st_dev == snapshot.st_dev && marker.st_ino == snapshot.st_ino)
        return finish_snapshot(files);

    // 3. 否则说明崩溃发生在 rename 之前，合法的 pending 必须仍指向 tmp 文件；确认后安全移除残留标记。
    struct stat temp;
    if (fstatat(files->dir_fd, TEMP_FILE, &temp, AT_SYMLINK_NOFOLLOW) < 0 ||
        temp.st_dev != marker.st_dev || temp.st_ino != marker.st_ino) return -1;
    return unlinkat(files->dir_fd, PENDING, 0);
}

// 先验证整份正式快照，再允许恢复逻辑截断已合入的增量。首次启动创建空快照。
int snapshot_restore(const struct persistence_files *files, kvs_apply_fn apply, void *dataset) {
    int fd = persistence_open_regular(files->dir_fd, SNAPSHOT, O_RDONLY | O_CREAT);
    if (fd < 0) return -1;
    int rc = persistence_replay_records(fd, SNAPSHOT, apply, dataset);
    if (rc == 0) rc = recover_snapshot(files, fd);
    close(fd);
    return rc;
}

// 临时文件在目录锁保护下独占创建。拒绝覆盖符号链接、目录或其他非普通文件。
static int create_temp_file(int dir) {
    struct stat st;
    if (fstatat(dir, TEMP_FILE, &st, AT_SYMLINK_NOFOLLOW) == 0) {
        if (!S_ISREG(st.st_mode) || unlinkat(dir, TEMP_FILE, 0) < 0) return -1;
    } else if (errno != ENOENT) return -1;
    return persistence_open_regular(dir, TEMP_FILE, O_RDWR | O_CREAT | O_EXCL);
}

// 本地保存和全量安装共用此原子提交过程，renameat 是正式快照发生切换的分界点。
// 接管临时 fd 的关闭责任；write_status 为 0 表示准备成功，非 0 表示导出、写入或校验失败。
static enum kvs_snapshot_result commit_snapshot(const struct persistence_files *files,
                                                int fd, int write_status) {
    int dir = files->dir_fd;

    // 1. 刷盘临时文件内容并统一关闭 fd；只有内容完整且已 fsync 落盘才允许进入发布阶段。
    int rc = write_status;
    if (rc == 0) rc = persistence_sync_fd(fd);
    if (close(fd) < 0) rc = -1;

    // 2. 为临时文件建立 pending 硬链接并同步目录项，确保即使在 rename 后立刻崩溃也能识别新快照已完成替换。
    if (rc != 0 || linkat(dir, TEMP_FILE, dir, PENDING, 0) < 0) goto discard;

    // 3. 原子替换正式快照 snapshot.log；若 rename 前失败，回滚删除 pending 和临时文件，原快照完好无损。
    if (persistence_sync_fd(dir) < 0 || renameat(dir, TEMP_FILE, dir, SNAPSHOT) < 0) {
        unlinkat(dir, PENDING, 0);
        goto discard;
    }

    // 4. 正式快照已切换，不能再回滚；若后续截断旧增量或清理 pending 失败，强制停写并要求重启恢复。
    if (finish_snapshot(files) < 0) {
        return KVS_SNAPSHOT_RESTART_REQUIRED;
    }
    return KVS_SNAPSHOT_OK;

discard:
    unlinkat(dir, TEMP_FILE, 0);
    return KVS_SNAPSHOT_ERROR;
}

struct kvs_snapshot_writer { int fd; };

// 只写入临时文件，不计入增量日志大小。
int kvs_snapshot_write(struct kvs_snapshot_writer *writer, const kvs_record_t *record) {
    return persistence_write_record(writer->fd, record, NULL);
}

// 每个键值对直接写入临时文件。回调失败也交给 commit_snapshot 关闭并丢弃临时文件。
enum kvs_snapshot_result snapshot_save(const struct persistence_files *files,
                                        const kvs_persistence_callbacks_t *callbacks) {
    int fd = create_temp_file(files->dir_fd);
    if (fd < 0) return KVS_SNAPSHOT_ERROR;
    struct kvs_snapshot_writer writer = {.fd = fd};
    int rc = callbacks->export_records(&writer, callbacks->dataset);
    return commit_snapshot(files, fd, rc);
}

// 先落入临时文件，再从同一个 fd 回放到空数据集，确保校验的字节就是要发布的字节。
enum kvs_snapshot_result snapshot_install(const struct persistence_files *files,
                                           const char *data, size_t length,
                                           kvs_apply_fn apply, void *staging_dataset) {
    int fd = create_temp_file(files->dir_fd);
    if (fd < 0) return KVS_SNAPSHOT_ERROR;
    int rc = persistence_write_all(fd, data, length);
    if (rc == 0) rc = persistence_replay_records(fd, TEMP_FILE, apply, staging_dataset);
    return commit_snapshot(files, fd, rc);
}

// 导出时只读取正式文件，绝不发送未提交的临时快照。
int snapshot_read(int dir_fd, char **data, size_t *length) {
    int fd = persistence_open_regular(dir_fd, SNAPSHOT, O_RDONLY);
    if (fd < 0) return -1;
    int rc = persistence_read_all(fd, data, length);
    close(fd);
    return rc;
}
