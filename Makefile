# quarkopen - 顶层便捷入口
#
# 真正的 C 构建在 quarkopen/src/；这里只做一层转发，
# 产物为 quarkopen/src/quarkopen（目录名与二进制名不同层，避免冲突）。

CC       ?= gcc
AR       ?= ar
STRIP    ?= strip
VERSION  ?= 1.0.0

.PHONY: all clean test install uninstall

all:
	$(MAKE) -C quarkopen/src \
		CC="$(CC)" AR="$(AR)" STRIP="$(STRIP)" \
		VERSION="$(VERSION)" ARCH_CFLAGS="$(ARCH_CFLAGS)" all

clean:
	$(MAKE) -C quarkopen/src clean

test: all
	./tests/run_tests.sh

install: all
	sh ./install.sh

uninstall:
	sh ./install.sh uninstall
