// 进程只有一个服务实例。存储、复制和网络的启动顺序及停机策略集中在这里。
#include "kvs_server.h"
#include "storage/kvs_storage.h"
#include "replication/kvs_replication.h"
#include <signal.h>
#include <string.h>
#include <time.h>

// 进程级服务运行态：记录停机信号标志与从节点连向上游主节点的重连上下文。
static volatile sig_atomic_t stopping;  // 收到 SIGINT/SIGTERM 后置 1，驱动事件循环优雅退出
static const char *upstream_host;       // 上游主节点地址（NULL 表示当前实例为主节点）
static unsigned short upstream_port;    // 上游主节点监听端口
static struct connection *upstream;     // 当前连向上游主节点的连接句柄（未连上或断开时为 NULL）
static time_t retry_at;                 // 下次允许重试连接主节点的单调时钟秒数（限流防止忙重试）

// 信号处理器不做文件 IO，仅置位 stopping，等待本批命令处理完毕后再安全落盘并退出。
static void request_stop(int signo) {
    (void)signo;
    stopping = 1;
}

// 上游连接关闭回调：仅清空连接指针，不重置复制序号，便于下次重连继续断点续传。
static void upstream_closed(void) { upstream = NULL; }

// 事件循环每轮结束后的周期维护回调：返回 false 通知网络层退出主循环。
static bool maintain_server(void) {
    // 1. 若已收到停机信号，立即通知网络层跳出循环进入收尾保存阶段。
    if (stopping) return false;

    // 2. 驱动存储层检查自动快照触发条件（按增量字节阈值或时间+脏写次数阈值）。
    kvs_storage_tick();

    // 3. 从节点若当前未连上主节点，则按 1 秒间隔限流发起非阻塞重连（CLOCK_MONOTONIC 不受系统校时影响）。
    if (upstream_host && !upstream) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec >= retry_at) {
            retry_at = now.tv_sec + 1;
            upstream = network_connect(upstream_host, upstream_port, upstream_closed);
        }
    }
    return true;
}

// 服务总控入口：校验参数 -> 注册停机信号 -> 恢复存储 -> 初始化复制 -> 运行网络循环 -> 停机落盘与逆序清理。
int kvs_server_run(unsigned short port, const char *directory, const char *host,
                   unsigned short master_port) {
    // 1. 校验从节点上游参数（非空、长度合法且端口有效），并保存主节点目标供重连使用。
    if (host && (!*host || strlen(host) >= 256 || !master_port)) return -1;
    upstream_host = host;
    upstream_port = master_port;

    // 2. 捕获 SIGINT（Ctrl+C）和 SIGTERM（优雅停机信号），统一交由 request_stop 置位退出标志。
    struct sigaction action = {.sa_handler = request_stop};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGINT, &action, NULL) < 0 || sigaction(SIGTERM, &action, NULL) < 0) return -1;

    // 3. 启动存储层：独占数据目录锁、初始化引擎并回放本地快照和增量日志（必须在开放网络前完成）。
    if (kvs_storage_start(directory) < 0) return -1;

    // 4. 组装复制层所需的存储回调（导出快照、安装全量快照、回放增量写），按角色初始化主/从复制模块。
    const struct kvs_repl_storage storage = {
        .export_snapshot = kvs_storage_export_snapshot,
        .install_snapshot = kvs_storage_install_snapshot,
        .apply_write = kvs_storage_apply_replicated_write,
    };
    kvs_repl_init(host != NULL, storage);
    
    // 5. 组装网络层生命周期回调（建连/收包/断连/周期维护），启动选定的网络事件循环（阻塞至停机）。
    const struct network_callbacks callbacks = {
        .open = session_open,
        .receive = session_receive,
        .close = session_close,
        .maintain = maintain_server,
    };
    int result = network_run(port, &callbacks);

    // 6. 优雅停机收尾：此时所有会话已解绑，安全执行最后一次全量快照，再逆序关闭复制与存储释放目录锁。
    if (stopping && kvs_storage_save_snapshot() < 0) result = -1;
    kvs_repl_shutdown();
    kvs_storage_stop();
    return result;
}
