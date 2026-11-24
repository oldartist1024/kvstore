# 兼容原有 make 入口，统一在 build/ 下构建。
.DEFAULT_GOAL := all
.NOTPARALLEL:
.PHONY: all configure kvstore testcase clean

all: configure
	cmake --build build --parallel

configure:
	cmake -S . -B build

kvstore testcase: configure
	cmake --build build --target $@ --parallel

clean:
	@if test -f build/CMakeCache.txt; then cmake --build build --target clean; fi
