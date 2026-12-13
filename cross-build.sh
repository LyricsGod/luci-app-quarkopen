#!/bin/sh
# cross-build.sh - 下载 musl 交叉工具链，编译并打包指定 OpenWrt 架构的 .ipk
#
# 用法:
#   ./cross-build.sh aarch64_cortex-a53
#   TOOLCHAINS=/opt/toolchains ./cross-build.sh mipsel_24kc
#
# 工具链来自 musl.cc 的预编译 cross 工具链。本程序只用标准 C + pthread +
# dlopen(libcurl.so.4)，生成动态链接 musl 的二进制，与 OpenWrt 运行时兼容。
# GitHub Actions 会缓存 .toolchains 目录，避免每次重复下载。

set -e

ARCH="$1"
[ -n "$ARCH" ] || { echo "用法: cross-build.sh <ARCH>"; echo "支持: x86_64 aarch64_cortex-a53 arm_cortex-a7_neon-vfpv4 mips_24kc mipsel_24kc"; exit 1; }

# ARCH -> (工具链 tarball, gcc 前缀, 额外 CFLAGS)
case "$ARCH" in
    x86_64)
        TB=x86_64-linux-musl-cross.tgz
        PREFIX=x86_64-linux-musl
        EXTRA=""
        ;;
    aarch64_cortex-a53)
        TB=aarch64-linux-musl-cross.tgz
        PREFIX=aarch64-linux-musl
        EXTRA=""
        ;;
    arm_cortex-a7_neon-vfpv4)
        TB=armv7l-linux-musleabihf-cross.tgz
        PREFIX=armv7l-linux-musleabihf
        EXTRA="-march=armv7-a -mfpu=neon -mfloat-abi=hard"
        ;;
    mips_24kc)
        TB=mips-linux-musl-cross.tgz
        PREFIX=mips-linux-musl
        EXTRA="-mabi=32"
        ;;
    mipsel_24kc)
        TB=mipsel-linux-musl-cross.tgz
        PREFIX=mipsel-linux-musl
        EXTRA="-mabi=32"
        ;;
    *)
        echo "未知架构: $ARCH"
        exit 1
        ;;
esac

ROOT=$(cd "$(dirname "$0")" && pwd)
TOOLCHAINS="${TOOLCHAINS:-$ROOT/.toolchains}"
TC_DIR="$TOOLCHAINS/${PREFIX}cross"

echo "== 交叉编译 $ARCH (工具链 $PREFIX) =="

mkdir -p "$TOOLCHAINS"
if [ ! -x "$TC_DIR/bin/${PREFIX}-gcc" ]; then
    echo "1/3 下载工具链 $TB ..."
    curl -fsSL "https://musl.cc/$TB" -o "$TOOLCHAINS/$TB"
    echo "2/3 解压工具链 ..."
    tar -xzf "$TOOLCHAINS/$TB" -C "$TOOLCHAINS"
    rm -f "$TOOLCHAINS/$TB"
else
    echo "1/3 工具链已缓存，跳过下载"
fi

CC="$TC_DIR/bin/${PREFIX}-gcc"
STRIP="$TC_DIR/bin/${PREFIX}-strip"
export PATH="$TC_DIR/bin:$PATH"

cd "$ROOT"

# 用环境变量传 CFLAGS，Makefile 里的 `CFLAGS += -D_GNU_SOURCE ...` 仍会追加；
# 若用 make 命令行传 CFLAGS 会覆盖掉这些必需宏。
echo "3/3 编译 + 打包 ..."
make clean
make CC="$CC" STRIP="$STRIP" ARCH_CFLAGS="$EXTRA"

echo "=== 产物架构检查 ==="
file quarkmount
ARCH="$ARCH" ./build-ipk.sh

echo ""
echo "完成: $(ls -1 "$ROOT"/dist/*.ipk | tail -1)"
