
# 主服务编译配置。当前依赖外部 NtyCo 目录/库和 liburing；压缩包未包含 NtyCo 子目录。
CC = gcc
FLAGS = -I ./NtyCo/core/ -L ./NtyCo/ -lntyco -lpthread -luring -ldl
# 主程序源文件；注意当前列表没有 reactor.c，因此选择 Reactor 时还需要把它加入构建目标。
SRCS = kvstore.c ntyco.c proactor.c kvs_array.c kvs_rbtree.c kvs_hash.c
# 独立的 TCP 功能/简单吞吐测试客户端。
TESTCASE_SRCS = testcase.c
TARGET = kvstore
# 外部协程库子目录；当前压缩包没有该目录，直接 make 会在此处失败。
SUBDIR = ./NtyCo/
TESTCASE = testcase

OBJS = $(SRCS:.c=.o)


all: $(SUBDIR) $(TARGET) $(TESTCASE)

$(SUBDIR): ECHO
	make -C $@

ECHO:
	@echo $(SUBDIR)

$(TARGET): $(OBJS) 
	$(CC) -o $@ $^ $(FLAGS)

$(TESTCASE): $(TESTCASE_SRCS)
	$(CC) -o $@ $^

%.o: %.c
	$(CC) $(FLAGS) -c $^ -o $@

clean: 
	rm -rf $(OBJS) $(TARGET) $(TESTCASE)


