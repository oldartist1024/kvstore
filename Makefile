# 默认构建 Reactor。各模型独立缓存 CMake 配置和编译产物。
.DEFAULT_GOAL := reactor
.NOTPARALLEL:
MODELS := reactor proactor ntyco
.PHONY: all $(MODELS) configure kvstore testcase clean

all: reactor

# $@ 是当前目标名。显式指定后端，避免沿用目录中其他模型的配置。
$(MODELS):
	cmake -S . -B build-$@ -DKVS_NETWORK=$@
	cmake --build build-$@ --parallel

# 保留原有单目标入口，使用默认模型的目录。
configure:
	cmake -S . -B build-reactor -DKVS_NETWORK=reactor

kvstore testcase: configure
	cmake --build build-reactor --target $@ --parallel

# 只清理三个模型的编译产物，保留配置、旧 build/ 和运行数据。
clean:
	@set -e; for model in $(MODELS); do \
		if test -f "build-$$model/CMakeCache.txt"; then \
			cmake --build "build-$$model" --target clean; \
		fi; \
	done
