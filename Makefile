# quarkopen - 夸克网盘 Open API 直挂 FUSE（OpenWrt / iStoreOS）
#
# 依赖：内核 fuse 模块 + libcurl 运行时库（不需要 libcurl-dev / libfuse-dev）
# 构建：make            交叉编译时改 CC / CFLAGS

CC       ?= gcc
AR       ?= ar
STRIP    ?= strip

BIN      := quarkopen
SRC      := src/hash.c src/json.c src/util.c src/http.c src/quark.c src/cache.c src/fs.c src/main.c
OBJ      := $(SRC:.c=.o)

CFLAGS   ?= -O2 -Wall -Wextra -std=gnu99
CFLAGS   += -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64
# 版本号由构建脚本注入（build-ipk.sh 会把包版本传给 make）
VERSION  ?= 1.0.0
CFLAGS   += -DQM_VERSION=\"$(VERSION)\"
# 交叉编译架构相关 flags（由 cross-build.sh 通过 make 传入或环境变量提供）
CFLAGS   += $(ARCH_CFLAGS)
LDFLAGS  +=
# musl（OpenWrt 默认）把 libdl / libpthread 合并进 libc，不需要 -ldl -lpthread；
# glibc 环境需要。这里自动探测，避免两边都要改 Makefile。
LDLIBS   := -lm
EXTRA_LIBS := $(shell printf 'int main(void){return 0;}' > /tmp/.qm_probe.c 2>/dev/null && \
                $(CC) -o /tmp/.qm_probe /tmp/.qm_probe.c -ldl -lpthread >/dev/null 2>&1 && echo "-ldl -lpthread")
LDLIBS   += $(EXTRA_LIBS)

PREFIX   ?= /usr
ETCDIR   ?= /etc

.PHONY: all clean install uninstall test

all: $(BIN)

$(BIN): $(OBJ)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(OBJ) $(LDLIBS)
	$(STRIP) $@ 2>/dev/null || true

%.o: %.c
	$(CC) $(CFLAGS) -c -o $@ $<

# 版本号可能通过 VERSION= 变化，main.o 强制重建以嵌入最新版本
src/main.o: FORCE
FORCE:

clean:
	rm -f $(OBJ) $(BIN)

test: $(BIN)
	./tests/run_tests.sh

install: $(BIN)
	sh ./install.sh

uninstall:
	sh ./install.sh uninstall
