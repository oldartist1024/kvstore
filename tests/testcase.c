/*
 * 文件职责：KV Server 的 TCP 客户端测试程序。
 *
 * 通过命令行传入 server IP、端口和测试模式，建立一条 TCP 连接，
 * 顺序发送 SET/GET/MOD/DEL/EXIST 等命令，并比较服务端响应是否符合预期。
 * *_1w 函数循环执行一万轮操作并统计总耗时/QPS；这属于单连接顺序压测，
 * 不是多客户端并发测试，也没有统计 P95、错误率或吞吐分布。
 */

#include <errno.h>
#include <time.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <arpa/inet.h>
#include <sys/time.h>
#include <unistd.h>

#include "kvs_resp.h"


#define MAX_MSG_LENGTH		1024
#define TIME_SUB_MS(tv1, tv2)  ((tv1.tv_sec - tv2.tv_sec) * 1000 + (tv1.tv_usec - tv2.tv_usec) / 1000)


// 测试程序只使用一条连接，缓冲读取可能在同一次接收中取得多条响应。
static FILE *response_stream;

// 发送完整的 RESP 字节，调用方负责编码。
static void send_msg(int connfd, const char *msg, size_t length) {
	while (length > 0) {
		ssize_t sent = send(connfd, msg, length, MSG_NOSIGNAL);
		if (sent < 0 && errno == EINTR) continue;
		if (sent <= 0) {
			perror("send");
			exit(1);
		}
		msg += sent;
		length -= sent;
	}
}

// 逐字节核对完整 RESP 帧，遇到首个差异就退出，避免短错误响应导致等待剩余字节。
static void check_reply(const char *expected, const char *name, int verbose) {
	for (size_t i = 0; expected[i]; ++i) {
		int actual = fgetc(response_stream);
		if (actual == (unsigned char)expected[i]) continue;
		fprintf(stderr, "FAIL %s at byte %zu: expected 0x%02x, got %d\n",
		        name, i, (unsigned char)expected[i], actual);
		exit(EXIT_FAILURE);
	}
	if (verbose) printf("PASS %s\n", name);
}

// 直接传字段长度，允许空值、空格和内嵌 NUL 进入服务端校验。
static void check_args(int connfd, const kvs_resp_arg_t *args, size_t count,
                       const char *pattern, const char *casename, int verbose) {
	char *encoded;
	size_t encoded_length;
	if (kvs_resp_encode_command(args, count, &encoded, &encoded_length) < 0) {
		perror("encode test command");
		exit(1);
	}
	send_msg(connfd, encoded, encoded_length);
	free(encoded);
	check_reply(pattern, casename, verbose);
}

// 将现有测试中的简单命令字段编码为 RESP，再发送并检查响应。
static void check_response(int connfd, const char *msg, const char *pattern,
                           const char *casename, int verbose) {
	char request[MAX_MSG_LENGTH];
	int length = snprintf(request, sizeof(request), "%s", msg);
	if (length < 0 || (size_t)length >= sizeof(request)) {
		fprintf(stderr, "==> FAILED -> %s, request is too long\n", casename);
		exit(1);
	}
	kvs_resp_arg_t args[3];
	size_t count = 0;
	for (char *token = strtok(request, " "); token; token = strtok(NULL, " ")) {
		if (count == 3) {
			fprintf(stderr, "too many test arguments\n");
			exit(1);
		}
		args[count].data = token;
		args[count++].length = strlen(token);
	}
	check_args(connfd, args, count, pattern, casename, verbose);
}

// 一次提交十条 SSET，再依次读取响应，用 SGET 和 SDEL 验证及清理数据。
static void batch_testcase(int connfd) {
	char request[MAX_MSG_LENGTH];
	size_t length = 0;
	long pid = (long)getpid();
	for (int i = 0; i < 10; ++i) {
		char key[64], value[16];
		snprintf(key, sizeof(key), "batch-%ld-%d", pid, i);
		snprintf(value, sizeof(value), "%d", i);
		kvs_resp_arg_t args[] = {{"SSET", 4}, {key, strlen(key)}, {value, strlen(value)}};
		char *encoded;
		size_t encoded_length;
		if (kvs_resp_encode_command(args, 3, &encoded, &encoded_length) < 0) {
			perror("encode batch command");
			exit(1);
		}
		if (encoded_length > sizeof(request) - length) {
			free(encoded);
			fprintf(stderr, "batch request is too long\n");
			exit(1);
		}
		memcpy(request + length, encoded, encoded_length);
		length += encoded_length;
		free(encoded);
	}
	send_msg(connfd, request, length);
	for (int i = 0; i < 10; ++i) check_reply("+OK\r\n", "batch SSET", 1);

	for (int i = 0; i < 10; ++i) {
		char expected[16];
		snprintf(request, sizeof(request), "SGET batch-%ld-%d", pid, i);
		snprintf(expected, sizeof(expected), "$1\r\n%d\r\n", i);
		check_response(connfd, request, expected, "batch SGET", 1);

		snprintf(request, sizeof(request), "SDEL batch-%ld-%d", pid, i);
		check_response(connfd, request, "+OK\r\n", "batch SDEL", 1);
	}
}

// 发送单条文本用例并打印核对结果。含空格或二进制字段的请求直接使用 check_args。
static void testcase(int connfd, const char *msg, const char *pattern, const char *casename) {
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


// 在同一连接上重复执行数组操作，用固定响应检查每一轮结果。
void array_testcase_1w(int connfd) {

	int count = 10000;
	int i = 0;

	struct timeval tv_begin;
	gettimeofday(&tv_begin, NULL);

	for (i = 0;i < count;i ++) {

		testcase(connfd, "SET Teacher King", "+OK\r\n", "SET-Teacher");
		testcase(connfd, "GET Teacher", "$4\r\nKing\r\n", "GET-Teacher");
		testcase(connfd, "MOD Teacher Darren", "+OK\r\n", "MOD-Teacher");
		testcase(connfd, "GET Teacher", "$6\r\nDarren\r\n", "GET-Teacher");
		testcase(connfd, "EXIST Teacher", "+EXIST\r\n", "GET-Teacher");
		testcase(connfd, "DEL Teacher", "+OK\r\n", "DEL-Teacher");
		testcase(connfd, "GET Teacher", "$-1\r\n", "GET-Teacher");
		testcase(connfd, "MOD Teacher KING", "-ERR key does not exist\r\n", "MOD-Teacher");
		testcase(connfd, "EXIST Teacher", "+NO EXIST\r\n", "GET-Teacher");

	}

	struct timeval tv_end;
	gettimeofday(&tv_end, NULL);

	int time_used = TIME_SUB_MS(tv_end, tv_begin); // ms

	printf("array testcase --> time_used: %d, qps: %d\n", time_used, 90000 * 1000 / time_used);

}


/* 红黑树引擎顺序执行 10000 轮基础 CRUD/EXIST 用例。 */
void rbtree_testcase_1w(int connfd) {

	int count = 10000;
	int i = 0;

	struct timeval tv_begin;
	gettimeofday(&tv_begin, NULL);

	for (i = 0;i < count;i ++) {

		testcase(connfd, "RSET Teacher King", "+OK\r\n", "RSET-Teacher");
		testcase(connfd, "RGET Teacher", "$4\r\nKing\r\n", "RGET-King-Teacher");
		testcase(connfd, "RMOD Teacher Darren", "+OK\r\n", "RMOD-D-Teacher");
		testcase(connfd, "RGET Teacher", "$6\r\nDarren\r\n", "RGET-Darren-Teacher");
		testcase(connfd, "REXIST Teacher", "+EXIST\r\n", "REXIST-Teacher");
		testcase(connfd, "RDEL Teacher", "+OK\r\n", "RDEL-Teacher");
		testcase(connfd, "RGET Teacher", "$-1\r\n", "RGET-K-Teacher");
		testcase(connfd, "RMOD Teacher KING", "-ERR key does not exist\r\n", "RMOD-K-Teacher");
		testcase(connfd, "REXIST Teacher", "+NO EXIST\r\n", "REXIST-Teacher");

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
		testcase(connfd, cmd, "+OK\r\n", "RSET-Teacher");
	}

	for (i = 0;i < count;i ++) {

		char cmd[128] = {0};
		snprintf(cmd, 128, "RGET Teacher%d", i);

		char result[128] = {0};
		snprintf(result, 128, "$%d\r\nKing%d\r\n", snprintf(NULL, 0, "King%d", i), i);
		
		testcase(connfd, cmd, result, "RGET-King-Teacher");
	}

	for (i = 0;i < count;i ++) {

		char cmd[128] = {0};
		snprintf(cmd, 128, "RMOD Teacher%d King%d", i, i);
		testcase(connfd, cmd, "+OK\r\n", "RGET-King-Teacher");
	}

	struct timeval tv_end;
	gettimeofday(&tv_end, NULL);

	int time_used = TIME_SUB_MS(tv_end, tv_begin); // ms

	printf("rbtree testcase --> time_used: %d, qps: %d\n", time_used, 30000 * 1000 / time_used);

}

/* 基础操作、重复插入、删除后的查询及相邻节点。 */
void skiptable_testcase(int connfd) {
	testcase(connfd, "SSET skip:b King", "+OK\r\n", "SSET-b");
	testcase(connfd, "SSET skip:a Alice", "+OK\r\n", "SSET-a");
	testcase(connfd, "SSET skip:c Carol", "+OK\r\n", "SSET-c");
	testcase(connfd, "SSET skip:b Other", "-ERR key already exists\r\n", "SSET-duplicate");
	testcase(connfd, "SGET skip:b", "$4\r\nKing\r\n", "SGET-original");
	testcase(connfd, "SMOD skip:b Darren", "+OK\r\n", "SMOD-b");
	testcase(connfd, "SGET skip:b", "$6\r\nDarren\r\n", "SGET-modified");
	testcase(connfd, "SEXIST skip:b", "+EXIST\r\n", "SEXIST-b");
	testcase(connfd, "SDEL skip:b", "+OK\r\n", "SDEL-b");
	testcase(connfd, "SGET skip:b", "$-1\r\n", "SGET-deleted");
	testcase(connfd, "SMOD skip:b Other", "-ERR key does not exist\r\n", "SMOD-missing");
	testcase(connfd, "SDEL skip:b", "-ERR key does not exist\r\n", "SDEL-missing");
	testcase(connfd, "SEXIST skip:b", "+NO EXIST\r\n", "SEXIST-missing");
	testcase(connfd, "SGET skip:a", "$5\r\nAlice\r\n", "SGET-left");
	testcase(connfd, "SGET skip:c", "$5\r\nCarol\r\n", "SGET-right");
	testcase(connfd, "SDEL skip:a", "+OK\r\n", "SDEL-a");
	testcase(connfd, "SDEL skip:c", "+OK\r\n", "SDEL-c");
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
		check_response(connfd, cmd, "+OK\r\n", cmd, 0);
	}

	for (int i = 0; i < count; ++i) {
		snprintf(cmd, sizeof(cmd), "SGET skip:bench:%d", i);
		snprintf(expected, sizeof(expected), "$%d\r\nvalue%d\r\n",
		         snprintf(NULL, 0, "value%d", i), i);
		check_response(connfd, cmd, expected, cmd, 0);
	}

	for (int i = 0; i < count; ++i) {
		snprintf(cmd, sizeof(cmd), "SDEL skip:bench:%d", i);
		check_response(connfd, cmd, "+OK\r\n", cmd, 0);
	}

	gettimeofday(&tv_end, NULL);
	int time_used = TIME_SUB_MS(tv_end, tv_begin);
	double qps = time_used > 0 ? 3.0 * count * 1000 / time_used : 0.0;
	printf("skiptable testcase --> requests: %d, time_used: %d ms, qps: %.0f\n",
		3 * count, time_used, qps);
}

// 每个引擎独立执行相同的操作序列。NULL 表示省略 value，空串是合法的第三个参数。
static void test_engine(int fd, const char *prefix) {
	static const struct {
		const char *op;
		const char *value;
		const char *reply;
		const char *name;
	} cases[] = {
		{"GET",   NULL,    "$-1\r\n", "missing key"},
		{"EXIST", NULL,    "+NO EXIST\r\n", "missing key"},
		{"SET",   "King",  "+OK\r\n", "insert"},
		{"GET",   NULL,    "$4\r\nKing\r\n", "read"},
		{"EXIST", NULL,    "+EXIST\r\n", "present"},
		{"SET",   "Alice", "-ERR key already exists\r\n", "duplicate"},
		{"GET",   NULL,    "$4\r\nKing\r\n", "duplicate preserves value"},
		{"MOD",   "",      "+OK\r\n", "empty value"},
		{"GET",   NULL,    "$0\r\n\r\n", "empty is not null"},
		{"MOD",   "a b\r\nc", "+OK\r\n", "spaces and CRLF"},
		{"GET",   NULL,    "$6\r\na b\r\nc\r\n", "read multiline value"},
		{"DEL",   NULL,    "+OK\r\n", "delete"},
		{"GET",   NULL,    "$-1\r\n", "after delete"},
		{"DEL",   NULL,    "-ERR key does not exist\r\n", "already deleted"},
		{"MOD",   "Bob",   "-ERR key does not exist\r\n", "missing key"},
	};

	// 只替换引擎前缀，预期的 RESP 字节由用例表独立给出，避免复用服务端的响应规则。
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
		char command[16];
		int n = snprintf(command, sizeof(command), "%s%s", prefix, cases[i].op);
		if (n < 0 || (size_t)n >= sizeof(command)) exit(EXIT_FAILURE);
		const char *value = cases[i].value;
		kvs_resp_arg_t args[] = {
			{command, (size_t)n}, {"test:key", 8}, {value, value ? strlen(value) : 0}
		};
		char label[96];
		snprintf(label, sizeof(label), "%s %s", command, cases[i].name);
		check_args(fd, args, value ? 3 : 2, cases[i].reply, label, 1);
	}
}

// 同一键在四个引擎同时存在。删除数组中的键后，其余三个值仍应可读。
static void test_engine_isolation(int fd) {
	testcase(fd, "SET iso:key A", "+OK\r\n", "SET");
	testcase(fd, "RSET iso:key R", "+OK\r\n", "RSET");
	testcase(fd, "HSET iso:key H", "+OK\r\n", "HSET");
	testcase(fd, "SSET iso:key S", "+OK\r\n", "SSET");
	testcase(fd, "GET iso:key", "$1\r\nA\r\n", "GET isolated");
	testcase(fd, "DEL iso:key", "+OK\r\n", "DEL");
	testcase(fd, "GET iso:key", "$-1\r\n", "GET deleted");
	testcase(fd, "RGET iso:key", "$1\r\nR\r\n", "RGET isolated");
	testcase(fd, "HGET iso:key", "$1\r\nH\r\n", "HGET isolated");
	testcase(fd, "SGET iso:key", "$1\r\nS\r\n", "SGET isolated");
	testcase(fd, "RDEL iso:key", "+OK\r\n", "RDEL");
	testcase(fd, "HDEL iso:key", "+OK\r\n", "HDEL");
	testcase(fd, "SDEL iso:key", "+OK\r\n", "SDEL");
}

// 检查大小写、参数数量和内嵌 NUL，最后再查询一次以确认被拒绝的写入没有留下数据。
static void test_invalid_commands(int fd) {
	const char *error = "-ERR unknown command or wrong argument count\r\n";
	const char *requests[] = {
		"UNKNOWN", "get test:key", "GET", "SET test:key", "RGET key extra",
		"HMOD key", "SDEL", "EXIST key extra", "SAVE extra"
	};
	for (size_t i = 0; i < sizeof(requests) / sizeof(requests[0]); ++i)
		testcase(fd, requests[i], error, requests[i]);

	kvs_resp_arg_t extra[] = {{"SET", 3}, {"test:key", 8}, {"a", 1}, {"b", 1}};
	check_args(fd, extra, 4, error, "SET extra argument", 1);

	kvs_resp_arg_t nul[] = {{"SET", 3}, {"test:key", 8}, {"a\0b", 3}};
	check_args(fd, nul, 3, "-ERR embedded NUL is not supported\r\n", "SET with NUL", 1);
	testcase(fd, "GET test:key", "$-1\r\n", "invalid writes leave no key");
}

// 模式 7 在空测试实例上运行，覆盖普通命令和连接连续处理多条请求的行为。
static void run_regression(int fd) {
	test_engine(fd, "");
	test_engine(fd, "R");
	test_engine(fd, "H");
	test_engine(fd, "S");
	skiptable_testcase(fd);
	test_engine_isolation(fd);
	test_invalid_commands(fd);
	batch_testcase(fd);
	testcase(fd, "SAVE", "+OK\r\n", "SAVE");
	puts("All regression tests passed.");
}


// 同机压测时可传入服务端 PID。读取服务端 RSS 和匿名驻留内存，排除客户端开销。
static void report_server_memory(int pid) {
	if (!pid) return;
	char path[64], line[128];
	snprintf(path, sizeof(path), "/proc/%d/smaps_rollup", pid);
	FILE *fp = fopen(path, "r");
	if (!fp) {
		perror(path);
		exit(EXIT_FAILURE);
	}
	long rss = -1, anon = -1;
	while (fgets(line, sizeof(line), fp)) {
		sscanf(line, "Rss: %ld", &rss);
		sscanf(line, "Anonymous: %ld", &anon);
	}
	fclose(fp);
	if (rss < 0 || anon < 0) {
		fprintf(stderr, "missing memory counters in %s\n", path);
		exit(EXIT_FAILURE);
	}
	printf(" RSS=%ldKiB Anonymous=%ldKiB", rss, anon);
}

// 模式 8 在独立空库运行。每批 16 条，固定 10 字节 key 和 8 字节 value。
// 两次写入使用同一批 key，观察删除后内存块的复用。最后一轮删除清理测试数据。
static void rbtree_small_objects(int fd, int pid) {
	const int count = 100000, batch = 16;
	const char *phases[] = {"insert", "delete", "refill", "cleanup"};
	printf("baseline");
	report_server_memory(pid);
	puts("");
	for (int phase = 0; phase < 4; ++phase) {
		int insert = phase % 2 == 0;
		const char *cmd = insert ? "RSET" : "RDEL";
		struct timespec start, end;
		clock_gettime(CLOCK_MONOTONIC, &start);
		for (int i = 0; i < count; i += batch) {
			char request[MAX_MSG_LENGTH];
			size_t length = 0;
			int n = count - i < batch ? count - i : batch;
			for (int j = 0; j < n; ++j) {
				char key[32];
				snprintf(key, sizeof(key), "mp%08d", i + j);
				kvs_resp_arg_t args[] = {{cmd, 4}, {key, strlen(key)}, {"12345678", 8}};
				char *encoded;
				size_t len;
				if (kvs_resp_encode_command(args, insert ? 3 : 2, &encoded, &len) < 0) {
					perror("encode benchmark command");
					exit(EXIT_FAILURE);
				}
				if (len > sizeof(request) - length) {
					free(encoded);
					fprintf(stderr, "benchmark batch too long\n");
					exit(EXIT_FAILURE);
				}
				memcpy(request + length, encoded, len);
				length += len;
				free(encoded);
			}
			send_msg(fd, request, length);
			for (int j = 0; j < n; ++j) check_reply("+OK\r\n", cmd, 0);
		}
		clock_gettime(CLOCK_MONOTONIC, &end);
		double seconds = end.tv_sec - start.tv_sec + (end.tv_nsec - start.tv_nsec) / 1e9;
		printf("%s count=%d seconds=%.6f QPS=%.0f", phases[phase], count, seconds, count / seconds);
		report_server_memory(pid);
		puts("");
		fflush(stdout);
	}
}

int main(int argc, char *argv[]) {

	if (argc != 4 && !(argc == 5 && strcmp(argv[3], "8") == 0)) {
		fprintf(stderr, "usage: %s ip port mode [server_pid for mode 8]\n", argv[0]);
		return -1;
	}

	char *ip = argv[1];
	int port = atoi(argv[2]);
	if (strlen(argv[3]) != 1 || argv[3][0] < '0' || argv[3][0] > '8') {
		fprintf(stderr, "mode must be 0..8\n");
		return EXIT_FAILURE;
	}
	int mode = argv[3][0] - '0';

	int pid = 0;
	if (argc == 5) {
		char *end;
		errno = 0;
		long value = strtol(argv[4], &end, 10);
		if (errno || *end || value <= 0 || value > INT_MAX) return EXIT_FAILURE;
		pid = (int)value;
	}

	int connfd = connect_tcpserver(ip, port);
	if (connfd < 0) return EXIT_FAILURE;
	response_stream = fdopen(connfd, "r");
	if (!response_stream) {
		perror("fdopen");
		close(connfd);
		return EXIT_FAILURE;
	}

	if (mode == 0) {
		rbtree_testcase_1w(connfd);
	} else if (mode == 1) {
		rbtree_testcase_3w(connfd);
	} else if (mode == 2) {
		array_testcase_1w(connfd);
	} else if (mode == 3) {
		test_engine(connfd, "H");
	} else if (mode == 4) {
		skiptable_testcase(connfd);
	} else if (mode == 5) {
		skiptable_testcase_3w(connfd);
	} else if (mode == 6) {
		batch_testcase(connfd);
	} else if (mode == 7) {
		run_regression(connfd);
	} else if (mode == 8) {
		rbtree_small_objects(connfd, pid);
	}

	fclose(response_stream);
	return 0;
	
}
