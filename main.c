// KVStore 进程入口。解析命令行，将配置交给服务层。
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "server/kvs_server.h"

#define DEFAULT_PORT 28888

// 解析十进制端口，拒绝尾部杂字符和超出 1 到 65535 的值。失败时不修改 out。
static int parse_port(const char *str, unsigned short *out) {
	if (!str || str[0] == '\0') return -1;
	char *end = NULL;
	errno = 0;
	unsigned long val = strtoul(str, &end, 10);
	if (errno != 0 || !end || *end != '\0' || val == 0 || val > 65535) return -1;
	*out = (unsigned short)val;
	return 0;
}

// 把当前程序支持的启动参数写到标准错误，供帮助和参数错误共用。
static void print_usage(const char *prog) {
	fprintf(stderr,
	        "Usage: %s [--port <port>] [--replicaof <host> <port>] "
	        "[--data-dir <dir>]\n",
	        prog);
}

// 解析启动参数，恢复本地数据，按角色初始化复制与网络服务，退出时逆序释放资源。
int main(int argc, char *argv[]) {
	// 1. 解析命令行启动参数（默认主节点监听 28888，未传 --data-dir 时由持久化层决定目录）。
	unsigned short port = DEFAULT_PORT;
	const char *master_host = NULL;
	unsigned short master_port = 0;
	const char *data_dir = NULL;

	// 从 argv[1] 开始逐个解析命令行参数（argv[0] 是程序本身的路径）
	for (int i = 1; i < argc; ++i) {
		if (strcmp(argv[i], "--port") == 0) {
			// --port 后必须紧跟 1 个合法端口号（1~65535），++i 跳过参数名直接读取后面的端口值
			if (i + 1 >= argc || parse_port(argv[++i], &port) < 0) {
				print_usage(argv[0]);
				return EXIT_FAILURE;
			}
		} else if (strcmp(argv[i], "--replicaof") == 0) {
			// --replicaof 后必须紧跟 2 个参数：<主机IP> <主机端口>，先检查剩余参数是否够 2 个
			if (i + 2 >= argc) {
				print_usage(argv[0]);
				return EXIT_FAILURE;
			}
			master_host = argv[++i]; // 读取第 1 个参数：主机 IP/域名（只要非 NULL，后续就会以从节点模式启动）
			if (parse_port(argv[++i], &master_port) < 0) { // 读取并校验第 2 个参数：主机端口
				print_usage(argv[0]);
				return EXIT_FAILURE;
			}
		} else if (strcmp(argv[i], "--data-dir") == 0) {
			// --data-dir 后必须紧跟 1 个目录路径，用于隔离单机多实例时的快照和日志目录
			if (i + 1 >= argc) {
				print_usage(argv[0]);
				return EXIT_FAILURE;
			}
			data_dir = argv[++i];
		} else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
			// 打印帮助信息后正常退出
			print_usage(argv[0]);
			return EXIT_SUCCESS;
		} else {
			// 遇到任何未识别的非法参数，打印用法提示并报错退出
			print_usage(argv[0]);
			return EXIT_FAILURE;
		}
	}

	return kvs_server_run(port, data_dir, master_host, master_port) == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
