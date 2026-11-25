/*
 * 文件职责：KV Server 的 TCP 客户端测试程序。
 *
 * 通过命令行传入 server IP、端口和测试模式，建立一条 TCP 连接，
 * 顺序发送 SET/GET/MOD/DEL/EXIST 等命令，并比较服务端响应是否符合预期。
 * *_1w 函数循环执行一万轮操作并统计总耗时/QPS；这属于单连接顺序压测，
 * 不是多客户端并发测试，也没有统计 P95、错误率或吞吐分布。
 */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <arpa/inet.h>
#include <sys/time.h>


#define MAX_MSG_LENGTH		1024
#define TIME_SUB_MS(tv1, tv2)  ((tv1.tv_sec - tv2.tv_sec) * 1000 + (tv1.tv_usec - tv2.tv_usec) / 1000)


/* 发送一条测试命令。当前只调用一次 send，没有处理部分发送。 */
int send_msg(int connfd, char *msg, int length) {

	int res = send(connfd, msg, length, 0);
	if (res < 0) {
		perror("send");
		exit(1);
	}
	return res;
}

/* 接收一次响应。当前假设一次 recv 就能读到完整响应，未处理 TCP 字节流拆分。 */
int recv_msg(int connfd, char *msg, int length) {

	int res = recv(connfd, msg, length, 0);
	if (res < 0) {
		perror("recv");
		exit(1);
	}
	return res;

}




/* 校验单条响应。性能测试省略逐条 PASS 输出，失败时仍打印具体命令。 */
static void check_response(int connfd, char *msg, char *pattern, char *casename, int verbose) {

	if (!msg || !pattern || !casename) return ;

	send_msg(connfd, msg, strlen(msg));

	char result[MAX_MSG_LENGTH] = {0};
	recv_msg(connfd, result, MAX_MSG_LENGTH);

	if (strcmp(result, pattern) == 0) {
		if (verbose) printf("==> PASS ->  %s\n", casename);
	} else {
		printf("==> FAILED -> %s, '%s' != '%s' \n", casename, result, pattern);
		exit(1);
	}

}



void testcase(int connfd, char *msg, char *pattern, char *casename) {
	check_response(connfd, msg, pattern, casename, 1);
}

/* 创建 IPv4 TCP socket 并连接指定服务端。 */
int connect_tcpserver(const char *ip, unsigned short port) {

	int connfd = socket(AF_INET, SOCK_STREAM, 0);

	struct sockaddr_in server_addr;
	memset(&server_addr, 0, sizeof(struct sockaddr_in));

	server_addr.sin_family = AF_INET;
	server_addr.sin_addr.s_addr = inet_addr(ip);
	server_addr.sin_port = htons(port);

	if (0 !=  connect(connfd, (struct sockaddr*)&server_addr, sizeof(struct sockaddr_in))) {
		perror("connect");
		return -1;
	}
	
	return connfd;
	
}


void array_testcase(int connfd) {

	testcase(connfd, "SET Teacher King", "OK\r\n", "SET-Teacher");
	testcase(connfd, "GET Teacher", "King\r\n", "GET-Teacher");
	testcase(connfd, "MOD Teacher Darren", "OK\r\n", "MOD-Teacher");
	testcase(connfd, "GET Teacher", "Darren\r\n", "GET-Teacher");
	testcase(connfd, "EXIST Teacher", "EXIST\r\n", "GET-Teacher");
	testcase(connfd, "DEL Teacher", "OK\r\n", "DEL-Teacher");
	testcase(connfd, "GET Teacher", "NO EXIST\r\n", "GET-Teacher");
	testcase(connfd, "MOD Teacher KING", "NO EXIST\r\n", "MOD-Teacher");
	testcase(connfd, "EXIST Teacher", "NO EXIST\r\n", "GET-Teacher");

}

/* 数组引擎顺序执行 10000 轮，每轮 9 条命令；按 90000 次请求计算 QPS。 */
void array_testcase_1w(int connfd) {

	int count = 10000;
	int i = 0;

	struct timeval tv_begin;
	gettimeofday(&tv_begin, NULL);

	for (i = 0;i < count;i ++) {

		testcase(connfd, "SET Teacher King", "OK\r\n", "SET-Teacher");
		testcase(connfd, "GET Teacher", "King\r\n", "GET-Teacher");
		testcase(connfd, "MOD Teacher Darren", "OK\r\n", "MOD-Teacher");
		testcase(connfd, "GET Teacher", "Darren\r\n", "GET-Teacher");
		testcase(connfd, "EXIST Teacher", "EXIST\r\n", "GET-Teacher");
		testcase(connfd, "DEL Teacher", "OK\r\n", "DEL-Teacher");
		testcase(connfd, "GET Teacher", "NO EXIST\r\n", "GET-Teacher");
		testcase(connfd, "MOD Teacher KING", "NO EXIST\r\n", "MOD-Teacher");
		testcase(connfd, "EXIST Teacher", "NO EXIST\r\n", "GET-Teacher");

	}

	struct timeval tv_end;
	gettimeofday(&tv_end, NULL);

	int time_used = TIME_SUB_MS(tv_end, tv_begin); // ms

	printf("array testcase --> time_used: %d, qps: %d\n", time_used, 90000 * 1000 / time_used);

}


void rbtree_testcase(int connfd) {

	testcase(connfd, "RSET Teacher King", "OK\r\n", "RSET-Teacher");
	testcase(connfd, "RGET Teacher", "King\r\n", "RGET-King-Teacher");
	testcase(connfd, "RMOD Teacher Darren", "OK\r\n", "RMOD-D-Teacher");
	testcase(connfd, "RGET Teacher", "Darren\r\n", "RGET-Darren-Teacher");
	testcase(connfd, "REXIST Teacher", "EXIST\r\n", "REXIST-Teacher");
	testcase(connfd, "RDEL Teacher", "OK\r\n", "RDEL-Teacher");
	testcase(connfd, "RGET Teacher", "NO EXIST\r\n", "RGET-K-Teacher");
	testcase(connfd, "RMOD Teacher KING", "NO EXIST\r\n", "RMOD-K-Teacher");
	testcase(connfd, "REXIST Teacher", "NO EXIST\r\n", "REXIST-Teacher");

}

/* 红黑树引擎顺序执行 10000 轮基础 CRUD/EXIST 用例。 */
void rbtree_testcase_1w(int connfd) {

	int count = 10000;
	int i = 0;

	struct timeval tv_begin;
	gettimeofday(&tv_begin, NULL);

	for (i = 0;i < count;i ++) {

		testcase(connfd, "RSET Teacher King", "OK\r\n", "RSET-Teacher");
		testcase(connfd, "RGET Teacher", "King\r\n", "RGET-King-Teacher");
		testcase(connfd, "RMOD Teacher Darren", "OK\r\n", "RMOD-D-Teacher");
		testcase(connfd, "RGET Teacher", "Darren\r\n", "RGET-Darren-Teacher");
		testcase(connfd, "REXIST Teacher", "EXIST\r\n", "REXIST-Teacher");
		testcase(connfd, "RDEL Teacher", "OK\r\n", "RDEL-Teacher");
		testcase(connfd, "RGET Teacher", "NO EXIST\r\n", "RGET-K-Teacher");
		testcase(connfd, "RMOD Teacher KING", "NO EXIST\r\n", "RMOD-K-Teacher");
		testcase(connfd, "REXIST Teacher", "NO EXIST\r\n", "REXIST-Teacher");

	}

	struct timeval tv_end;
	gettimeofday(&tv_end, NULL);

	int time_used = TIME_SUB_MS(tv_end, tv_begin); // ms

	printf("rbtree testcase --> time_used: %d, qps: %d\n", time_used, 90000 * 1000 / time_used);
	
}


/* 红黑树批量测试：先插入 10000 个不同 key，再逐个查询，最后逐个修改。 */
void rbtree_testcase_3w(int connfd) {

	int count = 10000;
	int i = 0;

	struct timeval tv_begin;
	gettimeofday(&tv_begin, NULL);

	for (i = 0;i < count;i ++) {

		char cmd[128] = {0};
		snprintf(cmd, 128, "RSET Teacher%d King%d", i, i);
		testcase(connfd, cmd, "OK\r\n", "RSET-Teacher");
	}

	for (i = 0;i < count;i ++) {

		char cmd[128] = {0};
		snprintf(cmd, 128, "RGET Teacher%d", i);

		char result[128] = {0};
		snprintf(result, 128, "King%d\r\n", i);
		
		testcase(connfd, cmd, result, "RGET-King-Teacher");
	}

	for (i = 0;i < count;i ++) {

		char cmd[128] = {0};
		snprintf(cmd, 128, "RMOD Teacher%d King%d", i, i);
		testcase(connfd, cmd, "OK\r\n", "RGET-King-Teacher");
	}

	struct timeval tv_end;
	gettimeofday(&tv_end, NULL);

	int time_used = TIME_SUB_MS(tv_end, tv_begin); // ms

	printf("rbtree testcase --> time_used: %d, qps: %d\n", time_used, 30000 * 1000 / time_used);

}

void hash_testcase(int connfd) {

	testcase(connfd, "HSET Teacher King", "OK\r\n", "HSET-Teacher");
	testcase(connfd, "HGET Teacher", "King\r\n", "HGET-King-Teacher");
	testcase(connfd, "HMOD Teacher Darren", "OK\r\n", "HMOD-D-Teacher");
	testcase(connfd, "HGET Teacher", "Darren\r\n", "HGET-Darren-Teacher");
	testcase(connfd, "HEXIST Teacher", "EXIST\r\n", "HEXIST-Teacher");
	testcase(connfd, "HDEL Teacher", "OK\r\n", "HDEL-Teacher");
	testcase(connfd, "HGET Teacher", "NO EXIST\r\n", "HGET-K-Teacher");
	testcase(connfd, "HMOD Teacher KING", "NO EXIST\r\n", "HMOD-K-Teacher");
	testcase(connfd, "HEXIST Teacher", "NO EXIST\r\n", "HEXIST-Teacher");

}


/* 基础操作、重复插入、删除后的查询及相邻节点。 */
void skiptable_testcase(int connfd) {
	testcase(connfd, "SSET skip:b King", "OK\r\n", "SSET-b");
	testcase(connfd, "SSET skip:a Alice", "OK\r\n", "SSET-a");
	testcase(connfd, "SSET skip:c Carol", "OK\r\n", "SSET-c");
	testcase(connfd, "SSET skip:b Other", "EXIST\r\n", "SSET-duplicate");
	testcase(connfd, "SGET skip:b", "King\r\n", "SGET-original");
	testcase(connfd, "SMOD skip:b Darren", "OK\r\n", "SMOD-b");
	testcase(connfd, "SGET skip:b", "Darren\r\n", "SGET-modified");
	testcase(connfd, "SEXIST skip:b", "EXIST\r\n", "SEXIST-b");
	testcase(connfd, "SDEL skip:b", "OK\r\n", "SDEL-b");
	testcase(connfd, "SGET skip:b", "NO EXIST\r\n", "SGET-deleted");
	testcase(connfd, "SMOD skip:b Other", "NO EXIST\r\n", "SMOD-missing");
	testcase(connfd, "SDEL skip:b", "NO EXIST\r\n", "SDEL-missing");
	testcase(connfd, "SEXIST skip:b", "NO EXIST\r\n", "SEXIST-missing");
	testcase(connfd, "SGET skip:a", "Alice\r\n", "SGET-left");
	testcase(connfd, "SGET skip:c", "Carol\r\n", "SGET-right");
	testcase(connfd, "SDEL skip:a", "OK\r\n", "SDEL-a");
	testcase(connfd, "SDEL skip:c", "OK\r\n", "SDEL-c");
}

/* 单连接依次插入、查询和删除 10000 个不同的 key，共 30000 条请求。 */
void skiptable_testcase_3w(int connfd) {
	const int count = 10000;
	char cmd[128];
	char expected[128];
	struct timeval tv_begin, tv_end;
	gettimeofday(&tv_begin, NULL);

	for (int i = 0; i < count; ++i) {
		snprintf(cmd, sizeof(cmd), "SSET skip:bench:%d value%d", i, i);
		check_response(connfd, cmd, "OK\r\n", cmd, 0);
	}

	for (int i = 0; i < count; ++i) {
		snprintf(cmd, sizeof(cmd), "SGET skip:bench:%d", i);
		snprintf(expected, sizeof(expected), "value%d\r\n", i);
		check_response(connfd, cmd, expected, cmd, 0);
	}

	for (int i = 0; i < count; ++i) {
		snprintf(cmd, sizeof(cmd), "SDEL skip:bench:%d", i);
		check_response(connfd, cmd, "OK\r\n", cmd, 0);
	}

	gettimeofday(&tv_end, NULL);
	int time_used = TIME_SUB_MS(tv_end, tv_begin);
	double qps = time_used > 0 ? 3.0 * count * 1000 / time_used : 0.0;
	printf("skiptable testcase --> requests: %d, time_used: %d ms, qps: %.0f\n",
		3 * count, time_used, qps);
}

// testcase 192.168.243.131  2000
/* 参数：./testcase <server_ip> <port> <mode>；mode 选择不同引擎的测试集合。 */
int main(int argc, char *argv[]) {

	if (argc != 4) {
		printf("arg error\n");
		return -1;
	}

	char *ip = argv[1];
	int port = atoi(argv[2]);
	int mode = atoi(argv[3]);

	int connfd = connect_tcpserver(ip, port);

	// if (mode == 0) {
	// 	rbtree_testcase_1w(connfd);
	// } else if (mode == 1) {
	// 	rbtree_testcase_3w(connfd);
	// } else if (mode == 2) {
	// 	array_testcase_1w(connfd);
	// } else if (mode == 3) {
	// 	hash_testcase(connfd);
	// } else if (mode == 4) {
	// 	skiptable_testcase(connfd);
	// } else if (mode == 5) {
	// 	skiptable_testcase_3w(connfd);
	// }

	// testcase(connfd, "SSET teacher King", "OK\r\n", "SSET-b");
	testcase(connfd, "SGET teacher", "King\r\n", "SGET-right");
	return 0;
	
}



