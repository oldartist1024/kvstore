#define _GNU_SOURCE
#include "internal.h"
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdbool.h>
#include <time.h>
// 负责目录和日志锁，以及读写完整字节所需的系统调用。这里不解释记录内容。

#ifndef KVS_DEFAULT_DATA_DIR
#define KVS_DEFAULT_DATA_DIR "/home/oldartist/kvstore-data"
#endif

// 相对已锁定的目录打开日志，只接受普通文件。成功后调用方负责关闭 fd。
int persistence_open_regular(int dir_fd, const char *name, int flags) {
    int fd;
    // 1. 文件名是模块内部常量，openat 以持锁的目录为基准，不受当前工作目录影响。
    //    O_NOFOLLOW 拒绝跟随符号链接；O_NONBLOCK 避免误打开 FIFO 时在 fstat 检查前永久阻塞。
    do {
        fd = openat(dir_fd, name, flags | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) return -1;

    // 2. 对已打开的 fd 直接 fstat（防 TOCTOU），核实它确实是普通文件而非目录/设备/FIFO。
    struct stat st;
    if (fstat(fd, &st) == 0) {
        if (S_ISREG(st.st_mode)) return fd;
        errno = EINVAL;
    }
    // 3. 失败清理前先暂存 errno，避免 close() 覆盖掉真正失败原因。
    int error = errno;
    close(fd);
    errno = error;
    return -1;
}

// 同步文件内容或目录项。信号中断可重试，其他错误交给调用者判断能否继续服务。
int persistence_sync_fd(int fd) {
    int rc;
    do {
        rc = fsync(fd);
    } while (rc < 0 && errno == EINTR);
    return rc;
}

// 解锁顺序与打开顺序相反。目录锁覆盖日志锁的整个生命周期。
void persistence_close_files(struct persistence_files *files) {
    if (files->log_fd >= 0) close(files->log_fd);
    if (files->dir_fd >= 0) close(files->dir_fd);
    files->dir_fd = files->log_fd = -1;
}

// 仅在两把锁都取得后交给调用方。失败时保留最初的系统错误。
int persistence_open_files(struct persistence_files *files, const char *directory) {
    int error;
    files->log_fd = -1;
    // 1. 按“显式参数 -> 环境变量 KVS_DATA_DIR -> 默认路径”解析数据目录，不存在则创建。
    if (!directory) directory = getenv("KVS_DATA_DIR");
    if (!directory || !*directory) directory = KVS_DEFAULT_DATA_DIR;
    if (mkdir(directory, 0700) < 0 && errno != EEXIST) return -1;

    // 2. 打开目录并加非阻塞排他锁（LOCK_EX | LOCK_NB），阻止同一数据目录被多个进程并发打开。
    files->dir_fd = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (files->dir_fd < 0) return -1;
    if (flock(files->dir_fd, LOCK_EX | LOCK_NB) < 0) goto fail;

    // 3. 打开并独占锁定增量日志：O_RDWR 供启动恢复从头读，O_APPEND 保证在线写入恒追加到末尾。
    files->log_fd = persistence_open_regular(files->dir_fd, KVS_INCREMENT_FILE,
                                             O_RDWR | O_APPEND | O_CREAT);
    if (files->log_fd < 0 || flock(files->log_fd, LOCK_EX | LOCK_NB) < 0) goto fail;

    return 0;

fail:
    error = errno;
    persistence_close_files(files);
    errno = error;
    return -1;
}

// 恢复过程可能已截断旧增量。以文件当前大小为准，确保后续 SAVE 不遗漏重启前的写入。
int persistence_finish_restore(const struct persistence_files *files, uint64_t *log_bytes) {
    struct stat st;
    if (fstat(files->log_fd, &st) < 0 || persistence_sync_fd(files->dir_fd) < 0) return -1;
    *log_bytes = st.st_size;
    return 0;
}

// 循环写完指定字节。短写只推进已写入的长度，失败时文件中可能已有部分数据。
int persistence_write_all(int fd, const char *buffer, size_t size) {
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

// 读取整个普通文件。返回原始字节和长度，不补字符串结束符，空文件不分配内存。
int persistence_read_all(int fd, char **out_buf, size_t *out_len) {
    // 1. 获取文件大小并防溢出，按需分配精确容量。
    struct stat st;
    if (fstat(fd, &st) < 0) return -1;
    if (st.st_size < 0 || (uint64_t)st.st_size > SIZE_MAX) {
        errno = EOVERFLOW;
        return -1;
    }
    size_t cap = (size_t)st.st_size;
    char *buf = cap > 0 ? malloc(cap) : NULL;
    if (cap > 0 && !buf) return -1;

    // 2. 循环读满预期长度；提前遇到 EOF 说明快照不完整，释放缓冲并报 EIO。
    size_t total = 0;
    while (total < cap) {
        ssize_t n = read(fd, buf + total, cap - total);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            free(buf);
            if (n == 0) errno = EIO;
            return -1;
        }
        total += (size_t)n;
    }
    *out_buf = buf;
    *out_len = total;
    return 0;
}

// 持久化入口。只在这里管理单实例状态、回调寿命和自动保存策略。

#ifndef KVS_SNAPSHOT_INCRE_THRESHOLD
#define KVS_SNAPSHOT_INCRE_THRESHOLD (32UL * 1024 * 1024)
#endif

#ifndef KVS_SNAPSHOT_INTERVAL_SEC
#define KVS_SNAPSHOT_INTERVAL_SEC 60
#endif

#ifndef KVS_SNAPSHOT_DIRTY_THRESHOLD
#define KVS_SNAPSHOT_DIRTY_THRESHOLD 100
#endif

// 持久化模块全局运行态（单实例）：init 取得目录/日志锁后仍不能追加，restore 成功后才将 ready 置为真。
static struct {
    struct persistence_files files;
    kvs_persistence_callbacks_t callbacks;  // init 时拷贝的导出/回放回调及默认在线数据集指针（不拥有 dataset）
    uint64_t log_bytes;                     // 当前增量日志总字节数（包含重启前保留的未合并增量）
    uint64_t dirty_count;                   // 本次启动或上次快照后成功追加的写命令条数
    time_t last_save;                       // 上次快照完成（或启动恢复完成）的时间戳，用于周期自动保存
    bool ready;                             // 是否处于可安全追加和触发快照的就绪态
} state = {.files = {.dir_fd = -1, .log_fd = -1}};

// 确定数据目录并依次锁定目录与增量日志。失败时释放本次取得的资源，保留原始 errno。
int kvs_persistence_init(const char *directory, const kvs_persistence_callbacks_t *callbacks) {
    // 防止重复初始化，并校验必填回调与非空目录参数。
    if (state.files.dir_fd >= 0) {
        errno = EBUSY;
        return -1;
    }
    if (!callbacks || !callbacks->export_records || !callbacks->apply_record ||
        (directory && !*directory)) {
        errno = EINVAL;
        return -1;
    }
    if (persistence_open_files(&state.files, directory) < 0) return -1;
    state.callbacks = *callbacks;
    return 0;
}

// 关闭日志和目录以释放锁，清空借用的回调上下文。这里不会自动生成快照。
void kvs_persistence_shutdown(void) {
    persistence_close_files(&state.files);
    state.callbacks = (kvs_persistence_callbacks_t){0};
    state.ready = false;
}

// 开启新的统计周期。启动时保留尚未合并的增量字节，成功提交后从零开始。
static void reset_save_counters(uint64_t log_bytes) {
    state.log_bytes = log_bytes;
    state.dirty_count = 0;
    state.last_save = time(NULL);
}

// 启动恢复顺序：回放正式快照 -> 处理未完成的快照提交 -> 回放剩余增量 -> 进入 ready 状态。
// 失败时内存可能只恢复了一部分，调用方须丢弃数据集并 shutdown。
int kvs_persistence_restore(void) {
    const struct persistence_files *files = &state.files;
    if (files->log_fd < 0 || state.ready) return -1;
    kvs_apply_fn apply = state.callbacks.apply_record;
    void *dataset = state.callbacks.dataset;

    // 1. 先回放正式快照并处理残留 pending 标记（若上次 rename 已完成则自动清理旧增量）。
    if (snapshot_restore(files, apply, dataset) < 0) return -1;

    // 2. 回放尚未合入快照的增量日志 incre.log。
    if (persistence_replay_records(files->log_fd, KVS_INCREMENT_FILE, apply, dataset) < 0) return -1;

    // 3. 同步目录项并读取剩余增量大小，重置统计周期后置位 ready 允许在线写入。
    uint64_t remaining;
    if (persistence_finish_restore(files, &remaining) < 0) return -1;
    reset_save_counters(remaining);
    state.ready = true;
    return 0;
}

// 把已执行的写命令追加到增量日志。成功表示 write 完成，这里不逐条执行 fsync。
int kvs_persistence_append(const char *command, const char *key, const char *value) {
    if (!state.ready) {
        errno = EBADF;
        return -1;
    }
    kvs_record_t record = {command, key, value};
    size_t written;
    if (persistence_write_record(state.files.log_fd, &record, &written) < 0) {
        // 尾部可能停在半条记录中间，禁止后续追加或用新快照掩盖错误。
        state.ready = false;
        return -1;
    }
    state.log_bytes += written;
    ++state.dirty_count;
    return 0;
}

// 发布前失败保留统计以便重试。发布后清理失败时封锁写入，避免新记录在重启时被截断。
static enum kvs_snapshot_result update_after_commit(enum kvs_snapshot_result result) {
    if (result == KVS_SNAPSHOT_OK) reset_save_counters(0);
    if (result == KVS_SNAPSHOT_RESTART_REQUIRED) state.ready = false;
    return result;
}

// 将在线数据集整理为快照。当前增量为空时，已有快照就代表完整状态。
enum kvs_snapshot_result kvs_persistence_save_snapshot(void) {
    if (!state.ready) return KVS_SNAPSHOT_ERROR;
    if (!state.log_bytes) return KVS_SNAPSHOT_OK;
    enum kvs_snapshot_result result = snapshot_save(&state.files, &state.callbacks);
    return update_after_commit(result);
}

// 安装上游的完整快照。即使本地没有增量，也要允许对方用空快照清空本地数据。
enum kvs_snapshot_result kvs_persistence_install_snapshot(
    const char *data, size_t length, void *staging_dataset) {
    // 校验参数并禁止直接向在线数据集回放，确保校验失败时不污染线上数据。
    if (!state.ready || (length && !data) || !staging_dataset ||
        staging_dataset == state.callbacks.dataset)
        return KVS_SNAPSHOT_ERROR;
    enum kvs_snapshot_result result = snapshot_install(
        &state.files, data, length, state.callbacks.apply_record, staging_dataset);
    return update_after_commit(result);
}

// 先把尚未合并的增量保存到快照，再读出文件。读失败不会撤销已经提交的快照。
enum kvs_snapshot_result kvs_persistence_export_snapshot(char **data, size_t *length) {
    if (!data || !length) return KVS_SNAPSHOT_ERROR;
    *data = NULL;
    *length = 0;

    // 1. 先合并当前增量日志，确保磁盘上的 snapshot.log 与内存状态一致。
    enum kvs_snapshot_result result = kvs_persistence_save_snapshot();
    if (result != KVS_SNAPSHOT_OK) return result;

    // 2. 以只读方式打开正式快照并整文件读入内存，成功后由调用方 free(*data)。
    if (snapshot_read(state.files.dir_fd, data, length) < 0) return KVS_SNAPSHOT_ERROR;
    return KVS_SNAPSHOT_OK;
}

// 事件循环定期调用。增量达到字节阈值立即保存，否则写入次数和时间间隔须同时达标。
enum kvs_snapshot_result kvs_persistence_tick(void) {
    if (!state.ready) return KVS_SNAPSHOT_ERROR;
    time_t now = time(NULL);
    if (state.log_bytes >= KVS_SNAPSHOT_INCRE_THRESHOLD ||
        (state.dirty_count >= KVS_SNAPSHOT_DIRTY_THRESHOLD && now != (time_t)-1 &&
         difftime(now, state.last_save) >= KVS_SNAPSHOT_INTERVAL_SEC))
        return kvs_persistence_save_snapshot();
    return KVS_SNAPSHOT_OK;
}
