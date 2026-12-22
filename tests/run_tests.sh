#!/bin/sh
# run_tests.sh - quarkopen 测试入口
#
# 分三档，可按需跑：
#   1. 单元测试（离线，不需要凭据）   sh tests/run_tests.sh unit
#   2. FUSE 协议测试（需要有效凭据）  sh tests/run_tests.sh fuse
#   3. 全部                          sh tests/run_tests.sh
#
# 凭据通过 QM_CONFIG 指定 UCI 配置文件，默认用 tests/test-config 示例。

set -e

HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/.." && pwd)
cd "$ROOT"

MODE="${1:-all}"
BIN="./quarkopen/src/quarkopen"
FAIL=0

say() { printf '\n\033[1m%s\033[0m\n' "$*"; }
ok()  { printf '  \033[32mOK\033[0m   %s\n' "$*"; }
bad() { printf '  \033[31mFAIL\033[0m %s\n' "$*"; FAIL=1; }

[ -x "$BIN" ] || { echo "先执行 make"; exit 1; }

if [ "$MODE" = "all" ] || [ "$MODE" = "unit" ]; then
	say "1/2 单元测试（离线）"

	# 哈希与 JSON 是纯函数，最容易回归
	if cc -O2 -o /tmp/qm_unit_test tests/unit_test.c quarkopen/src/hash.c quarkopen/src/json.c quarkopen/src/util.c 2>/dev/null; then
		if /tmp/qm_unit_test; then ok "hash / json / util 单元测试"; else bad "单元测试"; fi
		rm -f /tmp/qm_unit_test
	else
		bad "单元测试编译失败"
	fi

	# 二进制基本可用性
	if "$BIN" version | grep -q quarkopen; then ok "二进制可执行"; else bad "二进制无法运行"; fi
	if "$BIN" status >/dev/null 2>&1; then ok "status 子命令"; else bad "status 子命令"; fi
fi

if [ "$MODE" = "all" ] || [ "$MODE" = "fuse" ]; then
	say "2/2 FUSE 协议测试（需要有效夸克凭据）"
	CFG="${QM_CONFIG:-tests/test-config}"
	if [ ! -f "$CFG" ]; then
		echo "  跳过：找不到配置文件 $CFG"
		echo "  复制 tests/test-config.example 为 tests/test-config 并填凭据后重试"
	else
		if QM_CONFIG="$CFG" python3 tests/fuse_proto_test.py "$CFG"; then
			ok "FUSE 协议测试全部通过"
		else
			bad "FUSE 协议测试"
		fi
	fi
fi

say "结果"
if [ "$FAIL" = "1" ]; then
	echo "有测试失败"
	exit 1
fi
echo "全部通过"
