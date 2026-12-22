#!/bin/sh
# cross-build.sh - 用 OpenWrt 官方 SDK 交叉编译并打包指定架构的 .ipk
#
# 用法:
#   ./cross-build.sh aarch64_cortex-a53
#   VERSION=1.1.0 RELEASE=1 ./cross-build.sh mips_24kc
#
# 工具链来自 OpenWrt 官方 release SDK（自带 musl 工具链），
# 产出的二进制与 OpenWrt ABI 完全一致。SDK 按架构缓存到 .toolchains。
# 需要宿主有 curl、tar、zstd（CI 里已 apt 安装）。

set -e

ARCH="$1"
[ -n "$ARCH" ] || { echo "用法: cross-build.sh <ARCH>"; echo "支持: x86_64 aarch64_cortex-a53 arm_cortex-a7 mipsel_24kc mips_24kc"; exit 1; }

OW_VER="${OW_VER:-24.10.3}"
VERSION="${VERSION:-1.0.0}"
RELEASE="${RELEASE:-1}"
export VERSION RELEASE

# ARCH -> (target 路径, SDK 文件名前缀, opkg 架构名)
# OPKGARCH 必须写进 .ipk 的 Architecture 字段，且精确匹配设备上
# `opkg print-architecture` 输出的名字（不带 cortex/24kc 子类型后缀），
# 否则 opkg 会以 "incompatible architecture" 拒绝安装。
case "$ARCH" in
    x86_64)
        TARGET="x86/64"; SDKPFX="x86-64_gcc-13.3.0_musl"; OPKGARCH="x86_64"
        ;;
    aarch64_cortex-a53)
        TARGET="armsr/armv8"; SDKPFX="armsr-armv8_gcc-13.3.0_musl"; OPKGARCH="aarch64"
        ;;
    arm_cortex-a7)
        TARGET="armsr/armv7"; SDKPFX="armsr-armv7_gcc-13.3.0_musl_eabi"; OPKGARCH="arm"
        ;;
    mipsel_24kc)
        TARGET="ramips/mt7621"; SDKPFX="ramips-mt7621_gcc-13.3.0_musl"; OPKGARCH="mipsel"
        ;;
    mips_24kc)
        TARGET="ath79/generic"; SDKPFX="ath79-generic_gcc-13.3.0_musl"; OPKGARCH="mips"
        ;;
    *)
        echo "未知架构: $ARCH"; exit 1
        ;;
esac

SDK_FILE="openwrt-sdk-${OW_VER}-${SDKPFX}.Linux-x86_64.tar.zst"
SDK_URL="https://downloads.openwrt.org/releases/${OW_VER}/targets/${TARGET}/${SDK_FILE}"

ROOT=$(cd "$(dirname "$0")" && pwd)
TOOLCHAINS="${TOOLCHAINS:-$ROOT/.toolchains}"
SDK_DIR="$TOOLCHAINS/sdk-$ARCH"

echo "== 交叉编译 $ARCH (OpenWrt $OW_VER, target $TARGET) =="

mkdir -p "$TOOLCHAINS"
if [ ! -d "$SDK_DIR" ]; then
    echo "1/3 下载 OpenWrt SDK: $SDK_FILE"
    curl -fsSL --retry 3 --retry-delay 5 "$SDK_URL" -o "$TOOLCHAINS/$SDK_FILE"
    echo "2/3 解压 SDK ..."
    mkdir -p "$SDK_DIR"
    tar --zstd -xf "$TOOLCHAINS/$SDK_FILE" -C "$SDK_DIR" --strip-components=1
    rm -f "$TOOLCHAINS/$SDK_FILE"
else
    echo "1/3 SDK 已缓存，跳过下载"
fi

# 自动定位 toolchain gcc / strip（SDK 目录结构可能随版本变化）
CC=$(find "$SDK_DIR/staging_dir" -type f -path '*/bin/*-gcc' ! -name '*-gcc-*' | head -1)
STRIP=$(find "$SDK_DIR/staging_dir" -type f -path '*/bin/*-strip' | head -1)
[ -n "$CC" ] && [ -x "$CC" ] || { echo "找不到 SDK toolchain gcc"; find "$SDK_DIR/staging_dir" -maxdepth 3 -type d | head; exit 1; }
TC_BIN=$(dirname "$CC")
export PATH="$TC_BIN:$PATH"
# SDK 工具链需要 STAGING_DIR 定位 sysroot，否则链接 libcurl 头文件等会告警
export STAGING_DIR="$SDK_DIR/staging_dir"
echo "    toolchain: $CC"

cd "$ROOT"

echo "3/3 编译 + 打包 ..."
make clean
make CC="$CC" STRIP="${STRIP:-$TC_BIN/strip}" VERSION="$VERSION"

echo "=== 产物检查 ==="
ls -lh quarkopen/src/quarkopen
# ARCH=opkg 架构名（control 字段），ARCH_LABEL=文件名标识（带子类型）
ARCH="$OPKGARCH" ARCH_LABEL="$ARCH" ./build-ipk.sh

echo ""
echo "完成:"
ls -1 "$ROOT"/dist/quarkopen_*.ipk "$ROOT"/dist/luci-app-quarkopen_*.ipk | sed 's/^/  /'
