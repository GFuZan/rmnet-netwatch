# rmnet-netwatch C 版构建
#
#   make            # 构建两个 ABI（默认目标 all）
#   make bin/rmnet_netwatch-arm64   # 只构建 arm64
#   make clean
#
# 依赖：Android NDK（默认 ~/Library/Android/sdk/ndk/27.1.12297006）

NDK    ?= $(HOME)/Library/Android/sdk/ndk/27.1.12297006
API    ?= 29
CLANG  := $(NDK)/toolchains/llvm/prebuilt/$(shell ls $(NDK)/toolchains/llvm/prebuilt | head -1)/bin/clang
STRIP  := $(NDK)/toolchains/llvm/prebuilt/$(shell ls $(NDK)/toolchains/llvm/prebuilt | head -1)/bin/llvm-strip

CFLAGS  := -O2 -fPIE -pie -Wall -Wextra -Wno-deprecated-declarations
LDFLAGS :=
SRC     := src/rmnet_netwatch.c
BIN     := bin

all: $(BIN)/rmnet_netwatch-arm64 $(BIN)/rmnet_netwatch-arm

$(BIN)/rmnet_netwatch-arm64: $(SRC)
	@mkdir -p $(BIN)
	$(CLANG) --target=aarch64-linux-android$(API) $(CFLAGS) -o $@ $< $(LDFLAGS)
	$(STRIP) --strip-unneeded $@

$(BIN)/rmnet_netwatch-arm: $(SRC)
	@mkdir -p $(BIN)
	$(CLANG) --target=armv7a-linux-androideabi$(API) $(CFLAGS) -o $@ $< $(LDFLAGS)
	$(STRIP) --strip-unneeded $@

clean:
	rm -f $(BIN)/rmnet_netwatch-*

# 全量回归（需要已启动且可 adb root 的设备；只动表 30/40）
test: all
	tests/run_all.sh

.PHONY: all clean test
