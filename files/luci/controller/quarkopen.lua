--[[
LuCI - 夸克网盘挂载（quarkopen）
controller：菜单、状态页、挂载/卸载/校验/测试动作
]]--

module("luci.controller.quarkopen", package.seeall)

local util = require "luci.util"
local i18n = require "luci.i18n"
local sys  = require "luci.sys"

-- 这台机器的 luci.sys 没有 sleep 字段（只有 call/dmesg/exec/... 十个函数），
-- 直接调 sys.sleep 会抛 "attempt to call field 'sleep' (a nil value)"，
-- 导致挂载/卸载等按钮点了毫无反应。这里做多层兜底。
local function msleep(sec)
	local nixio = nil
	pcall(function() nixio = require "nixio" end)
	if nixio and nixio.nanosleep then
		pcall(nixio.nanosleep, sec)
		return
	end
	if type(sys.sleep) == "function" then
		pcall(sys.sleep, sec)
		return
	end
	-- 都没有就退化成 shell sleep
	pcall(function() util.exec("sleep " .. tostring(sec)) end)
end
local http = require "luci.http"
local dsp  = require "luci.dispatcher"
local fs   = require "nixio.fs"

local UCI     = "quarkopen"
local SEC     = "quarkopen"
local BIN     = "/usr/bin/quarkopen"
local INITD   = "/etc/init.d/quarkopen"
local PIDFILE = "/var/run/quarkopen.pid"
local FLASH_TTL = 300

-- _() 只在 index() 作用域内由 LuCI 注入，模块级函数里调用会报
-- "attempt to call global '_' (a nil value)"。action 里统一用这个。
local function tr(s)
	local ok, r = pcall(function() return i18n.translate(s) end)
	if ok and r and r ~= "" then return r end
	return s
end

-- 把值安全地塞进 shell 命令：单引号包裹，内部单引号用 '\'' 转义。
-- 挂载点/日志路径可能含空格、$、引号，直接拼字符串会让整条命令失效，
-- collect() 一旦抛错整页就 500，所以这里必须转义。
local function q(v)
	v = tostring(v or "")
	return "'" .. v:gsub("'", "'\\''") .. "'"
end

local function sh(cmd)
	return ((util.exec(cmd) or ""):gsub("^%s*(.-)%s*$", "%1"))
end

-- 带超时的命令执行。FUSE 挂载点一旦卡住（进程被杀、网盘无响应），
-- 任何 ls/stat 都会永久阻塞；collect() 在页面渲染路径上，
-- 一次卡死就会让整个 LuCI 页面转圈打不开，所以必须限时。
local function sh_timeout(cmd, secs)
	secs = secs or 3
	-- timeout 命令在部分固件（含本机 BusyBox）不存在，之前直接拼
	-- `timeout 3 sh -c ...` 会报 "timeout: not found" 并返回空，
	-- 导致顶层目录等所有走这里的字段显示不出来。
	-- 有 timeout 就用它；没有则退化为直接执行（挂载点正常时很快）。
	if sh("command -v timeout >/dev/null 2>&1 && echo 1") == "1" then
		return sh("timeout " .. tostring(secs) .. " sh -c " .. q(cmd) .. " 2>/dev/null")
	end
	return sh(cmd)
end


local function uci_get(option, default)
	local ok, c = pcall(require, "luci.model.uci")
	if not ok or not c then return default end
	local ok2, v = pcall(function() return c.cursor():get(UCI, SEC, option) end)
	if not ok2 or v == nil or v == false or v == "" then return default end
	return tostring(v)
end

local function human_secs(s)
	if not s or s < 0 then return "-" end
	return string.format("%d天%d小时%d分",
		math.floor(s / 86400), math.floor(s % 86400 / 3600), math.floor(s % 3600 / 60))
end

-- 一次性提示：按会话暂存到小文件，跳转后由页面取走。
-- 不用 luci.http.getsession()，新版 ucode dispatcher 已删掉它会 500。
-- 一次性提示：写到固定文件，页面渲染时取走并删除。
--
-- 原来按 session id 分文件，但 ucode 版 LuCI 里 dsp.context 可能为 nil，
-- 取不到真实 sid 时全部落到 "anon"，读写路径不一致就看不到提示，
-- 表现为"点了按钮没反应"。这里改成固定文件名，简单可靠。
local FLASH_FILE = "/tmp/quarkopen-flash"

local function flash(msg, kind)
	local fh = io.open(FLASH_FILE, "w")
	if not fh then return end
	fh:write((kind == "error") and "e" or "i", "\n", msg or "")
	fh:close()
end

local function flash_take()
	local fh = io.open(FLASH_FILE, "r")
	if not fh then return nil, nil end
	local body = fh:read("*a") or ""
	fh:close()
	os.remove(FLASH_FILE)
	local kind, msg = body:match("^(%a)\n(.*)$")
	if not kind then return nil, nil end
	return msg, (kind == "e") and "error" or "info"
end

-- 清理残留的旧 flash 文件（按会话分文件时期留下的）
local function flash_sweep()
	local ok, p = pcall(io.popen, "ls -1 /tmp/quarkopen-flash.* 2>/dev/null")
	if not ok or not p then return end
	local now = os.time()
	local okfs, nfs = pcall(require, "nixio.fs")
	for f in p:lines() do
		local mt = nil
		if okfs and nfs and nfs.stat then
			local oks, st = pcall(nfs.stat, f)
			if oks and st then mt = st.mtime end
		end
		if not mt or (now - mt) > FLASH_TTL then
			pcall(os.remove, f)
		end
	end
	p:close()
end

-- 状态采集
local function collect()
	local d = {}
	d.mountpoint = uci_get("mountpoint", "/mnt/quark")
	d.enabled    = uci_get("enabled", "0")
	d.readonly   = uci_get("read_only", "0")
	d.allowother = uci_get("allow_other", "1")
	d.cachettl   = uci_get("cache_ttl", "15")
	d.attrtmo    = uci_get("attr_timeout", "60")
	d.logfile    = uci_get("log_file", "/var/log/quarkopen.log")
	d.loglevel   = uci_get("log_level", "info")
	d.has_token  = (uci_get("refresh_token", "") ~= "")
	d.has_app    = (uci_get("app_id", "") ~= "")
	d.has_key    = (uci_get("sign_key", "") ~= "")
	d.use_online = uci_get("use_online_api", "1")

	-- /proc/mounts 判断是否已挂载，不依赖 mount 命令
	local line = sh([[awk -v mp=]] .. q(d.mountpoint) .. [[ ' $2==mp{print $3"|"$4; exit}' /proc/mounts 2>/dev/null]])
	d.mounted, d.fstype, d.opts = false, "-", ""
	if line ~= "" then
		local ft, op = line:match("^(.-)|(.*)$")
		if ft then
			d.mounted = true
			d.fstype  = (ft ~= "") and ft or "-"
			d.opts    = op or ""
		end
	end
	-- 挂载点无响应检测要在 topdirs 取值之后才算，见下方（此处先置 false）
	d.mount_hung = false
	d.ro = (d.opts:match("^ro,") ~= nil) or (d.opts:match(",ro,") ~= nil) or (d.opts:match(",ro$") ~= nil)
	d.allow_other_effective = d.opts:match("allow_other") ~= nil

	d.pid = sh([[cat ]] .. PIDFILE .. [[ 2>/dev/null | tr -d '\n']])
	if not d.pid:match("^%d+$") then d.pid = "" end
	if d.pid ~= "" then
		local up = tonumber(sh([[awk '{printf "%d", $1}' /proc/uptime 2>/dev/null]]))
		local st = tonumber(sh([[awk '{printf "%d", $22}' /proc/]] .. d.pid .. [[/stat 2>/dev/null]]))
		if up and st then
			d.runtime = human_secs(up - math.floor(st / 100))
		else
			d.runtime = "-"
		end
		d.mem = sh([[awk '/VmRSS/{printf "%d MB", $2/1024}' /proc/]] .. d.pid .. [[/status 2>/dev/null]])
		if d.mem == "" then d.mem = "-" end
		d.alive = (sh([[kill -0 ]] .. d.pid .. [[ 2>/dev/null && echo 1]]) == "1")
	else
		d.runtime, d.mem, d.alive = "-", "-", false
	end

	-- 挂载点内容（挂载成功才有意义）。
	-- 注意：不要用 `tr '\n' ' '`——经过 q() 单引号转义后命令会损坏，
	-- 结果为空。取回换行分隔的列表，在 Lua 里替换换行更可靠。
	if d.mounted then
		local raw = sh_timeout([[ls -1 ]] .. q(d.mountpoint) .. [[ 2>/dev/null | head -20]], 3)
		if raw and raw ~= "" then
			d.topdirs = raw:gsub("\n", " "):gsub("%s+$", "")
		else
			d.topdirs = ""
		end
		d.entrycount = sh_timeout([[ls -1 ]] .. q(d.mountpoint) .. [[ 2>/dev/null | wc -l]], 3)
		d.entrycount = d.entrycount:gsub("%s+", "")
		if d.entrycount == "" then d.entrycount = "0" end
		-- 挂载成功但 ls 无输出 → FUSE 卡死
		d.mount_hung = (d.topdirs == "")
		if d.topdirs == "" then d.topdirs = "-" end
	else
		d.topdirs, d.entrycount = "-", "0"
		d.mount_hung = false
	end

	d.logsize = sh([[ls -lh ]] .. q(d.logfile) .. [[ 2>/dev/null | awk '{print $5}']])
	d.logupd  = sh([[date -r ]] .. q(d.logfile) .. [[ '+%m-%d %H:%M' 2>/dev/null]])
	d.logtail = util.exec([[tail -8 ]] .. q(d.logfile) .. [[ 2>/dev/null]])
	if not d.logtail or d.logtail == "" then d.logtail = "(日志为空)" end

	d.fusemod = (sh([[lsmod 2>/dev/null | grep -c '^fuse']]) ~= "0") or fs.access("/dev/fuse")
	d.fusedev = fs.access("/dev/fuse")
	-- 不要叫 version：模板环境里 version 会回退到全局同名变量（ucode bridge 下
	-- 那是个 table），页面就显示成 "table: 0x..."。改叫 ver 避免撞名。
	d.ver = sh([[ ]] .. BIN .. [[ version 2>/dev/null]])

	-- 缓存信息
	d.cache_dir     = uci_get("cache_dir", "")
	d.cache_max_mb  = uci_get("cache_max_mb", "0")
	d.cache_min_free= uci_get("cache_min_free_mb", "0")
	d.cache_ttl_h   = uci_get("dir_cache_ttl_hours", "0")
	d.cache_poll_m  = uci_get("dir_cache_poll_min", "0")
	d.file_cache_on = uci_get("file_cache_enable", "1")
	d.cache_enabled = (d.cache_dir ~= "")
	if d.cache_enabled then
		-- 实际占用：从缓存目录统计，不调外部命令
		local used = sh([[du -sm ]] .. q(d.cache_dir) .. [[ 2>/dev/null | awk '{print $1}']])
		d.cache_used_mb = (used ~= "" and used or "0")
		local files = sh([[find ]] .. q(d.cache_dir) .. [[ -name '*.blk' 2>/dev/null | wc -l | tr -d ' ']])
		d.cache_blocks = (files ~= "" and files or "0")
		local dirs = sh([[find ]] .. q(d.cache_dir) .. [[ -name '*.idx' 2>/dev/null | wc -l | tr -d ' ']])
		d.cache_dirs = (dirs ~= "" and dirs or "0")
		-- 保存的刷新路径（供状态页选择）
		d.saved_paths = {}
		pcall(function()
			local c = require("luci.model.uci").cursor()
			c:foreach(UCI, "quarkopen", function(sec)
				if type(sec.refresh_path) == "table" then
					for _, v in ipairs(sec.refresh_path) do
						if v and v ~= "" then
							d.saved_paths[#d.saved_paths + 1] = v
						end
					end
				elseif type(sec.refresh_path) == "string" and sec.refresh_path ~= "" then
					d.saved_paths[#d.saved_paths + 1] = sec.refresh_path
				end
			end)
		end)
		d.refresh_layers = uci_get("refresh_layers", "2")

		-- 重建状态
		local rstat = sh([[ ]] .. BIN .. [[ cachestatus 2>/dev/null]])
		-- 操作类型 / 路径 / 层数
		-- 注意 gsub 返回两个值，直接赋给字段没问题，但拼进表达式要包一层括号，
		-- 否则第二个返回值（替换次数）会被当成额外参数传下去。
		local op = rstat:match("操作%s*:%s*([^\n]+)") or ""
		op = (op:gsub("%s+$", ""))
		local rp = rstat:match("路径%s*:%s*([^\n]+)") or ""
		rp = (rp:gsub("%s+$", ""))
		local rd = rstat:match("层数%s*:%s*([^\n]+)") or ""
		rd = (rd:gsub("%s+$", ""))
		d.rebuild_op = op
		d.rebuild_path = rp
		d.rebuild_depth = rd
		if rstat:match("进行中") or rstat:match("正在运行") or rstat:match("正在重建") then
			d.rebuild_running = true
			d.rebuild_done = (rstat:match("已缓存%s*:%s*(%d+)") or "0")
			d.rebuild_files = (rstat:match("已遍历%s*:%s*(%d+)") or "0")
			d.rebuild_cur = (rstat:match("当前处理%s*:%s*(.-)\n") or "")
			d.rebuild_elapsed = (rstat:match("已用时%s*:%s*([%d%.]+)") or "0")
		elseif rstat:match("已结束") then
			d.rebuild_running = false
			d.rebuild_done = (rstat:match("缓存目录%s*:%s*(%d+)") or "0")
			d.rebuild_files = (rstat:match("文件项%s*:%s*(%d+)") or "0")
			d.rebuild_failed = (rstat:match("失败%s*:%s*(%d+)") or "0")
			d.rebuild_updated = (rstat:match("更新%s*(%d+)") or "0")
			d.rebuild_unchanged = (rstat:match("未变%s*(%d+)") or "0")
			d.rebuild_elapsed = (rstat:match("总耗时%s*:%s*([%d%.]+)") or "0")
		else
			d.rebuild_running = nil
		end

		-- 缓存目录所在盘的剩余空间
		d.cache_free = sh([[df -m ]] .. q(d.cache_dir) .. [[ 2>/dev/null | tail -1 | awk '{print $4}']])
		if d.cache_free == "" then d.cache_free = "?" end
	else
		d.cache_used_mb, d.cache_blocks, d.cache_dirs, d.cache_free = "0", "0", "0", "?"
	end
	if not d.ver or d.ver == "" then d.ver = "-" end

	local msg, kind = flash_take()
	d.flash, d.flash_kind = msg, kind
	return d
end

-- 菜单层级：挂在「网络存储」(admin/nas) 下，与 Rclone / MergerFS / cifs 同级。
-- 注意：这一级在部分固件的中文界面里显示为「网络存储」，英文是 NAS，
-- 但节点名始终是 admin/nas，不能按显示名去找。
function index()
	if not fs.access(BIN) then return end

	-- 父级「网络存储」：已存在就复用（Rclone 等会建），没有才由我们补建
	local root = node("admin", "nas")
	if root.title == nil or root.title == "" then
		root.title     = _("网络存储")
		root.order     = 45
		root.target    = firstchild()
		root.dependent = false
	end

	local page = node("admin", "nas", "quarkopen")
	page.target    = firstchild()
	page.title     = _("夸克网盘")
	page.order     = 60
	page.dependent = true

	entry({"admin", "nas", "quarkopen", "status"},
		call("action_status"), _("运行状态"), 10).leaf = true
	entry({"admin", "nas", "quarkopen", "status_json"},
		call("action_status_json")).leaf = true
	entry({"admin", "nas", "quarkopen", "config"},
		cbi("quarkopen"), _("配置"), 20).leaf = true
	entry({"admin", "nas", "quarkopen", "logview"},
		call("action_logview"), _("日志"), 30).leaf = true

	entry({"admin", "nas", "quarkopen", "mount"},   post("action_mount")).leaf   = true
	entry({"admin", "nas", "quarkopen", "umount"},  post("action_umount")).leaf  = true
	entry({"admin", "nas", "quarkopen", "restart"}, post("action_restart")).leaf = true
	entry({"admin", "nas", "quarkopen", "check"},   post("action_check")).leaf   = true
	-- log 是 AJAX 取日志内容接口；logview 才是页面
	entry({"admin", "nas", "quarkopen", "log"},     post("action_log")).leaf     = true
	entry({"admin", "nas", "quarkopen", "logsave"}, post("action_logsave")).leaf = true
	entry({"admin", "nas", "quarkopen", "clearlog"},post("action_clearlog")).leaf= true
	entry({"admin", "nas", "quarkopen", "cacherefresh"},post("action_cacherefresh")).leaf = true
	entry({"admin", "nas", "quarkopen", "cachepurge"},  post("action_cachepurge")).leaf   = true
	entry({"admin", "nas", "quarkopen", "refreshlayers"},post("action_refreshlayers")).leaf = true
	entry({"admin", "nas", "quarkopen", "refreshsaved"}, post("action_refreshsaved")).leaf  = true

end

local function back()
	http.redirect(dsp.build_url("admin/nas/quarkopen/status"))
end

function action_status()
	flash_sweep()
	luci.template.render("quarkopen/status", collect())
end

-- 状态 JSON：供状态页 XHR.poll 定时拉取，只回传自动刷新需要的字段。
-- 仿 KSpeeder 的 status 接口模式（luci-app-istoreenhance）。
function action_status_json()
	local d = collect()
	local out = {
		mounted        = d.mounted,
		pid            = d.pid,
		alive          = d.alive,
		runtime        = d.runtime,
		mem            = d.mem,
		entrycount     = d.entrycount,
		cache_used_mb  = d.cache_used_mb,
		rebuild_running= d.rebuild_running,
		rebuild_done   = d.rebuild_done
	}
	http.prepare_content("application/json; charset=utf-8")
	local jsonc = require("luci.jsonc")
	http.write(jsonc.stringify(out))
end

function action_mount()
	-- 走 init.d 启动，让 procd 托管（崩溃能自动拉起）
	sh([[ ]] .. INITD .. [[ start 2>&1]])
	msleep(1)
	local mp = uci_get("mountpoint", "/mnt/quark")
	local st = sh([[ ]] .. BIN .. [[ status 2>/dev/null | grep '^mounted' ]])
	if st:match("yes") then
		flash(tr("挂载成功：") .. mp)
	else
		flash(tr("挂载失败，请查看日志"), "error")
	end
	back()
end

function action_umount()
	-- 必须用 init.d 停：它会让 procd 停止托管。
	-- 直接 quarkopen stop 只杀进程，procd 按 respawn 5 秒内就拉回来，
	-- 用户看到的现象就是"点卸载没反应"。
	local out = sh([[ ]] .. INITD .. [[ stop 2>&1]])
	-- init.d stop 不返回挂载信息，补一条自己的状态说明
	local st = sh([[ ]] .. BIN .. [[ status 2>/dev/null | grep '^mounted' ]])
	if st:match("no") then
		flash(tr("已卸载（服务已停止，不会自动重启）"))
	else
		flash(tr("卸载失败，挂载点仍在：") .. st, "error")
	end
	back()
end

function action_restart()
	sh([[ ]] .. INITD .. [[ restart >/dev/null 2>&1]])
	msleep(2)
	local st = sh([[ ]] .. BIN .. [[ status 2>/dev/null | grep '^mounted' ]])
	if st:match("yes") then
		flash(tr("已重新挂载"))
	else
		flash(tr("重新挂载失败，请查看日志"), "error")
	end
	back()
end

function action_check()
	local out = sh([[ ]] .. BIN .. [[ check 2>&1]])
	if out:match("登录成功") then
		flash(tr("凭据有效：") .. out)
	else
		flash(tr("校验失败：") .. (out ~= "" and out or "-"), "error")
	end
	back()
end

-- AJAX 取日志内容；level=all/E/W/I/D 时服务端按级别过滤，减少传输
function action_log()
	local f = uci_get("log_file", "/var/log/quarkopen.log")
	local lv = http.formvalue("level") or "all"
	local body
	if lv == "all" or lv == "" then
		body = util.exec([[tail -300 ]] .. q(f) .. [[ 2>/dev/null]]) or ""
	else
		-- 日志行格式 "MM-DD HH:MM:SS [E] ..."，grep 匹配级别标记
		body = util.exec([[tail -800 ]] .. q(f) .. [[ 2>/dev/null | grep -F ]] ..
			q("[" .. lv .. "]") .. [[ | tail -300]]) or ""
	end
	http.prepare_content("text/plain; charset=utf-8")
	-- 直接走 L.print，少一层 http.write 的中间调用；
	-- 两者在真实 dispatcher 下等价，但这样在桥接环境里更稳。
	local out = _G.L and _G.L.print
	if type(out) == "function" then
		out(body)
	else
		http.write(body)
	end
end

-- 独立日志页
function action_logview()
	flash_sweep()
	local f = uci_get("log_file", "/var/log/quarkopen.log")
	local d = {}
	d.logfile  = f
	d.loglevel = uci_get("log_level", "info")
	d.logmaxkb = uci_get("log_max_kb", "1024")
	d.logsize  = sh([[ls -lh ]] .. q(f) .. [[ 2>/dev/null | awk '{print $5}']])
	d.logtail  = util.exec([[tail -300 ]] .. q(f) .. [[ 2>/dev/null]]) or ""
	if d.logtail == "" then d.logtail = "(日志为空)" end
	luci.template.render("quarkopen/log", d)
end

-- 保存日志设置（从独立日志页提交）
function action_logsave()
	local c = require("luci.model.uci").cursor()
	local level = http.formvalue("log_level") or "info"
	local file  = http.formvalue("log_file") or "/var/log/quarkopen.log"
	local maxkb = http.formvalue("log_max_kb") or "1024"
	if level ~= "error" and level ~= "warn" and level ~= "info" and level ~= "debug" then
		level = "info"
	end
	if not maxkb:match("^%d+$") then maxkb = "1024" end
	if file == "" then file = "/var/log/quarkopen.log" end
	c:set(UCI, SEC, "log_level", level)
	c:set(UCI, SEC, "log_file", file)
	c:set(UCI, SEC, "log_max_kb", maxkb)
	c:commit(UCI)
	-- 重启服务让新的日志级别/路径/大小生效
	sh([[ ]] .. INITD .. [[ restart >/dev/null 2>&1]])
	flash(tr("日志设置已保存，服务已重启生效"))
	http.redirect(dsp.build_url("admin/nas/quarkopen/logview"))
end

-- 重建全盘目录缓存。要递归遍历整个网盘，几百个目录要跑几分钟，
-- 同步执行会让 LuCI 请求超时，所以丢到后台，状态页显示进度。
-- 全盘重建会发几百个网盘请求，可能触发限流。
-- 加两道保护：必须是 POST，且必须带确认标记，避免误触发。
function action_cacherefresh()
	local logf = "/var/log/quarkopen-rebuild.log"
	if http.formvalue("confirm") ~= "1" then
		flash(tr("重建全盘目录缓存需要确认，请从状态页按钮操作"), "error")
		back()
		return
	end
	-- 已有实例在跑就别重复启动
	local running = sh([[ ]] .. BIN .. [[ cachestatus 2>/dev/null | grep -c '正在重建']])
	if running == "1" then
		flash(tr("已在重建中，请等待完成"))
		back()
		return
	end
	sh([[( ]] .. BIN .. [[ cacherefresh > ]] .. q(logf) .. [[ 2>&1 &) 2>/dev/null]])
	msleep(1)
	flash(tr("已开始重建全盘目录缓存，过程需要几分钟，可点「刷新」查看进度"))
	back()
end

-- 按层级刷新：默认层数从配置读，也可在状态页临时指定层数
function action_refreshlayers()
	local logf = "/var/log/quarkopen-refresh.log"
	local layers = http.formvalue("layers") or ""
	local path = http.formvalue("path") or ""
	local running = sh([[ ]] .. BIN .. [[ cachestatus 2>/dev/null | grep -c '正在重建']])
	if running == "1" then
		flash(tr("已有刷新任务在跑，请等待完成"))
		back()
		return
	end
	local args = ""
	if layers ~= "" and layers:match("^%d+$") then
		args = args .. " " .. layers
		if path ~= "" then
			args = args .. " " .. q(path)
		end
	end
	sh([[( ]] .. BIN .. [[ refreshlayers]] .. args .. [[ > ]] .. q(logf) .. [[ 2>&1 &) 2>/dev/null]])
	msleep(1)
	flash(tr("已开始按层刷新，可点「刷新」查看进度"))
	back()
end

-- 刷新配置里保存的所有路径
function action_refreshsaved()
	local logf = "/var/log/quarkopen-refresh.log"
	local running = sh([[ ]] .. BIN .. [[ cachestatus 2>/dev/null | grep -c '正在重建']])
	if running == "1" then
		flash(tr("已有刷新任务在跑，请等待完成"))
		back()
		return
	end
	local n = sh([[ ]] .. BIN .. [[ refreshsaved 2>&1 | tail -1]])
	sh([[( ]] .. BIN .. [[ refreshsaved > ]] .. q(logf) .. [[ 2>&1 &) 2>/dev/null]])
	msleep(1)
	flash(tr("已开始刷新保存的路径，可点「刷新」查看进度"))
	back()
end

function action_cachepurge()
	local out = sh([[ ]] .. BIN .. [[ cachepurge 2>&1]])
	flash(tr("缓存已清空：") .. (out ~= "" and out or "-"))
	back()
end

function action_clearlog()
	local f = uci_get("log_file", "/var/log/quarkopen.log")
	sh([[: > ]] .. q(f) .. [[ 2>/dev/null]])
	flash(tr("日志已清空"))
	http.redirect(dsp.build_url("admin/nas/quarkopen/logview"))
end
