#!/bin/sh
# build-ipk.sh - 把 quarkopen 打包成 OpenWrt opkg 安装包（.ipk）
#
# .ipk 本质是一个 ar 归档，里面三个成员：
#   debian-binary     固定内容 "2.0\n"
#   control.tar.gz    control 元信息 + 安装/卸载脚本
#   data.tar.gz       实际文件树（相对 /）
#
# 用法：
#   ./build-ipk.sh                 按本机架构打包
#   ARCH=aarch64_cortex-a53 ./build-ipk.sh   指定目标架构
#   VERSION=1.1.0 ./build-ipk.sh    指定版本
#
# 产出：dist/quarkopen_<version>_<arch>.ipk

set -e

PKG=luci-app-quarkopen
APP=quarkopen
VERSION="${VERSION:-1.0.0}"
RELEASE="${RELEASE:-1}"
# ARCH = opkg 架构名（写进 control 的 Architecture 字段，必须精确匹配设备，
#        例如 aarch64 / arm / mips / mipsel / x86_64，不带 cortex 子类型后缀）
# ARCH_LABEL = 文件名标识（可带子类型，便于区分具体设备），默认与 ARCH 相同
ARCH="${ARCH:-$(sed -n "s/^DISTRIB_ARCH='\(.*\)'/\1/p" /etc/openwrt_release 2>/dev/null)}"
[ -n "$ARCH" ] || ARCH=x86_64
ARCH_LABEL="${ARCH_LABEL:-$ARCH}"

HERE=$(cd "$(dirname "$0")" && pwd)
cd "$HERE"

WORK="$HERE/.ipk-build"
DIST="$HERE/dist"
IPK="$DIST/${PKG}_${VERSION}-${RELEASE}_${ARCH_LABEL}.ipk"

say() { printf '\033[1m%s\033[0m\n' "$*"; }

# ---------------------------------------------------------------- 前置检查
[ -f "$HERE/quarkopen" ] || { echo "错误：找不到 ./quarkopen，先执行 make"; exit 1; }

# 二进制内嵌版本必须与包版本一致（避免出现包 1.3.0 而程序显示 1.0.0）。
# 交叉编译由 cross-build.sh 传入 VERSION；本地打包请先 `make VERSION=x.y.z`。
if [ -x "$HERE/quarkopen" ]; then
    BIN_VER=$("$HERE/quarkopen" version 2>/dev/null | awk '{print $2}')
    if [ -n "$BIN_VER" ] && [ "$BIN_VER" != "$VERSION" ]; then
        echo "错误：二进制版本 $BIN_VER 与包版本 $VERSION 不一致"
        echo "      请先执行：make VERSION=$VERSION（或使用 cross-build.sh）"
        exit 1
    fi
fi
for t in ar tar gzip; do
	command -v $t >/dev/null 2>&1 || { echo "错误：缺少打包工具 $t"; exit 1; }
done

say "== 打包 $PKG $VERSION-$RELEASE ($ARCH) =="

rm -rf "$WORK"
mkdir -p "$WORK/control" "$WORK/data" "$DIST"

# ---------------------------------------------------------------- 文件树
say "1/4 布置文件树"

D="$WORK/data"
mkdir -p "$D/usr/bin"
mkdir -p "$D/etc/init.d"
mkdir -p "$D/etc/config"
mkdir -p "$D/etc/quarkopen"
mkdir -p "$D/usr/lib/lua/luci/controller"
mkdir -p "$D/usr/lib/lua/luci/model/cbi"
mkdir -p "$D/usr/lib/lua/luci/view/$APP"
mkdir -p "$D/usr/share/rpcd/acl.d"

# 二进制
cp -f quarkopen "$D/usr/bin/$APP"
chmod 0755 "$D/usr/bin/$APP"

# 服务脚本
cp -f files/etc/init.d/$APP "$D/etc/init.d/$APP"
chmod 0755 "$D/etc/init.d/$APP"

# 默认配置（作为 conffile，升级时保留用户修改）
cp -f files/etc/config/$APP "$D/etc/config/$APP"
chmod 0600 "$D/etc/config/$APP"

# 状态目录（存刷新后的 token）
chmod 0700 "$D/etc/quarkopen"

# LuCI
cp -f files/luci/controller/$APP.lua "$D/usr/lib/lua/luci/controller/$APP.lua"
cp -f files/luci/model/cbi/$APP.lua   "$D/usr/lib/lua/luci/model/cbi/$APP.lua"
cp -f files/luci/view/$APP/status.htm "$D/usr/lib/lua/luci/view/$APP/status.htm"
cp -f files/luci/view/$APP/log.htm    "$D/usr/lib/lua/luci/view/$APP/log.htm"
cp -f files/luci/acl.d/luci-app-$APP.json "$D/usr/share/rpcd/acl.d/luci-app-$APP.json"

chmod 0644 \
	"$D/usr/lib/lua/luci/controller/$APP.lua" \
	"$D/usr/lib/lua/luci/model/cbi/$APP.lua" \
	"$D/usr/lib/lua/luci/view/$APP/status.htm" \
	"$D/usr/lib/lua/luci/view/$APP/log.htm" \
	"$D/usr/share/rpcd/acl.d/luci-app-$APP.json"

# 记录文件清单，供卸载脚本使用
( cd "$D" && find . -type f | sed 's|^\.||' | sort ) > "$WORK/filelist"

# ---------------------------------------------------------------- control
say "2/4 生成 control 元信息"

INSTALLED_SIZE=$(du -sk "$D" | awk '{print $1}')

cat > "$WORK/control/control" <<EOF
Package: $PKG
Version: $VERSION-$RELEASE
Depends: libc, libcurl4, kmod-fuse
Source: https://github.com/LyricsGod/luci-app-quarkopen
SourceName: $APP
License: MIT
Section: utils
Priority: optional
Maintainer: quarkopen
Architecture: $ARCH
Installed-Size: $INSTALLED_SIZE
Description: 夸克网盘直挂本地（自研 FUSE，不依赖 rclone/OpenList）
 通过夸克网盘开放 API 把网盘挂载成本地目录，用自研的 FUSE 实现，
 不依赖 rclone 或 OpenList。
 .
 特性：
  - 目录浏览、文件读取，支持 Range 随机读（视频拖动进度条）
  - 新建目录、上传（大文件自动分片）、改名、移动、删除
  - 磁盘缓存：目录缓存落盘、视频块缓存、LRU 淘汰、容量上限
  - LuCI 管理界面：配置、运行状态、日志查看
  - procd 托管，崩溃自动拉起
EOF

# conffiles：升级时保留用户的配置和 token
cat > "$WORK/control/conffiles" <<EOF
/etc/config/$APP
EOF

# ---------------------------------------------------------------- 脚本
say "3/4 生成安装/卸载脚本"

cat > "$WORK/control/preinst" <<'EOF'
#!/bin/sh
# 升级/改名迁移前：停止新旧服务并卸载挂载点
[ -x /etc/init.d/quarkopen ] && /etc/init.d/quarkopen stop >/dev/null 2>&1
[ -x /etc/init.d/quarkmount ] && /etc/init.d/quarkmount stop >/dev/null 2>&1
for c in quarkopen quarkmount; do
    MP=$(uci -q get "$c.$c.mountpoint" 2>/dev/null)
    [ -n "$MP" ] && umount "$MP" 2>/dev/null
done
exit 0
EOF

cat > "$WORK/control/postinst" <<'EOF'
#!/bin/sh
# 安装后：从旧 quarkmount 迁移配置/状态、清理旧文件、建缓存目录、清 LuCI 缓存、启用服务

# ---- 旧项目 quarkmount -> quarkopen 迁移 ----
# 注意：opkg 会先解包默认 conffile，postinst 运行时 /etc/config/quarkopen
# 已经存在（内容为空凭据）。所以不能只看文件是否存在，要看新配置是否
# 已有 refresh_token；没有而旧配置有，就把旧配置迁移过来。
#
# 迁移方式：uci export 旧包 -> 改包名/section 名 -> import 到临时配置目录
# -> 把"旧项目里存在的 option"逐条搬进新配置。
# 不要 cp -f 整份覆盖：那样会把新版本新增的默认值和注释全冲掉，
# 用户在新版本里改过的项也会被旧值盖回去。
NEW_RT=$(uci -q get quarkopen.quarkopen.refresh_token 2>/dev/null)
OLD_RT=$(uci -q get quarkmount.quarkmount.refresh_token 2>/dev/null)
if [ -z "$NEW_RT" ] && [ -n "$OLD_RT" ] && [ -f /etc/config/quarkmount ]; then
    MIG_DIR=/tmp/quarkopen-migrate.$$
    mkdir -p "$MIG_DIR"
    if uci -q export quarkmount 2>/dev/null | sed \
            -e 's/^package quarkmount/package quarkopen/' \
            -e "s/^config quarkmount 'quarkmount'/config quarkopen 'quarkopen'/" \
            -e 's#/var/log/quarkmount.log#/var/log/quarkopen.log#g' \
            -e 's#/etc/quarkmount/state.json#/etc/quarkopen/state.json#g' \
            > "$MIG_DIR/export" && [ -s "$MIG_DIR/export" ]; then
        uci -c "$MIG_DIR" -q import quarkopen < "$MIG_DIR/export" 2>/dev/null
        # 逐条搬：option 用 set（旧值是用户的真实设置，覆盖新包默认值），
        # list 用 add_list；新包独有的 option 不在旧配置里，自然不受影响。
        uci -c "$MIG_DIR" -q export quarkopen 2>/dev/null | while IFS= read -r line; do
            l=$(printf '%s' "$line" | sed 's/^[ 	]*//')
            case "$l" in
            option\ *|list\ *) ;;
            *) continue ;;
            esac
            kind=${l%% *}
            rest=${l#* }
            name=${rest%% *}
            val=${rest#* }
            # 去掉 uci export 给值加的首尾单引号
            val=${val#\'}
            val=${val%\'}
            [ -n "$name" ] || continue
            if [ "$kind" = list ]; then
                uci -q add_list "quarkopen.quarkopen.$name=$val"
            else
                # 旧值为空就不覆盖新包默认值
                [ -n "$val" ] || continue
                uci -q set "quarkopen.quarkopen.$name=$val"
            fi
        done
        uci -q commit quarkopen
        chmod 0600 /etc/config/quarkopen 2>/dev/null
        echo "已从 quarkmount 迁移配置到 quarkopen"
    fi
    rm -rf "$MIG_DIR"
fi
mkdir -p /etc/quarkopen 2>/dev/null
chmod 0700 /etc/quarkopen 2>/dev/null
if [ ! -f /etc/quarkopen/state.json ] && [ -f /etc/quarkmount/state.json ]; then
    cp -f /etc/quarkmount/state.json /etc/quarkopen/state.json
    chmod 0600 /etc/quarkopen/state.json
fi

# 移除旧项目文件，避免新旧两份 LuCI 菜单/服务并存
for f in /usr/bin/quarkmount /etc/init.d/quarkmount \
         /usr/lib/lua/luci/controller/quarkmount.lua \
         /usr/lib/lua/luci/model/cbi/quarkmount.lua \
         /usr/lib/lua/luci/view/quarkmount/status.htm \
         /usr/share/rpcd/acl.d/luci-app-quarkmount.json; do
    rm -f "$f" 2>/dev/null
done
rmdir /usr/lib/lua/luci/view/quarkmount 2>/dev/null
rm -f /etc/rc.d/S*quarkmount /etc/rc.d/K*quarkmount 2>/dev/null
[ -f /etc/config/quarkmount ] && mv -f /etc/config/quarkmount /etc/config/quarkmount.migrated.bak 2>/dev/null
rm -f /etc/config/quarkmount-opkg 2>/dev/null

# 注意：这里不能因为 /etc/config/quarkopen 不存在就 exit 0——
# 后面建缓存目录 / 刷 ACL / 设开机自启都要照常执行。

# 缓存目录按配置创建（必须放在大容量盘上）
CACHE_DIR=$(uci -q get quarkopen.quarkopen.cache_dir 2>/dev/null)
if [ -n "$CACHE_DIR" ]; then
	mkdir -p "$CACHE_DIR" 2>/dev/null
	chmod 0755 "$CACHE_DIR" 2>/dev/null
fi

# token 状态目录
mkdir -p /etc/quarkopen 2>/dev/null
chmod 0700 /etc/quarkopen 2>/dev/null

# LuCI 菜单缓存必须清掉，否则新页面不出现
rm -f /tmp/luci-indexcache* 2>/dev/null
rm -rf /tmp/luci-modulecache 2>/dev/null

# 重新加载 rpcd 让 ACL 生效
/etc/init.d/rpcd reload >/dev/null 2>&1

# 已配置凭据的话直接启用开机自启
RT=$(uci -q get quarkopen.quarkopen.refresh_token 2>/dev/null)
if [ -n "$RT" ]; then
	/etc/init.d/quarkopen enable >/dev/null 2>&1
fi

echo ""
echo "quarkopen 已安装。"
echo "  1) 打开 LuCI：网络存储 → 夸克网盘 → 配置"
echo "  2) 填入 refresh_token / app_id / sign_key"
echo "  3) 回「运行状态」点「校验凭据」，通过后点「挂载」"
echo ""
exit 0
EOF

cat > "$WORK/control/prerm" <<'EOF'
#!/bin/sh
# 卸载前停止服务、卸载挂载点
[ -x /etc/init.d/quarkopen ] && /etc/init.d/quarkopen stop >/dev/null 2>&1
[ -x /etc/init.d/quarkopen ] && /etc/init.d/quarkopen disable >/dev/null 2>&1
MP=$(uci -q get quarkopen.quarkopen.mountpoint 2>/dev/null)
[ -n "$MP" ] && umount "$MP" 2>/dev/null
exit 0
EOF

cat > "$WORK/control/postrm" <<'EOF'
#!/bin/sh
# 卸载后清 LuCI 缓存
rm -f /tmp/luci-indexcache* 2>/dev/null
rm -rf /tmp/luci-modulecache 2>/dev/null
# 注意：不删 /etc/config/quarkopen 和缓存目录，避免误删用户凭据与数据
echo "配置文件 /etc/config/quarkopen 已保留；缓存目录未删除。"
echo "如需彻底清理：rm -f /etc/config/quarkopen && rm -rf /etc/quarkopen"
exit 0
EOF

chmod 0755 "$WORK"/control/preinst "$WORK"/control/postinst \
           "$WORK"/control/prerm "$WORK"/control/postrm

# ---------------------------------------------------------------- 打包
say "4/4 打包"

# control.tar.gz（必须 root:root，内容在归档根）
( cd "$WORK/control" && tar -czf "$WORK/control.tar.gz" \
	--owner=0 --group=0 --numeric-owner ./control ./conffiles \
	./preinst ./postinst ./prerm ./postrm )

# data.tar.gz（文件树相对 /）
( cd "$WORK/data" && tar -czf "$WORK/data.tar.gz" \
	--owner=0 --group=0 --numeric-owner . )

# debian-binary
printf '2.0\n' > "$WORK/debian-binary"

# 组装 .ipk
#
# 注意：新版 opkg（2024 版，openwrt 24.10）的 .ipk 是 **gzip 压缩的 tar**，
# 不是传统的 ar 归档。用 ar 打出来的包会报 "Malformed package file"。
# 结构（tar 内）：
#   ./debian-binary      内容 "2.0\n"
#   ./data.tar.gz        文件树
#   ./control.tar.gz     元信息与脚本
rm -f "$IPK"
( cd "$WORK" && tar -czf "$IPK" \
	--owner=0 --group=0 --numeric-owner \
	./debian-binary ./data.tar.gz ./control.tar.gz )

# ---------------------------------------------------------------- 校验
say "校验包结构"

if ! tar -tzf "$IPK" 2>/dev/null | grep -q 'debian-binary'; then
	echo "错误：包结构不正确（缺少 debian-binary）"
	exit 1
fi

SIZE=$(du -h "$IPK" | awk '{print $1}')
echo ""
echo "  文件: $IPK"
echo "  大小: $SIZE"
echo "  架构: $ARCH"
echo "  内容:"
tar -tzf "$IPK" | sed 's/^/    /'
echo ""
echo "  文件树（$(wc -l < "$WORK/filelist") 个文件）:"
sed 's/^/    /' "$WORK/filelist"

rm -rf "$WORK"

say "完成"
echo ""
echo "安装:  opkg install $IPK"
echo "卸载:  opkg remove $PKG"
echo "升级:  opkg install --force-reinstall $IPK"
