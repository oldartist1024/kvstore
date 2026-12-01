// KVStore 进程入口。负责启动顺序和退出清理。
#include <sys/stat.h>
#include <unistd.h>

#include "kvstore.h"
#include "kvs_persistence.h"
#define DEFAULT_PORT 28888
// 启动 KVStore。接收监听端口，在固定数据目录恢复快照和增量后开始监听。
int main(int argc, char *argv[]) {
	// if (argc != 2) {
	// 	fprintf(stderr, "Usage: %s <port>\n", argv[0]);
	// 	return EXIT_FAILURE;
	// }
	// //端口的设置
	// int port = atoi(argv[1]);
	//打开并独占数据目录
	int data_fd = lock_data_directory();
	if (data_fd < 0) {
		perror("Failed to lock data directory");
		return EXIT_FAILURE;
	}

	int status = EXIT_FAILURE;
	//初始化存储引擎
	if (init_kvengine() != 0) {
		fprintf(stderr, "Failed to initialize KV engines\n");
		goto cleanup;
	}
	//持久化数据恢复
	if (restore_data_files() < 0) goto cleanup;

	// 增量为空时，现有快照已是最终状态，无需再次扫描引擎。
	struct stat log_info;
	if (fstat(command_log.fd, &log_info) < 0) {
		perror("Failed to stat incremental log");
		goto cleanup;
	}
	//假设增量是非空的，则快照可能落后于增量，保存快照以便下次启动时直接加载。
	if (log_info.st_size > 0) save_snapshot();

#if (NETWORK_SELECT == NETWORK_REACTOR)
	reactor_start(DEFAULT_PORT, kvs_resp_protocol);
#elif (NETWORK_SELECT == NETWORK_PROACTOR)
	proactor_start(DEFAULT_PORT, kvs_resp_protocol);
#elif (NETWORK_SELECT == NETWORK_NTYCO)
	ntyco_start(DEFAULT_PORT, kvs_resp_protocol);
#endif

	status = EXIT_SUCCESS;

cleanup:
	//释放增量日志文件
	if (command_log.fd >= 0) kvs_persistence_close(&command_log);
	dest_kvengine();
	close(data_fd);
	return status;
}
