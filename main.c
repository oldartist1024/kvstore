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

	// 防止上一次关闭后没有进行快照保存
	//恢复后整理快照，增量为空时由 save_snapshot() 直接跳过。
	save_snapshot();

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
