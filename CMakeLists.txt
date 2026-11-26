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

add_executable(testcase testcase.c)

option(KVSTORE_BUILD_GTEST "Build the standalone GoogleTest persistence tests" OFF)
if(KVSTORE_BUILD_GTEST)
    enable_language(CXX)
    find_package(GTest CONFIG QUIET)
    if(NOT TARGET GTest::gtest_main)
        include(FetchContent)
        if(POLICY CMP0135)
            cmake_policy(SET CMP0135 NEW)
        endif()
        set(BUILD_GMOCK OFF)
        set(INSTALL_GTEST OFF)
        FetchContent_Declare(
            googletest
            URL https://codeload.github.com/google/googletest/tar.gz/refs/tags/v1.18.0
            URL_HASH SHA256=6e3191c1455468b3fc35a417fb565c1c5071aee1b7e7f85e30cf48a98d37d8b5
        )
        FetchContent_MakeAvailable(googletest)
    endif()

    add_executable(test_persistence test_persistence.cc kvs_persistence.c kvs_skiptable.c)
    target_compile_features(test_persistence PRIVATE cxx_std_17)
    target_link_libraries(test_persistence PRIVATE GTest::gtest_main)
endif()
