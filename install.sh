#!/bin/sh
# install.sh - 安装 quarkopen 到 OpenWrt 系统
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

BIN_SRC="./quarkopen/src/quarkopen"
BIN_DST="$DESTDIR$PREFIX/bin/quarkopen"

LUA_CTRL_DST="$DESTDIR$PREFIX/lib/lua/luci/controller/quarkopen.lua"
LUA_CBI_DST="$DESTDIR$PREFIX/lib/lua/luci/model/cbi/quarkopen.lua"
LUA_VIEW_DST="$DESTDIR$PREFIX/lib/lua/luci/view/quarkopen/status.htm"
LUA_LOGVIEW_DST="$DESTDIR$PREFIX/lib/lua/luci/view/quarkopen/log.htm"
ACL_DST="$DESTDIR$PREFIX/share/rpcd/acl.d/luci-app-quarkopen.json"
INIT_DST="$DESTDIR$ETCDIR/init.d/quarkopen"
CONF_DST="$DESTDIR$ETCDIR/config/quarkopen"
STATE_DIR="$DESTDIR$ETCDIR/quarkopen"

say() { printf '%s\n' "$*"; }

do_uninstall() {
	say "== 卸载 quarkopen =="
	# 必须走 init.d stop：它会让 procd 停止托管（procd_kill）。
	# 直接 `quarkopen stop` 只杀进程，procd 按 respawn 5 秒内就拉回来，
	# 而下面又会把 init.d 和二进制删掉——结果就是 procd 拉起一个不存在的程序，
	# 挂载点残留成无主 FUSE。
	if [ -x "$DESTDIR$ETCDIR/init.d/quarkopen" ]; then
		"$DESTDIR$ETCDIR/init.d/quarkopen" stop >/dev/null 2>&1 || true
		"$DESTDIR$ETCDIR/init.d/quarkopen" disable >/dev/null 2>&1 || true
	fi
	# 只在真实系统上（没有 DESTDIR）兜底卸载并等挂载点干净，最多 10 秒
	if [ -z "$DESTDIR" ] && [ -r /proc/mounts ]; then
		MP=$(uci -q get quarkopen.quarkopen.mountpoint 2>/dev/null)
		[ -n "$MP" ] || MP=/mnt/quark
		if awk -v mp="$MP" '$2==mp{found=1} END{exit !found}' /proc/mounts 2>/dev/null; then
			umount "$MP" 2>/dev/null || umount -l "$MP" 2>/dev/null || true
		fi
		i=0
		while [ "$i" -lt 20 ]; do
			awk -v mp="$MP" '$2==mp{found=1} END{exit !found}' /proc/mounts 2>/dev/null || break
			sleep 0.5 2>/dev/null || sleep 1
			i=$((i + 1))
		done
		if awk -v mp="$MP" '$2==mp{found=1} END{exit !found}' /proc/mounts 2>/dev/null; then
			say "警告：$MP 仍挂在 /proc/mounts 里，删完文件后请手动 umount -l $MP"
		fi
	fi
	rm -f "$BIN_DST" "$LUA_CTRL_DST" "$LUA_CBI_DST" "$LUA_VIEW_DST" "$LUA_LOGVIEW_DST" \
	      "$ACL_DST" "$INIT_DST"
	# 旧版本装过的 menu.d 一并清掉
	rm -f "$DESTDIR$PREFIX/share/luci/menu.d/luci-app-quarkopen.json"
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

# 从旧项目 quarkmount 迁移配置和状态
if [ ! -f "$CONF_DST" ] && [ -f "$DESTDIR$ETCDIR/config/quarkmount" ]; then
	say "迁移旧配置 quarkmount -> quarkopen"
	sed "s/^config quarkmount 'quarkmount'/config quarkopen 'quarkopen'/; s#/var/log/quarkmount.log#/var/log/quarkopen.log#g; s#/etc/quarkmount/state.json#/etc/quarkopen/state.json#g" \
		"$DESTDIR$ETCDIR/config/quarkmount" > "$CONF_DST"
	chmod 0600 "$CONF_DST"
fi
mkdir -p "$STATE_DIR"
if [ ! -f "$STATE_DIR/state.json" ] && [ -f "$DESTDIR$ETCDIR/quarkmount/state.json" ]; then
	cp -f "$DESTDIR$ETCDIR/quarkmount/state.json" "$STATE_DIR/state.json"
	chmod 0600 "$STATE_DIR/state.json"
fi
# 清理旧文件，避免新旧菜单/服务并存
if [ -x "$DESTDIR$ETCDIR/init.d/quarkmount" ]; then
	"$DESTDIR$ETCDIR/init.d/quarkmount" stop >/dev/null 2>&1 || true
	"$DESTDIR$ETCDIR/init.d/quarkmount" disable >/dev/null 2>&1 || true
fi
rm -f "$DESTDIR$PREFIX/bin/quarkmount" "$DESTDIR$ETCDIR/init.d/quarkmount" \
	"$DESTDIR$PREFIX/lib/lua/luci/controller/quarkmount.lua" \
	"$DESTDIR$PREFIX/lib/lua/luci/model/cbi/quarkmount.lua" \
	"$DESTDIR$PREFIX/lib/lua/luci/view/quarkmount/status.htm" \
	"$DESTDIR$PREFIX/share/rpcd/acl.d/luci-app-quarkmount.json" 2>/dev/null || true
rmdir "$DESTDIR$PREFIX/lib/lua/luci/view/quarkmount" 2>/dev/null || true
rm -f "$DESTDIR$ETCDIR/config/quarkmount" 2>/dev/null || true

say "== 安装 quarkopen =="

mkdir -p "$DESTDIR$PREFIX/bin"
cp -f "$BIN_SRC" "$BIN_DST"
chmod 0755 "$BIN_DST"
say "  $BIN_DST"

mkdir -p "$DESTDIR$ETCDIR/init.d"
cp -f quarkopen/files/quarkopen.init "$INIT_DST"
chmod 0755 "$INIT_DST"
say "  $INIT_DST"

mkdir -p "$DESTDIR$ETCDIR/config"
if [ -f "$CONF_DST" ]; then
	say "  $CONF_DST (已存在，保留原配置)"
else
	cp -f quarkopen/files/quarkopen.config "$CONF_DST"
	chmod 0600 "$CONF_DST"
	say "  $CONF_DST"
fi

mkdir -p "$STATE_DIR"
chmod 0700 "$STATE_DIR"

mkdir -p "$(dirname "$LUA_CTRL_DST")"
cp -f luci-app-quarkopen/luasrc/controller/quarkopen.lua "$LUA_CTRL_DST"
chmod 0644 "$LUA_CTRL_DST"
say "  $LUA_CTRL_DST"

mkdir -p "$(dirname "$LUA_CBI_DST")"
cp -f luci-app-quarkopen/luasrc/model/cbi/quarkopen.lua "$LUA_CBI_DST"
chmod 0644 "$LUA_CBI_DST"
say "  $LUA_CBI_DST"

mkdir -p "$(dirname "$LUA_VIEW_DST")"
cp -f luci-app-quarkopen/luasrc/view/quarkopen/status.htm "$LUA_VIEW_DST"
chmod 0644 "$LUA_VIEW_DST"
say "  $LUA_VIEW_DST"

mkdir -p "$(dirname "$LUA_LOGVIEW_DST")"
cp -f luci-app-quarkopen/luasrc/view/quarkopen/log.htm "$LUA_LOGVIEW_DST"
chmod 0644 "$LUA_LOGVIEW_DST"
say "  $LUA_LOGVIEW_DST"

mkdir -p "$(dirname "$ACL_DST")"
cp -f luci-app-quarkopen/root/usr/share/rpcd/acl.d/luci-app-quarkopen.json "$ACL_DST"
chmod 0644 "$ACL_DST"
say "  $ACL_DST"

# LuCI 菜单缓存必须清掉，否则新页面不出现
rm -f /tmp/luci-indexcache* 2>/dev/null || true
rm -rf /tmp/luci-modulecache 2>/dev/null || true

say ""
say "安装完成。"
say "  1) 到 LuCI「网络存储 → 夸克网盘 → 配置」填 refresh_token / app_id / sign_key"
say "  2) 回「运行状态」点「校验凭据」，通过后点「挂载」"
say "  3) 命令行：/etc/init.d/quarkopen enable && /etc/init.d/quarkopen start"
