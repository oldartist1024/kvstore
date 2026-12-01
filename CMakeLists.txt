cmake_minimum_required(VERSION 3.18)
project(KVStore LANGUAGES C)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_BINARY_DIR)
    message(FATAL_ERROR "Use an out-of-source build: cmake -S . -B build")
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

find_package(Threads REQUIRED)
find_path(LIBURING_INCLUDE_DIR NAMES liburing.h REQUIRED)
find_library(LIBURING_LIBRARY NAMES uring REQUIRED)

# 复用 NtyCo 的核心库目标，跳过会生成示例程序的顶层构建。
add_subdirectory(NtyCo/core)
# 保留 NtyCo 原 Makefile 对协程上下文切换代码使用的优化选项。
target_compile_options(nty_core PRIVATE -O3)
target_include_directories(nty_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/NtyCo/core")
target_link_libraries(nty_core PUBLIC Threads::Threads ${CMAKE_DL_LIBS})

add_executable(kvstore
    main.c
    kvstore.c
    reactor.c
    proactor.c
    ntyco.c
    kvs_array.c
    kvs_rbtree.c
    kvs_hash.c
    kvs_skiptable.c
    kvs_persistence.c
    kvs_log_parse.c
)
target_include_directories(kvstore PRIVATE "${LIBURING_INCLUDE_DIR}")
target_link_libraries(kvstore PRIVATE nty_core "${LIBURING_LIBRARY}")

add_executable(testcase tests/testcase.c)

# 独立协议库只处理 RESP 字节，后续网络和日志解析复用同一接口。
add_library(kvs_resp STATIC kvs_resp.c)
target_include_directories(kvs_resp PUBLIC .)

# 服务端的网络请求与持久化统一复用 RESP 编解码。
target_link_libraries(kvstore PRIVATE kvs_resp)
target_link_libraries(testcase PRIVATE kvs_resp)
