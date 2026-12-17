cmake_minimum_required(VERSION 3.18)
project(KVStore LANGUAGES C)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_BINARY_DIR)
    message(FATAL_ERROR "Use an out-of-source build: cmake -S . -B build")
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

include(CTest)
option(KVS_PERSISTENCE_ONLY "Build persistence and its tests without server dependencies" OFF)
add_library(kvs_resp STATIC kvs_resp.c)
target_include_directories(kvs_resp PUBLIC .)
add_library(kvs_persistence STATIC
    persistence/kvs_persistence.c
    persistence/records.c
    persistence/snapshot.c
)
target_include_directories(kvs_persistence PUBLIC .)
target_link_libraries(kvs_persistence PRIVATE kvs_resp)

if(BUILD_TESTING)
    add_executable(kvs_persistence_test tests/kvs_persistence_test.c)
    target_link_libraries(kvs_persistence_test PRIVATE kvs_persistence)
    target_link_options(kvs_persistence_test PRIVATE "-Wl,--wrap=ftruncate" "-Wl,--wrap=linkat")
    add_test(NAME persistence COMMAND kvs_persistence_test)

    add_executable(kvs_records_test tests/kvs_records_test.c)
    target_link_libraries(kvs_records_test PRIVATE kvs_persistence)
    add_test(NAME records COMMAND kvs_records_test)
endif()
if(KVS_PERSISTENCE_ONLY)
    return()
endif()

# 复制核心只链接 RESP。socket、epoll 和存储适配由服务端提供。
add_library(kvs_replication STATIC
    replication/protocol.c
    replication/master.c
    replication/replica.c
)
target_link_libraries(kvs_replication PUBLIC kvs_resp)
if(BUILD_TESTING)
    add_executable(kvs_replication_test tests/kvs_replication_test.c)
    target_link_libraries(kvs_replication_test PRIVATE kvs_replication)
    add_test(NAME replication COMMAND kvs_replication_test)
endif()

# 每次只链接一种实现，公共接口由链接器检查，默认使用 epoll。
set(KVS_NETWORK "reactor" CACHE STRING "reactor, proactor or ntyco")
set_property(CACHE KVS_NETWORK PROPERTY STRINGS reactor proactor ntyco)
if(NOT KVS_NETWORK MATCHES "^(reactor|proactor|ntyco)$")
    message(FATAL_ERROR "Invalid KVS_NETWORK: ${KVS_NETWORK}")
endif()

add_executable(kvstore
    main.c
    server/server.c
    server/session.c
    network/connection.c
    network/${KVS_NETWORK}.c
    kvstore.c
    storage/array.c
    storage/rbtree.c
    storage/hash.c
    storage/skiptable.c
    storage/kvs_storage.c
    mempool/kvs_alloc.c
    mempool/kvs_mempool.c
)
target_link_libraries(kvstore PRIVATE kvs_replication)
if(KVS_NETWORK STREQUAL "proactor")
    find_path(LIBURING_INCLUDE_DIR NAMES liburing.h REQUIRED)
    find_library(LIBURING_LIBRARY NAMES uring REQUIRED)
    target_include_directories(kvstore PRIVATE "${LIBURING_INCLUDE_DIR}")
    target_link_libraries(kvstore PRIVATE "${LIBURING_LIBRARY}")
elseif(KVS_NETWORK STREQUAL "ntyco")
    # 使用协程上下文切换，避免 socket hook 拦截持久化读写和主动建连。
    find_package(Threads REQUIRED)
    add_library(nty_core STATIC NtyCo/core/nty_coroutine.c NtyCo/core/nty_schedule.c NtyCo/core/nty_epoll.c)
    target_compile_options(nty_core PRIVATE -O3 -UNDEBUG)
    target_include_directories(nty_core PUBLIC NtyCo/core)
    target_link_libraries(kvstore PRIVATE nty_core Threads::Threads)
    target_sources(kvstore PRIVATE network/reactor.c)
    target_compile_definitions(kvstore PRIVATE KVS_USE_COROUTINES)
endif()

add_executable(testcase tests/testcase.c)

# 服务端的网络请求与持久化统一复用 RESP 编解码。
target_link_libraries(kvstore PRIVATE kvs_persistence)
target_link_libraries(testcase PRIVATE kvs_resp)

# 若存在 Go 工具链，同步构建命令行客户端 build/kv-cli。
find_program(GO_EXECUTABLE go)
if(GO_EXECUTABLE)
    set(KV_CLI_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/kvs-client/kv-cli/main.go")
    set(KV_CLI_OUTPUT "${CMAKE_BINARY_DIR}/kv-cli")
    add_custom_command(
        OUTPUT "${KV_CLI_OUTPUT}"
        COMMAND "${GO_EXECUTABLE}" build -o "${KV_CLI_OUTPUT}" main.go
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/kvs-client/kv-cli"
        DEPENDS "${KV_CLI_SOURCE}"
        COMMENT "Building kv-cli"
    )
    add_custom_target(kv_cli_target ALL DEPENDS "${KV_CLI_OUTPUT}")
endif()

# 测试源码集中在 tests/，测试数据与可执行文件分开存放。
if(BUILD_TESTING)
    add_executable(kvs_resp_test tests/kvs_resp_test.c)
    # RESP 测试用 assert 核对协议字节，Release 构建也要执行这些检查。
    target_compile_options(kvs_resp_test PRIVATE -UNDEBUG)
    target_link_libraries(kvs_resp_test PRIVATE kvs_resp)
    add_test(NAME resp COMMAND kvs_resp_test)
    if(GO_EXECUTABLE)
        add_test(NAME integration
            COMMAND ${CMAKE_COMMAND} -E env "KVS_BUILD_DIR=$<TARGET_FILE_DIR:kvstore>"
                    "${GO_EXECUTABLE}" test -count=1 -timeout=45s -v .
            WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/tests/go")
    endif()
endif()
