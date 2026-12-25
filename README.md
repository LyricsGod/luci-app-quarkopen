# luci-app-quarkopen

夸克网盘直挂本地 —— 一个自研的 OpenWrt / iStoreOS 挂载程序。按 OpenWrt 规范拆成两个包：架构相关的 `quarkopen`（二进制、init 脚本、UCI 配置）和架构无关的 `luci-app-quarkopen`（LuCI 页面与 ACL，`PKGARCH:=all`）。整套代码用 C 语言独立实现，
单个可执行文件，直接读写 `/dev/fuse`，不链接任何第三方网盘挂载框架。

```
夸克开放平台 API  ──►  quarkopen（单文件 C 程序，~150KB）  ──►  /mnt/quark（内核 FUSE 文件系统）
                           │
                           ├─ SHA256 请求签名（x-pan-token）
                           ├─ FUSE 协议直连 /dev/fuse（不链 libfuse）
                           ├─ HTTP 走 dlopen(libcurl.so.4)（不需要 libcurl-dev）
                           ├─ FUSE 线程池 + 顺序预读 + 块加载锁
                           ├─ 内存/磁盘三级目录缓存 + 原子写入的块缓存
                           └─ LuCI 管理界面 + procd 服务
```

## 特性

| 能力 | 状态 | 说明 |
|---|---|---|
| 目录浏览 / 读取 | ✅ 实测 | Range 请求按块读，看片拖动进度条直接命中 |
| 新建目录 / 上传 | ✅ 实测 | 大文件自动分片（part_size 由服务端给，通常 4MB） |
| 改名 / 移动 / 删除 | ✅ 实测 | 节点表与目录缓存同步更新 |
| 秒传 | ✅ | 服务端命中哈希时直接完成，不上传字节 |
| 目录缓存 | ✅ | 内存 + 磁盘双份，落盘持久化，可设 TTL 与轮询，支持手动刷新 |
| 文件块缓存 | ✅ | 按块缓存视频数据，重播/拖动零网盘请求 |
| 顺序预读 | ✅ | 检测顺序播放，后台预取后续块；随机读自动跳过 |
| 缓存容量控制 | ✅ | 上限 + 磁盘保留双保险，LRU 自动淘汰，支持只释放文件块缓存 |
| 只读挂载 | ✅ | `read_only=1` 时挂载为 `MS_RDONLY` |
| 容量显示 | ✅ | `df` 与 LuCI「状态 → 存储」显示夸克网盘真实容量/已用（`/open/v1/user/get_vip_info`，60s 缓存；查询失败用 1 PiB 占位，不再显示本地根分区容量）；LuCI「夸克网盘 → 运行状态」另显示会员等级（`vip_type`）与到期日期 |
| 并发安全 | ✅ | 节点表/句柄表加锁、缓存原子写、token 刷新 single-flight |
| LuCI 管理界面 | ✅ | 配置页 + 运行状态页 + 日志查看 |
| 开机自启 | ✅ | procd 托管，崩溃自动拉起 |

**已知限制**：夸克 Open API 不支持随机写（没有 append/pwrite 接口）。
所以文件写入（`CREATE` 和写打开）都会先落到本地临时文件，在 `close()` 时整文件上传。
这意味着：**边写边看（比如直接往挂载点里 wget 大文件再同时播放）不行**，必须等写完；
非 0 的 `truncate()` 会返回 `EOPNOTSUPP`（不支持随机截断）。

## 缓存机制（为 Jellyfin 优化）

Jellyfin 的访问模式很有特点：**目录扫描极频繁，视频数据基本只读一次**。缓存按这个特点分两层：

### 目录缓存（内存 + 磁盘双份）

扫描媒体库时 Jellyfin 会反复遍历目录树。这层缓存收益最大，采用三级读取：

1. **内存优先**：内存目录缓存命中，零磁盘 I/O、零 API
2. **磁盘兜底**：内存没有就读 `cache_dir/dirs/*.idx`，并自动回填内存
3. **API 兜底**：两级都没有才请求网盘，结果同时写入内存和磁盘

- 启动时自动把磁盘缓存的目录树**预热**回内存（只读缓存、不打 API），
  所以重启后首次访问也是内存命中
- `dir_cache_size` 控制内存缓存目录数（默认 4096），`mem_cache_mb` 控制内存目录缓存
  的字节上限（默认 64MB，0=不限）；大内存机器可调大，目录访问可全部在内存完成
- 一个 fid 在内存里**只保留一份**：并发首访回填时替换旧项而不是追加，失效时删掉全部副本
- 有效期默认 72 小时（内存与磁盘共用），到期自动全量刷新；填 0 时磁盘缓存不过期，
  内存缓存按 `cache_ttl`（秒）过期
- 可设轮询间隔（默认关闭），周期性刷新根目录
- 增删改文件时对应目录缓存自动失效（内存和磁盘同步更新）；新建/上传成功后直接
  upsert 新条目，不必回查整个列表
- `.idx` 先写临时文件（带 pid+线程号）再 `fsync` + `rename`；读取时校验条目数，
  截断/损坏的文件一律当未命中并删除，不会出现"目录里凭空少文件"
- 内存命中时只做一次磁盘签名比对（锁外 `stat`），独立进程（`cacherefresh` /
  `refreshlayers`）刷新磁盘缓存后主进程能立即感知

实测：API 列目录 279ms → 缓存命中 0.1ms。

### 文件块缓存

视频按固定块（默认 **8MB**）缓存到 `cache_dir/files_8MB/`：

- 首次播放：正常从网盘流式读取，同时写入缓存
- **重播同一段：零网盘请求**（实测 4.31s → 0.004s）
- **拖回看过的地方：零网盘请求**（实测 0.98s → 0.001s）
- 拖动到没看过的地方：只请求该位置附近的块

块写入是**原子**的：先写 `<block>.tmp.<pid>.<tid>` 再 `rename`，读线程永远看不到写了一半的块。
只缓存完整块：整块必须等于块大小、末块必须等于文件剩余大小，否则拒绝写入；
读/判断命中时也按文件大小校验，残缺块（掉电、崩溃留下）会被删除并按未命中处理。

缓存目录名带块大小：整 MB 的块用 `files_<N>MB`（兼容已有缓存），非整 MB 的用
`files_<字节数>B`。修改块大小后旧缓存自动隔离，不会因块号错位读到错误数据。

每个 fid 目录下的 `.index` 记录各块的 LRU 序号，读-改-写由分段锁保护（同一 fid
目录串行、不同目录并行），临时文件名唯一；热点块落后不到 16 个序号时不重复重写索引。

### 顺序预读（借鉴 rclone 的 VFS 预取思路）

连续读取 2 个块后，判定为顺序播放，后台线程会把后续若干块（默认 `prefetch_blocks`
= 8 块 = 64MB）提前取回缓存。拖动进度条时块号跳跃会立即重置计数，不触发预读，不浪费流量。

- 预读任务全部是值拷贝，不持有文件句柄指针，播放结束释放句柄也不受影响
- 有界队列（64），满了直接丢弃，绝不阻塞播放
- 与正常读取共用块锁 + 缓存二次检查，不会重复下载同一块
- 只接受完整块写入缓存；HTTP 响应必须是 206（偏移 0 才允许 200），超出请求范围的
  数据会中止传输，忽略 Range 的 200 全文件响应、HTML 错误页都会被拒绝，不会写进缓存

配置：`prefetch_blocks`（填 0 关闭）。

### 按层刷新与指定目录刷新

全盘重建要遍历几百个目录、耗时几分钟，日常没必要。有两种更轻的方式：

**按层级刷新**：只刷某个目录往下 N 层（默认 2 层 = 根目录 + 第一层子目录）。

```sh
quarkopen refreshlayers          # 用配置里的默认层数（2 层），从根目录
quarkopen refreshlayers 3        # 往下 3 层
quarkopen refreshlayers 2 "/动漫"  # 从 /动漫 起刷 2 层
quarkopen refreshlayers 0 "/电影"  # 0 = 不限层数，等同该目录下全量重建
```

按层刷新是**增量对比**：只更新内容有变化的目录，不删除已有缓存。

**指定目录刷新（可保存）**：把常用目录存进配置，状态页一键刷新。

```uci
option refresh_layers '2'

list refresh_path '/动漫 2'      # 路径 + 层数
list refresh_path '/电影 3'
list refresh_path '/剧集'        # 省层数则用 refresh_layers
```

```sh
quarkopen refreshsaved          # 依次刷新上面保存的所有路径
```

LuCI 状态页有对应的下拉框（选层数 + 选路径）和「一键刷新全部保存路径」按钮，
配置页的「按层刷新」区块可以增删路径。

后台刷新任务用 `flock` 互斥（`/var/lock/quarkopen-refresh.lock`），连点按钮不会并发跑多个
重建进程；状态页通过 `cachestatus` 显示实时进度。

### 容量控制（防止占满硬盘）

三道保险同时生效：

1. `cache_max_mb` —— 缓存总容量上限，达到后按 LRU 淘汰
2. `cache_min_free_mb` —— 磁盘剩余低于此值就停止写缓存
3. `cache_evict_mb` —— 达到上限时**一次性批量释放**这么多空间（默认 5GB），
   而不是每写入一块就删一块；避免缓存长期贴在上限、反复全盘扫描与逐块删除
   造成的 I/O 抖动和刚取回的块被立刻淘汰

容量判断与淘汰使用同一套阈值（容量上限 + 磁盘保留），不会出现"判断说放不下、
淘汰说没触发"的死角。LRU 顺序用单调递增序号记录（不依赖文件时间戳——同一秒内写入的
多个块时间戳相同，部分文件系统还会截断纳秒，用时间戳排序会删错对象）。

手动清理有两个入口：

- **释放文件块缓存**（状态页按钮 / `quarkopen cachepurge blocks`）：只删所有 `files_*`
  目录，保留目录缓存（`.idx`），下次播放重新下载块即可
- **清空缓存**（`quarkopen cachepurge` 或 `cachepurge all`）：文件块与目录缓存一起清空；
  `cachepurge dirs` 只清目录缓存

清理时先把目录整体改名再删，并发的写入不会出现"边删边写"。

## 依赖

运行时只要两样，OpenWrt 固件基本都自带：

- 内核 `fuse` 模块 → `/dev/fuse`（没有就 `opkg install kmod-fuse`）
- `libcurl.so.4` 运行时库（**不需要** libcurl 开发包，代码用 `dlopen` 拿符号）

编译需要 `gcc` + `make`。交叉编译直接换 `CC`：

```sh
make CC=aarch64-openwrt-linux-musl-gcc
```

仓库的 GitHub Actions 会自动为常见 OpenWrt 架构交叉编译并上传 `.ipk`，
见下方「自动编译」与 `.github/workflows/build.yml`。

## 安装

### 方式一：opkg 安装包（推荐）

从本仓库 Releases 下载对应架构的两个 `.ipk`，或自己打包：

```sh
./build-ipk.sh
# 产出：
#   dist/quarkopen_<版本>-<release>_<架构>.ipk
#   dist/luci-app-quarkopen_<版本>-<release>_all.ipk
opkg install dist/quarkopen_1.4.7-1_x86_64.ipk \
            dist/luci-app-quarkopen_1.4.7-1_all.ipk
```

`quarkopen` 是架构相关的二进制/服务包，`luci-app-quarkopen` 是架构无关的 LuCI 包
（依赖 `quarkopen` 与 `luci-compat`）。打包脚本会读取本机架构；交叉编译环境可指定：

```sh
ARCH=aarch64_cortex-a53 ./build-ipk.sh
```

从旧版单包（1.4.5 及之前）升级时，先卸载旧包再安装两个新包（`/etc/config/quarkopen`
作为 conffile 会保留）：

```sh
opkg remove luci-app-quarkopen
opkg install dist/quarkopen_<版本>-<release>_<架构>.ipk \
            dist/luci-app-quarkopen_<版本>-<release>_all.ipk
```

卸载时**配置和缓存都会保留**，不会误删凭据和已缓存的视频：

```sh
opkg remove luci-app-quarkopen quarkopen
```

### 方式二：直接跑脚本

```sh
make                 # 产出 quarkopen/src/quarkopen
./install.sh         # 装到 /usr/bin + LuCI + init.d
```

然后：

1. LuCI → **网络存储 → 夸克网盘 → 配置**，填 `refresh_token` / `app_id` / `sign_key`，
   并在「缓存目录」填一个大容量磁盘上的路径（出厂默认为空 = 不落盘缓存）
2. 回 **运行状态** 点「校验凭据」，看到 user_id 就说明通了
3. 点「挂载」，`ls /mnt/quark` 就能看到网盘内容

命令行等价操作：

```sh
quarkopen check                 # 校验凭据，打印 user_id
quarkopen ls /                  # 不进 FUSE，直接列网盘目录
quarkopen ls "/动漫/成龙历险记"
quarkopen run                   # 前台挂载（调试看日志）
quarkopen daemon                # 后台挂载
quarkopen status                # 查看状态
quarkopen stop                  # 卸载
quarkopen get /动漫/x.mp4 ./x.mp4   # 直接下载单个文件
quarkopen cacheinfo             # 查看缓存占用与配置
quarkopen cacherefresh          # 手动全量刷新目录缓存
quarkopen cachepurge            # 清空全部缓存
quarkopen cachepurge blocks     # 只释放文件块缓存（保留目录缓存）
quarkopen cachepurge dirs       # 只清空目录缓存
quarkopen cachestatus           # 查看重建进度
quarkopen refreshlayers [层数] [路径]   # 按层刷新（默认 2 层）
quarkopen refreshsaved          # 刷新配置里保存的所有路径
```

## 凭据怎么来

`refresh_token` / `app_id` / `sign_key` 来自夸克开放平台的应用授权。
夸克官方没有开放 `refresh` 接口，所以 `access_token` 过期后需要一个中转服务来换
（配置项 `online_api_url`，默认 `https://api.oplist.org/quarkyun/renewapi`，与 OpenList 社区用的是同一个中转服务）。
换回来的新 token 会自动写进 `/etc/quarkopen/state.json`（权限 0600，先写临时文件再
`fsync`+`rename`，掉电不会留下半截 JSON）。
多个线程同时遇到 token 过期时只会刷新一次（single-flight），其余线程等待后复用新 token。

不想用第三方中转，就把 `use_online_api` 关掉，然后自己定期更新 `access_token`。

## 配置项

配置文件 `/etc/config/quarkopen`（UCI），也能用 `QM_*` 环境变量覆盖，方便调试。
数值项在加载时会做范围钳制（越界值自动改到边界并写日志），LuCI 配置页也有对应的
`range`/路径校验。

| 配置 | 默认 | 说明 |
|---|---|---|
| `refresh_token` | — | **必填**，长期凭据 |
| `app_id` | — | **必填**，参与 `x-pan-client-id` |
| `sign_key` | — | **必填**，参与 `x-pan-token` 的 SHA256 |
| `access_token` | 空 | 留空则首次运行自动换 |
| `mountpoint` | `/mnt/quark` | 挂载点，不存在会自动建；不得为 `/` 或系统目录 |
| `root_folder_id` | `0` | `0` = 网盘根；也可填某个子目录的 fid |
| `allow_other` | `1` | 要让 Jellyfin / Docker 读到必须开 |
| `read_only` | `0` | 打开后整个挂载点只读 |
| `cache_ttl` | `15` | LOOKUP 极短期缓存秒数；目录缓存 TTL 跟随 `dir_cache_ttl_hours` |
| `attr_timeout` | `60` | 属性缓存秒数，影响 `ls` 速度 |
| `dir_cache_size` | `4096` | 内存目录缓存条数上限，大内存可调大 |
| `mem_cache_mb` | `64` | 内存目录缓存字节上限（MB），0=不限（需手动写 UCI） |
| `read_ahead_kb` | `1024` | FUSE 预读窗口（KB） |
| `fuse_workers` | `8` | FUSE 请求处理线程数（1–64） |
| `prefetch_workers` | `4` | 顺序预读并发线程数（1–32） |
| `cache_dir` | 空 | 缓存根目录，**必须放在大容量盘**；留空 = 不落盘缓存 |
| `cache_max_mb` | `20480` | 缓存容量上限（MB），0=不限 |
| `cache_min_free_mb` | `2048` | 磁盘保留空间（MB） |
| `cache_evict_mb` | `5120` | 缓存满后一次性释放的容量（MB），0=只腾出所需空间 |
| `dir_cache_persist` | `1` | 目录缓存是否落盘 |
| `dir_cache_ttl_hours` | `72` | 目录缓存有效期（小时）；0 = 磁盘不过期、内存按 `cache_ttl` |
| `dir_cache_poll_min` | `0` | 目录轮询间隔（分钟），0=不轮询 |
| `file_cache_enable` | `1` | 文件块缓存开关 |
| `file_cache_block_kb` | `8192` | 缓存块大小（KB，64–65536），4K 视频建议 8192 |
| `prefetch_blocks` | `8` | 顺序预读后续块数（0–64），0=关闭 |
| `refresh_layers` | `2` | 「按层刷新」默认层数，0=不限 |
| `refresh_path` | — | 保存的刷新路径（UCI list），格式 `<路径> [层数]` |
| `log_file` | `/var/log/quarkopen.log` | `/var` 是内存盘，要留存请改到 `/mnt` 下；只能放在 `/var/log`、`/tmp`、`/mnt` 白名单目录 |
| `log_level` | `info` | `error` / `warn` / `info` / `debug` |
| `log_max_kb` | `1024` | 日志大小上限（KB），超限保留后半段；0=不限 |

## 实现要点

### 并发线程模型

程序内部有**两套独立的线程池**，各自配一个生产者-消费者队列（环形缓冲区 + mutex + 条件变量）：

```
主循环（单线程）
  └─ poll(/dev/fuse, 500ms) → read() → 请求拷贝到堆 → qpush() 入队（容量 512，满则阻塞背压）
                                │
        ┌───────────────────────┴────────────────────────┐
        │ FUSE 工作线程池（fuse_workers，默认 8）           │
        │   worker_main → qpop → dispatch(opcode)          │
        │   LOOKUP / READ / READDIR / GETATTR ... 并发处理   │
        └───────────────────────┬────────────────────────┘
                                │ 检测到顺序读
                                ↓ prefetch_on_read()
        ┌──────────────────────────────────────────────────┐
        │ 预读 worker 池（prefetch_workers，默认 4）          │
        │   并发下载后续块 → 写缓存（块锁防重复）              │
        └──────────────────────────────────────────────────┘
```

**1. FUSE 工作线程池**：主循环从 `/dev/fuse` 读到请求后 `malloc`+`memcpy` 一份入队（因为 fd 缓冲区会复用）；N 个 worker 并发 `qpop`，按 opcode 分发处理。队列满时生产者阻塞在 `cond_space`，避免无限堆积。`malloc` 失败或线程池停止时会给请求回错误（ENOMEM/ENODEV），不会静默丢弃让内核永久等待。工作线程与预读线程的栈显式设为 512KB（musl 默认 128KB 不够 curl/TLS 握手用）。

**2. 预读 worker 池**：独立的队列（容量 64）。检测到连续顺序读（块号增量 0 或 1，连续 2 次）后，把后续 `prefetch_blocks` 个块作为任务投递；M 个 worker 并发下载。任务**完全自包含**（持有 fid、直链字符串副本，不持有 `fh_ent`/`node` 指针），播放结束释放句柄也不会 use-after-free。拖动进度条（块号跳跃）会重置计数，**不触发预读**，不浪费流量。出队时槽位指针立即清空，退出时只释放队列里剩余的任务（否则会对已处理的任务二次 free）。

**3. 退出**：`SIGTERM`/`SIGINT` 只置停止标志，主循环 `poll` 每 500ms 检查一次，随后依次停预读、停线程池、卸载，再由 `main` 删除 pidfile 并保存 token 状态。`stop_service` 会等挂载点和进程都消失（最多 10 秒），不会留下无主 FUSE。

**4. 锁的分工**：

| 锁 | 保护对象 |
|---|---|
| `g_q.lock` / `g_pfq.lock` | 两个任务队列 |
| `g_reply_lock` | 串行化所有 `/dev/fuse` 回复写入（`reply_ok`/`reply_err` 共用），否则多个 worker 的 `writev` 会交错损坏回复，导致请求丢失、Jellyfin 卡在 lookup |
| `g_block_locks[64]` | 哈希块锁：同一块串行加载、不同块并行，防止并发 READ 重复下载同一块 |
| `g_fs.lock` | 节点表（查找/新增/FORGET/改名重写路径）、句柄表（分配/引用计数/释放）、nodeid 自增 |
| `f->dlock` / `f->dcond` | 每文件直链刷新：single-flight，网络调用在锁外，其余线程等条件变量 |
| `f->pflock` | 每文件预读状态 |
| `g_write_lock` | 写操作（上传）串行化 |
| `g_cache_lock` | 内存目录缓存（去重/失效/过期回收/字节上限） |
| `g_dir_lock` | 磁盘目录缓存（`.idx`）读-改-写 |
| `g_idx_locks[64]` | 块索引 `.index` 分段锁：同一 fid 目录串行 |
| `g_token_lock` / `g_token_cond` | `access_token` 刷新 single-flight |
| `g_retry_lock` | 429/5xx 全局退避冷却 |
| `C.lock` / `C.stat_lock` | 重建状态 / 缓存占用统计 |
| `g_log_lock` | 日志写入与轮转（避免 `fclose` 与别的线程 `fprintf` 竞争） |

节点表对外只暴露**快照**（`node_snap`），各 op 不在锁外持有 `node` 指针；`FORGET` 在锁内
扣减 `nlookup`，归零才释放，根节点固定 nodeid 1 永不回收。句柄表带引用计数：在途 READ
与 RELEASE 并发时，资源等引用归零才真正释放。`READDIR` 不再为每个条目建节点——已有节点
用真实 nodeid，没有的用 fid 派生的稳定 ino（之前每个条目都建节点且 `nlookup++`，内核
不会为这些 ino 发 FORGET，节点永不回收）。

线程数由 `fuse_workers`（1–64）和 `prefetch_workers`（1–32）配置，启动时钳制范围并按配置值创建；改完需重启生效。实测单路网盘约 5–20 MB/s，8 路并发可达 70+ MB/s，所以多线程预读能显著改善 4K 播放流畅度。

请求签名规则：

```
x-pan-tm    = 13 位毫秒时间戳
x-pan-token = SHA256( METHOD & PATH & tm & SignKey )
req_id      = uuid4
请求头       x-pan-client-id: AppID
query       req_id=...&access_token=...
```

上传的 `proof` 校验（服务端用来确认客户端真的读过文件）：

```
proof_seed1 = MD5(user_id + x-pan-token)
proof_seed2 = MD5(file_size)
index       = int(MD5(seed)[:16], 16) % file_size
proof_codeN = base64( file[index .. index+8] )
```

几个踩过的坑，代码里都标了注释：

- **上传必须用流式 PUT**，不能用 `CURLOPT_POSTFIELDS`——后者会让 curl 自动加
  `Content-Type: application/x-www-form-urlencoded`，破坏 OSS 预签名，直接 403 `SignatureDoesNotMatch`。
- **`sha1` 不能传空**，服务端报 `Bad Parameter: [sha1 is null]`。
- **`common_headers` 要及时复制**，JSON 树释放后指针就悬垂了，表现为分片 PUT 403。
- **ETag 要原样带回**，OSS 返回的带双引号，`upload_finish` 要原值；解析时只在行首匹配 `etag:`。
- **根节点 nodeid 必须固定为 1**，且永不回收，否则后续请求全部 `ESTALE`。
- **建目录/上传后列表有几秒延迟**，所以 `LOOKUP` 与 `mkdir` 后查找都带重试（重试时同时清内存与磁盘缓存，否则永远读到第一次写入的旧列表）。
- **FUSE 必须实现 STATX（opcode 52）**，否则新版 `stat()`/`statx()` 会卡死；
  未知 opcode 要回 `ENOSYS`，不能静默丢弃。
- **同一块并发未命中会重复下载**，用哈希块锁串行化同一块、放行不同块。
- **下载响应必须校验**：只接受 206（偏移 0 才允许 200），超出请求范围的数据中止传输，拒绝 HTML 错误页；否则 CDN 返回的登录页/忽略 Range 的整文件响应会被当成文件数据写进缓存。
- **整文件 GET 会被 CDN 限速**：不带 Range 的整文件下载（以及开放式 `bytes=0-`）实测只有 ~0.1MB/s，`quarkopen get` 必须按带明确范围的 Range 分块下载（64MB 一块，8MB 块只有 16MB/s、64MB 块能到 40MB/s 以上），否则大文件要下一个多小时。
- **块写入必须原子**：原地 `O_TRUNC` 写 + 读线程并发会读到半截块；先写临时文件再 `rename`，并且只接受完整块。
- **`.index` 必须加锁**：多线程共用同一个 tmp 读-改-写会互相截断，实测 1200 个块的索引只剩 44 条。
- **内存目录缓存要去重**：并发首访会回填多份，失效只删一份的话旧列表会继续返回。
- **超时看门狗不能依赖 `nixio.nanosleep(0.1)`**：本固件只接受整数秒，被 `pcall` 吞掉后变成不睡，命令还没跑完就被杀掉。
- **上传路径不能把 64KB 缓冲放栈上**：musl 默认线程栈 128KB，叠加 curl/TLS 握手会栈溢出；哈希缓冲改堆分配、线程栈显式 512KB。
- **token 刷新要 single-flight**：多个线程同时遇到过期会互相覆盖轮换后的 `refresh_token`，可能永久掉登录。
- **HTTP 状态码要进重试**：网关返回 HTML 的 429/502 原本被当成成功，绕过了退避重试。

## 目录结构

```
quarkopen/
  Makefile        OpenWrt 包配方（架构相关：二进制 + init/config）
  src/
    hash.c/h        SHA256 / SHA1 / MD5 / Base64，自己实现，不链 libcrypto
    json.c/h        精简 JSON 解析 + 构造器，不链第三方 JSON 库
    util.c/h        日志、字符串、路径、UCI 配置读取、单调时钟
    http.c/h        dlopen(libcurl) 的 HTTP 客户端，含流式 PUT / Range GET
    quark.c/h       夸克 Open API 客户端：签名、目录、下载直链、分片上传、内存目录缓存
    cache.c/h       磁盘缓存：目录缓存持久化、文件块缓存、LRU 淘汰、容量控制、清理
    fuse_kernel.h   FUSE 内核协议结构定义（不依赖 linux-headers）
    fs.c/h          FUSE 文件系统：节点表、句柄、线程池、预读、各 opcode 处理
    main.c          命令行入口：run/daemon/stop/status/check/ls/get/cache*/refresh*
  files/
    quarkopen.config              默认配置
    quarkopen.init                procd 服务脚本
luci-app-quarkopen/
  Makefile        OpenWrt LuCI 包配方（PKGARCH:=all）
  luasrc/
    controller/quarkopen.lua     菜单与动作
    model/cbi/quarkopen.lua      配置页
    view/quarkopen/status.htm    状态页
    view/quarkopen/log.htm       日志页
  root/usr/share/rpcd/acl.d/luci-app-quarkopen.json  LuCI 权限
Makefile         顶层便捷构建入口（实际编译在 quarkopen/src/）
build-ipk.sh     打包成两个 opkg 安装包
install.sh       直接安装到系统
.github/workflows/build.yml   多架构自动编译
tests/
  unit_test.c         离线单元测试（哈希/JSON/路径/UCI）
  fuse_proto_test.py  FUSE 协议级联调（socketpair 假装内核，真实打 API）
  run_tests.sh        测试入口
```

`quarkopen/` 与 `luci-app-quarkopen/` 都是标准 OpenWrt 包目录，仓库根目录可以直接作为
OpenWrt feed 使用；`build-ipk.sh` 则用于不依赖 OpenWrt SDK 的独立打包。

## 自动编译

GitHub Actions 在 push / tag / 手动触发时为以下 OpenWrt 常见架构交叉编译，
并把两个 `.ipk` 作为构建产物上传（打 tag 时同时发布到 Releases）：

| 架构 | 文件名标识 | .ipk 内 Architecture（opkg 架构名） | OpenWrt target |
|---|---|---|---|
| x86_64 | `x86_64` | `x86_64` | x86/64 |
| ARMv8 (Cortex-A53/A72 等) | `aarch64_cortex-a53` | `aarch64` | armsr/armv8 |
| ARMv7 (硬浮点) | `arm_cortex-a7` | `arm` | armsr/armv7 |
| MIPS (大端, ath79) | `mips_24kc` | `mips` | ath79/generic |
| MIPS (小端, mt7621) | `mipsel_24kc` | `mipsel` | ramips/mt7621 |

交叉编译工具链来自 OpenWrt 官方 24.10 SDK（自带 musl 工具链），
产出的二进制与 OpenWrt ABI 完全一致；SDK 按架构缓存在 `.toolchains`，
缓存 key 带上 SDK 版本（`OW_VER`），升级 SDK 后不会命中旧工具链缓存。

每个架构产出两个包：架构相关的 `quarkopen_<版本>-<release>_<架构>.ipk` 与
架构无关的 `luci-app-quarkopen_<版本>-<release>_all.ipk`。二进制为 `/usr/bin/quarkopen`。

**`.ipk` 可直接用 opkg 安装**：`quarkopen` 的 `Architecture` 字段写的是 opkg 识别的架构名
（如 `aarch64`、`arm`、`mips`、`mipsel`），与设备 `opkg print-architecture`
输出精确匹配，不会出现 "incompatible architecture"；`luci-app-quarkopen` 的
`Architecture` 为 `all`。安装示例：

```sh
opkg install quarkopen_1.4.7-1_aarch64_cortex-a53.ipk \
            luci-app-quarkopen_1.4.7-1_all.ipk
```

同一架构名可能覆盖多个子型号（如所有 aarch64 设备共用一个包），
文件名里的子类型只是便于区分构建目标，不影响安装兼容性。

## 测试

```sh
sh tests/run_tests.sh unit    # 离线，38 项
sh tests/run_tests.sh         # 含 FUSE 协议测试，需要凭据
```

`fuse_proto_test.py` 的测试**不需要 `/dev/fuse` 也不需要 mount 权限**：它用 `socketpair`
假装内核，按真实 FUSE ABI 收发请求，覆盖 `INIT / LOOKUP / GETATTR / OPENDIR / READDIR /
OPEN / READ / WRITE / CREATE / MKDIR / RENAME / UNLINK / RMDIR / STATFS / FORGET`，
并真实读写网盘上的文件（测试完自动清理）。

> 开发时另有一套离线并发/缓存一致性测试（缓存层 harness + 假内核端到端），
> 覆盖块撕裂读、`.index` 并发、截断 `.idx`、内存缓存去重、节点表并发、响应校验、
> 写路径与 SIGTERM 退出等场景；不联网、不挂载，可在无凭据环境下运行。

## 卸载

```sh
opkg remove luci-app-quarkopen quarkopen   # opkg 安装的
./install.sh uninstall                     # 脚本安装的
```

两种方式都只删程序与 LuCI 文件，保留 `/etc/config/quarkopen` 和缓存目录。
卸载前会走 `init.d stop` 让 procd 停止托管，再等挂载点从 `/proc/mounts` 消失，
不会留下无主 FUSE。

> 从旧名称 `quarkmount` 升级：安装新包时会自动迁移 `/etc/config/quarkmount` 与 `/etc/quarkmount/state.json` 到新路径，并移除旧版二进制、init 脚本和 LuCI 文件，避免新旧两份并存。

## 打包说明

`build-ipk.sh` 生成的 `.ipk` 是 **gzip 压缩的 tar**，不是传统的 ar 归档：

```
quarkopen_1.4.7-1_x86_64.ipk          (gzip)   # 架构相关
├── ./debian-binary            内容 "2.0\n"
├── ./data.tar.gz              文件树
└── ./control.tar.gz           元信息 + preinst/postinst/prerm/postrm

luci-app-quarkopen_1.4.7-1_all.ipk    (gzip)   # 架构无关
└── 同样的三段结构
```

这点很关键：OpenWrt 24.10 起 opkg 改用这个格式，用 GNU `ar` 打出来的包会报
`Malformed package file`（而且 GNU ar 还会给短文件名加 `/` 后缀，opkg 也不认）。

包内依赖声明：

- `quarkopen`：`libc, libcurl4, kmod-fuse`，`Architecture: <目标架构>`
- `luci-app-quarkopen`：`libc, quarkopen, luci-compat`，`Architecture: all`

## 致谢与引用说明

本项目是独立编写的实现，运行时**不依赖**任何第三方挂载框架或网盘程序，
但部分接口行为与缓存设计参考了优秀的开源项目，在此明确说明：

### 1. OpenList（quark_open 驱动）—— 夸克 API 行为参考

- 参考仓库：[OpenListTeam/OpenList](https://github.com/OpenListTeam/OpenList)，
  具体是 `drivers/quark_open` 驱动。
- **驱动配置页面**：[Quark / TV / Open - OpenList Docs](https://doc.oplist.org/guide/drivers/quark)
  —— 说明 AppID、SignKey、RefreshToken 等凭据的获取与填写方式。本项目所需的
  `app_id` / `sign_key` / `refresh_token` 三个配置项与之对应，可按该页指引获取。
- 参考内容：**夸克开放平台 API 的调用行为**，包括
  - 请求签名规则：`x-pan-token = SHA256(METHOD & PATH & tm & SignKey)`、`req_id=uuid4`
  - 上传 `proof` 校验算法（`generateProof`）
  - 分片上传流程与秒传判定
- 对应源码注释：`quarkopen/src/quark.c`、`quarkopen/src/quark.h` 中标注了「与 OpenList … 一致」。
- 说明：只参考了公开的 API 协议行为，代码为 C 语言独立实现，
  未使用 OpenList 的任何代码、二进制或运行时依赖。

### 2. rclone —— 缓存与预读设计借鉴

- 参考仓库：[rclone/rclone](https://github.com/rclone/rclone)。
- 借鉴内容：**设计思路**，不是代码：
  - 顺序预读：借鉴 VFS `--vfs-read-ahead` / downloader 的「顺序读后台预取、
    随机读跳过」策略（`quarkopen/src/fs.c` 的 `prefetch_*`、`README` 顺序预读章节）
  - LRU 淘汰：借鉴「按访问时间淘汰最久未访问项」的思路（`quarkopen/src/cache.c`）
  - 块加载锁：借鉴其对并发下载同一区间的串行化思路
- 说明：项目不链接、不调用、不打包 rclone；相关注释仅用于说明设计来源。

### 3. 中立技术规范的引用

- `quarkopen/src/fuse_kernel.h` 中的 FUSE 协议结构定义，依据 Linux 内核公开的 FUSE ABI
  （`linux/fuse.h`），自行摘取所需结构，避免依赖 linux-headers 开发包。
- `https://api.oplist.org/quarkyun/renewapi` 是社区公开的 token 中转服务，
  仅作为默认可选项；可关闭 `use_online_api` 自行维护 token。

如果需要完全去除上述外部引用（含注释与默认中转地址），可直接删除对应注释、
关闭在线换 token，并设置自己的 `online_api_url`。

## 许可

MIT。使用前请确认符合夸克网盘服务条款。
