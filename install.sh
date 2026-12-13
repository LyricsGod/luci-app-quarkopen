#!/bin/sh
# install.sh - 安装 quarkmount 到 OpenWrt 系统
# 不依赖 coreutils 的 install 命令（busybox 常常没有），全部用 mkdir/cp/chmod。
#
# 用法：
#   ./install.sh              安装（先 make 出二进制）
#   ./install.sh uninstall    卸载
#   DESTDIR=/tmp/root ./install.sh    打包到指定根目录

set -e

DESTDIR="${DESTDIR:-}"
PREFIX="${PREFIX:-/usr}"
ETCDIR="${ETCDIR:-/etc}"

BIN_SRC="./quarkmount"
BIN_DST="$DESTDIR$PREFIX/bin/quarkmount"

LUA_CTRL_DST="$DESTDIR$PREFIX/lib/lua/luci/controller/quarkmount.lua"
LUA_CBI_DST="$DESTDIR$PREFIX/lib/lua/luci/model/cbi/quarkmount.lua"
LUA_VIEW_DST="$DESTDIR$PREFIX/lib/lua/luci/view/quarkmount/status.htm"
ACL_DST="$DESTDIR$PREFIX/share/rpcd/acl.d/luci-app-quarkmount.json"
INIT_DST="$DESTDIR$ETCDIR/init.d/quarkmount"
CONF_DST="$DESTDIR$ETCDIR/config/quarkmount"
STATE_DIR="$DESTDIR$ETCDIR/quarkmount"

say() { printf '%s\n' "$*"; }

do_uninstall() {
	say "== 卸载 quarkmount =="
	[ -x "$DESTDIR$PREFIX/bin/quarkmount" ] && "$DESTDIR$PREFIX/bin/quarkmount" stop 2>/dev/null || true
	[ -x "$DESTDIR$ETCDIR/init.d/quarkmount" ] && "$DESTDIR$ETCDIR/init.d/quarkmount" disable 2>/dev/null || true
	rm -f "$BIN_DST" "$LUA_CTRL_DST" "$LUA_CBI_DST" "$LUA_VIEW_DST" \
	      "$ACL_DST" "$INIT_DST"
	# 旧版本装过的 menu.d 一并清掉
	rm -f "$DESTDIR$PREFIX/share/luci/menu.d/luci-app-quarkmount.json"
	# 配置文件保留，避免误删凭据；要彻底删除自行 rm
	say "已删除程序与 LuCI 文件；配置文件保留在 $CONF_DST"
	say "清 LuCI 缓存：rm -f /tmp/luci-indexcache* /tmp/luci-modulecache/*"
	exit 0
}

[ "$1" = "uninstall" ] && do_uninstall

if [ ! -f "$BIN_SRC" ]; then
	say "错误：找不到 $BIN_SRC，先执行 make"
	exit 1
fi

say "== 安装 quarkmount =="

mkdir -p "$DESTDIR$PREFIX/bin"
cp -f "$BIN_SRC" "$BIN_DST"
chmod 0755 "$BIN_DST"
say "  $BIN_DST"

mkdir -p "$DESTDIR$ETCDIR/init.d"
cp -f files/etc/init.d/quarkmount "$INIT_DST"
chmod 0755 "$INIT_DST"
say "  $INIT_DST"

mkdir -p "$DESTDIR$ETCDIR/config"
if [ -f "$CONF_DST" ]; then
	say "  $CONF_DST (已存在，保留原配置)"
else
	cp -f files/etc/config/quarkmount "$CONF_DST"
	chmod 0600 "$CONF_DST"
	say "  $CONF_DST"
fi

mkdir -p "$STATE_DIR"
chmod 0700 "$STATE_DIR"

mkdir -p "$(dirname "$LUA_CTRL_DST")"
cp -f files/luci/controller/quarkmount.lua "$LUA_CTRL_DST"
chmod 0644 "$LUA_CTRL_DST"
say "  $LUA_CTRL_DST"

mkdir -p "$(dirname "$LUA_CBI_DST")"
cp -f files/luci/model/cbi/quarkmount.lua "$LUA_CBI_DST"
chmod 0644 "$LUA_CBI_DST"
say "  $LUA_CBI_DST"

mkdir -p "$(dirname "$LUA_VIEW_DST")"
cp -f files/luci/view/quarkmount/status.htm "$LUA_VIEW_DST"
chmod 0644 "$LUA_VIEW_DST"
say "  $LUA_VIEW_DST"

mkdir -p "$(dirname "$ACL_DST")"
cp -f files/luci/acl.d/luci-app-quarkmount.json "$ACL_DST"
chmod 0644 "$ACL_DST"
say "  $ACL_DST"

# LuCI 菜单缓存必须清掉，否则新页面不出现
rm -f /tmp/luci-indexcache* 2>/dev/null || true
rm -rf /tmp/luci-modulecache 2>/dev/null || true

say ""
say "安装完成。"
say "  1) 到 LuCI「网络存储 → 夸克网盘 → 配置」填 refresh_token / app_id / sign_key"
say "  2) 回「运行状态」点「校验凭据」，通过后点「挂载」"
say "  3) 命令行：/etc/init.d/quarkmount enable && /etc/init.d/quarkmount start"
