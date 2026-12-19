# 交接说明（2026-12-19）

fork 的长期说明在 [FORK.md](FORK.md)。这里写交接时的状态、环境迁移、约定和没做完的事。

## 现状

- `main` 是唯一的工作分支；手机当前运行 **Run #123**（构建提交 `ad565f9`，工程 #2 纯内置 Rust Binder + Oplus Hans 桥接）。
  - Linux **6.18.68**，Full LTO（补齐 `load-pre`/`constraint-elimination`）+ B1 VP + CS-PGO + 2MB `TEXT_HOT` + `CONFIG_CFI=n` + `SHADOW_CALL_STACK=n`（释放 `x18`，硬件 PAC 在位）+ `HARDENED_USERCOPY=n` + `memcomp` 64B 展开 + `binder_debug` 宏短路 + 68s `fast_relink` + `HDR_SCHEME=3`。
  - **Tier 1（Run #119 起）**：`SLAB_FREELIST_HARDENED=n`、`SLAB_FREELIST_RANDOM=n`、`KASAN=n`、`KFENCE=n`、`SCHED_CLASS_EXT=y`。两个 6.18 永久黑名单：`INIT_STACK_ALL_ZERO=y` 不可关（`trace_android_vh_*` 传参未初始化会在极早期 `alloc_slab_page` 触发写只读内存 Oops，同 `5d2c372`）；`SCHEDSTATS=y` 不可关（`oplus_bsp_schedinfo`/`oplus_bsp_task_sched` 直接引用 `register_trace_sched_stat_{wait,sleep,blocked}`）。
  - **工程 #1 SLUB Sheaves Everywhere（Run #120 已闭环，`13a5a27`，`opt/patches/0022-mm-slub-sheaves-everywhere.patch`）**：dmesg `SLUB: sheaves everywhere: 33 kmalloc caches enabled (sheaf32=288B sheaf16=160B) + auto <=2048B`；`/sys/kernel/slab` 499 条目（204 个唯一缓存，295 别名），唯一缓存中 `sheaf_capacity>0` 172 个（123×32 + 49×16）= 33 kmalloc + 139 其他通用命名缓存；`kmalloc-cg-64 -> :A-0000064`、`kmalloc-rcl-128 -> :a-0000128`。`/proc/slabinfo`：`slab_sheaf_32` 5,820/7,532 active/total、slab 页 2,152 KiB；`slab_sheaf_16` 950/950、slab 页 152 KiB（首查合计约 2.25 MiB，PMU 后动态回落为 `32` 2,812/4,452、159 slabs → 合计约 1.39 MiB）。`/sys/kernel/sched_ext/state=disabled`。
  - **工程 #2 原生 Rust Binder + Oplus Hans 桥接（Run #123 已闭环，`ad565f9`，`opt/patches/0023-rust-binder-bridge-oplus-hans-vendor-hooks.patch`）**：纯内置 Rust Binder，`CONFIG_ANDROID_BINDER_IPC_RUST=y`、`# CONFIG_ANDROID_BINDER_IPC is not set`，且 `ANDROID_VENDOR_HOOKS/RUST/SCHED_CLASS_EXT/MEMCOMP/LTO_CLANG_FULL/FGETPRIORITY` 均为 `y`。`/proc/kallsyms` 有 `rust_binder_fops` 和 `rust_binder_vh_preset/trans/reply`，旧 `binder_ioctl` 不存在；dmesg 有 `rust_binder: Loaded Rust Binder.`；`hans_handler: --> PKG` 验收前/PMU 后 51/99 条、`--> FROZEN_TRANS` 9/10 条，全程无 Oops/空指针（`hans_check_frozen_transcation` 未再崩）；5 个 Oplus 模块 `oplus_binder_strategy`、`oplus_sys_hans`、`oplus_bsp_frame_boost`、`oplus_sys_stability_helper`、`oplus_bsp_schedinfo` 全部 Live；binderfs 挂载 `stats=global`，stats 前 25 行有 `BC_TRANSACTION: 332737`、`BR_TRANSACTION: 332517`、`BC_REPLY: 206214`、`BR_REPLY: 206210`。
  - **Run #123 镜像与验收**：`boot-full-flash-avb.img` SHA256 `22adc4d38aea6234b64eb43e1a74162ddc423500a48bed397a7fc50ae1778956`；冷备 `D:\k618_backup\out-runs\123-ad565f9\`，WSL2 存档 `/home/lily/k618/out-runs/123-ad565f9/`（4 个文件 SHA256 全一致：`boot-full-flash-avb.img`、`boot-full-flash-avb.img.sha256`、`gki.config`、`pins.lock`）。
  - **⚠ 持久化状态**：当前槽位 `boot_b` 实测 `5c150014c75100c19e4d8641aa10414c209c3115c72cc0a87e0f2653fdb1918b`（等于 Run #120 镜像），不等于 Run #123 `22adc4d38aea...8956`；运行内核 `uname -v` 的 build `Sat Dec 19 14:40:08 UTC 2026` 与 Run #123 镜像内 `Linux version ...` 字符串一致，故本次为 **`fastboot boot` 临时启动、尚未持久刷入**，下次重启前需 `fastboot flash boot_b boot-full-flash-avb.img`。
  - 真机验收：`device_check.sh` **fails: 0**（modules_loaded 619、kernel_warnings 0、module_load_errors 0、memcomp 3.37x、ping OK）；dmesg 规定异常计数全 0（测试前 20,490 行、PMU 后 22,726 行：Oops/BUG:/Unable to handle/Call trace/KASAN/BPF: Invalid/Initramfs unpacking failed/WARNING: CPU 均 0）；`SLUB: sheaves everywhere: 33 kmalloc caches enabled (sheaf32=288B sheaf16=160B) + auto <=2048B` 仍在位；`service list` 567 项，设置/微信/X `am start -W` 均 `Status: ok`（TotalTime 482/580/107 ms），`logcat -d -t 200` 无 DeadObjectException/TransactionTooLarge/ANR/Hans 错误。`rust_binder` dmesg 312 → 960 行：除正常事务失败/未投递日志外，886 行为 `scene-daemon` (pid 11475) 的 `Read failure Err(EAGAIN)` 重试日志（23.95–624.59 s 后不再出现），属用户态日志刷屏、无内核 Oops/WARNING。
  - 五代同口径 PMU（两轮均值）：#111 **0.6919** → #112 **0.6830** → #115 **0.6559** → #120 **0.6406** → **#123 0.7198**；#123 两轮 CPI `0.7075`/`0.7322`、L1-icache MPKI **1.5757**、iTLB MPKI **0.1266**、branch-miss MPKI **3.3733**（完整两轮原始值/均值见下表；本轮按流程在设置/微信/X 启动后测量，#111–#120 无此步骤，条件不完全对齐）。
  - 实测 `vmlinux` 的 `.text` 瘦身 **1.23 MiB**；**B1 profile 有效保留率 >99%**，暂无需重采 PGO。
  - `mm_osvelte` 修复已验收根治，不再需要临时写 `wm_low 0` 止血。
  - `opt/io_prefetch` 已在 `1f2d9e4` 修复 3 个 Bug 并热部署至手机：CE 解锁保护（防重启误删 profile）、`REC_SLOTS=8` + `watch_tgid` HASH 32、完整 cmdline 与 15B 后缀兜底；微信/抖音/X 均已实测命中 `<io_uring> replay`。
  - **`io_prefetch` trim_profiles v2 修复（手机端）**：旧 `trim_profiles.sh` 按 v1 三列剥离，把 v2 四列 `<off> <len> <hits> <path>` 的 `<hits>` 拼进 path，导致 `stat` 失败并误判 missing（Run #116 重启误删 2251 个 v2 profile）。手机端已改为 v1/v2 双格式解析并保留 `# iopref_v2 runs=... updated=...` 头（备份 `trim_profiles.sh.bak-v2fmt`，CE 护栏不变）。实测微信/抖音/X 冷启动重建 v2 `.prof`（62/300/635 行），手动 trim 后 `dropped=0 (missing=0 oob=0 cap=0) empty_rm=0`，3 个 v2 与原有 22 个 v1 SHA256 全不变，再冷启动微信命中 `io_uring replay ... failed_sqe=0`。
  - **`io_prefetch` v2 真实重启保档首验（Run #120）**：daemon pid 20331，`io_prefetch confirm` 返回 `confirm mode=io_uring ring_entries=128 sqe_rc=0 failed=0 ... ebpf=ok ... psi=ok`（rc=0）；本次开机日志 `[2026-12-19 20:37:21] service: user 0 CE ready after 0 polls; running profile trim` 与 `[2026-12-19 20:37:28] trim profiles: dropped=1 (missing=1 oob=0 cap=0) bytes=4096 empty_rm=0`；`com.tencent.mm.prof`（62 行）、`com.ss.android.ugc.aweme.prof`（298 行）、`com.twitter.android.prof`（13 行）全部存活且文件头为 `# iopref_v2 runs=... updated=...`，总计 `.prof` 51 个。
  - `opt/pins.py` 已在 `48337c1` 修复（Gerrit JSON 回退 + 本地 HEAD 防降级兜底）；WSL runner `.env` 已配 FlClash `127.0.0.1:7890`。
  - **fgetpriority（Run #116 已上机验证）**：`00b6103` 合入（`aerath-stuff/fgetpriority` GPL-2.0，master 审计值 `a02e9b38495a9e6fddc6452e6ea7fc273e871c67`），全部走 `opt/` 构建期注入（`src/fgetpriority`、`drivers/fgetpriority`、`CONFIG_FGETPRIORITY=y`；`opt/pins.conf` 跟 master；`gki_only` 首次自动浅克隆；ABI 护栏白名单 `FGETPRIORITY`）。Run #116 Full LTO 下 raw branch redirect 阶段报 `callsite instruction not found!`，实际走 `find_user+0x0` kprobe 回退（`kprobes/list` 可见，enabled=1）；普通 App UID（Seccomp=2）跨 UID 调用 `getpriority(PRIO_USER)` / `ioprio_get(IOPRIO_WHO_USER)` 均被拦截返回 **-1 / ESRCH**，root 与查自身不受影响。
  - 本地仍有未提交的 `opt/scx_oryon/` 4 个修改与 `.workbuddy-ai/`，见下。
- **4 分区 OOM 教训**：`CONFIG_DEBUG_INFO_DWARF5=y` 下 `SplitModule(4)` 会为每个分区深拷贝 DWARF5 元数据；32 GB WSL2 宿主实测 `total-vm` 43.6 GB、被 OOM Killer 杀掉。`opt/thinlto.py` 的 Full LTO `--lto-partitions` 默认已回退为 **1**；仅在更大内存宿主用 `OP13_LTO_PARTITIONS` 手动调大。

### 五代同口径 PMU（Run #123 实测）

每代两轮，固定命令（root，18s，全核 :k 事件）：

```sh
simpleperf stat -a --duration 18 -e cpu-cycles:k,instructions:k,raw-l1i-cache-refill:k,raw-l1i-tlb-refill:k,branch-misses:k
```

并行 20 秒轻量活动 loop：dumpsys meminfo --local、ps -A、dumpsys activity activities、cmd activity get-current-user、每轮 20 个小文件写入+读取。#111/#112 的旧脚本无 loop_iterations 埋点（记 n/a）；#115/#120/#123 为实测值。Run #123 两轮：R1 23:06:59–23:07:20（Total test time 18.018284 s，loop_iterations=7，stat_rc=0），R2 23:07:20–23:07:41（18.015028 s，loop_iterations=7，stat_rc=0）；原始计数：R1 cycles 33,952,351,604 / instructions 47,992,180,477 / L1i 63,928,493 / iTLB 4,624,388 / branch 153,390,695，R2 cycles 38,925,090,287 / instructions 53,163,337,297 / L1i 96,717,303 / iTLB 8,337,297 / branch 188,758,322。

| 代际 | 轮次 | loop_iterations | Kernel CPI | L1-icache MPKI | iTLB MPKI | branch-miss MPKI |
|---|---:|---:|---:|---:|---:|---:|
| Run #111 | R1 | n/a | 0.6941 | 0.6860 | 0.0574 | 2.8085 |
| Run #111 | R2 | n/a | 0.6897 | 0.7448 | 0.0586 | 2.8836 |
| **Run #111** | **均值** | n/a | **0.6919** | **0.7154** | **0.0580** | **2.8461** |
| Run #112 | R1 | n/a | 0.6875 | 0.8507 | 0.0464 | 2.9417 |
| Run #112 | R2 | n/a | 0.6786 | 0.6506 | 0.0343 | 2.7708 |
| **Run #112** | **均值** | n/a | **0.6830** | **0.7506** | **0.0404** | **2.8563** |
| Run #115 | R1 | 7 | 0.6565 | 0.7461 | 0.0604 | 2.7922 |
| Run #115 | R2 | 7 | 0.6554 | 0.7143 | 0.0573 | 2.7899 |
| **Run #115** | **均值** | 7 | **0.6559** | **0.7302** | **0.0588** | **2.7911** |
| Run #120 | R1 | 8 | 0.6385 | 0.6214 | 0.0448 | 2.7184 |
| Run #120 | R2 | 8 | 0.6426 | 0.6379 | 0.0460 | 2.7312 |
| **Run #120** | **均值** | 8 | **0.6406** | **0.6296** | **0.0454** | **2.7248** |
| Run #123 | R1 | 7 | 0.7075 | 1.3321 | 0.0964 | 3.1962 |
| Run #123 | R2 | 7 | 0.7322 | 1.8192 | 0.1568 | 3.5505 |
| **Run #123** | **均值** | 7 | **0.7198** | **1.5757** | **0.1266** | **3.3733** |

**口径说明**：PMU 命令与 loop 操作集与历史一致；但本轮按任务顺序在 II 启动设置/微信/X 后立即测量，#111–#120 验收流程没有这一步，设备前置负载状态不同。因此 #123 数值偏高不能单独作为 Rust Binder 性能回归结论，需在同负载条件下复测确认；#111/#112 的 loop_iterations 旧脚本未记录。

### CS-PGO 资产与口径

- `/home/dev/k618/pgo/vmlinux.profdata`（与 `vmlinux-61868-b1-cs.profdata` 同内容）：**B1 + CS 合并版**，25,689,704 B，SHA256 `7b9c970d8f342bb28578cb10ac16cc7e068f8a1a79d66b00faeeb9cd0f26d078`；`--showcs` 69,681 个 CS 函数、Total count 52,189,109,548、non-zero 8,783。
- `/home/dev/k618/pgo/vmlinux-61868-b1-only.profdata`：纯 B1 备份，13,709,840 B，SHA256 `1a22ae7efb7c85db6b4b93b80536eea457d69435618b069de4cac5736859b384`。
- `/home/dev/k618/pgo/vmlinux-61868-cs.profraw`：CS 原始采样，11,625,392 B，SHA256 `a484ee1dc6c51302dbdd5eedfa54e3c3fced8a9616b44eaf436897db0e7632c2`。
- `/home/lily/k618/pgo/boot-csgen-7d9ee27.img`：`csgen` 备份镜像，105,537,536 B（约 100.65 MiB，超过 96 MiB boot 分区）；只能 `fastboot boot` 启动采样，不能刷入 boot 分区。
- `pgo=use` 已自动接通 CS-PGO：`opt/pgo.py` 用 `llvm-profdata show --showcs <PROFILE>` 解析 `Total functions`，>0 且经 `lld_lto_flag_ok` 探测通过时，把 `--lto-cs-profile-file=<PROFILE>`、`--no-lto-pgo-warn-mismatch` 写到 `scripts/Makefile.vmlinux_o` 的 `vmlinux-o-ld-args-y`（仅 `LD vmlinux.o`，不进全局 `KBUILD_LDFLAGS`）；纯 B1 不写 CS 参数。
- **PMU 固定基准命令**（root，跑两轮取均值，配合轻量 `dumpsys`/`ps`/`cmd activity`/VFS 小文件 loop 避免全 idle）：

```sh
simpleperf stat -a --duration 18 -e cpu-cycles:k,instructions:k,raw-l1i-cache-refill:k,raw-l1i-tlb-refill:k,branch-misses:k
```

## 2026-12-18 实验结论（已证伪 / 暂不推）

- **全局 `64kB=always` mTHP**：约 68% fallback，未推。
- **F2FS `IS_VERITY` Large Folios**：`/data/app/` 覆盖率 0%，未推。
- **`MADV_COLLAPSE` 折叠 F2FS 只读 `.so`**：微信 `libopencv_world.so` 的 2 MiB 对齐区间 `process_madvise` 返回 `rc=-1 errno=12 (ENOMEM)`；`FilePmdMapped` 前后均为 0、`thp_collapse_alloc_failed` 0→2，当时 `/proc/buddyinfo` order-9=0。对齐/资格检查已通过，失败是同步 order-9 分配，不是 `READ_ONLY_THP_FOR_FS` 拒绝；待有连续大页时再复验。
- **`memcomp` 0016–0018 唤醒**：60s 仅省 64 KiB，不推。
- **`oplus_locking_strategy` 位掩码裁剪**：15s `simpleperf stat` + 5s `record` 单轮结果——A `32879` / B `32815` / C `15` 的 cycles 124.35B / 133.49B / 126.44B，CPI 1.477 / 1.425 / 1.506，`oplus_locking_strategy.ko` 占比 1.14% / 1.19% / 1.35%；无净收益，保持默认 `32879`，不关 bit6 或 bit5/6/15。
- **HMBird II**：不接入。

## 约定

- 直接提交、推送到 fork 的 `main`，不开分支，不开 PR。
- 不改上游的 `scripts/`、`tools/`。fork 的改动放在 `opt/`，构建时由 `opt/apply.sh` / `opt/apply_inject.py` 注入。
- 不往上游（`palazik/op13_kernel_6.18`）的 main 或 dev 推送。要给上游提修复，就在 fork 里开一个分支，生成 compare 链接，由仓库主人自己提交。
- 提交身份用 `whats_up <123578293+walunt236@users.noreply.github.com>`，作者和提交者都是它。每次提交时用 `--author` 和 `GIT_COMMITTER_NAME`/`GIT_COMMITTER_EMAIL` 指定，不改 `git config`。
- 对现有功能有影响的改动先不动。没被证伪的新技术可以试，但默认关闭，用 workflow 输入打开。

## 构建与验证

1. 构建：Actions 里运行 "OnePlus 13 6.18 本地编译"（`build-local.yml`）。当前主力组合为 `mode=full`（只改 GKI 且已有本机 `out/` 时用 `gki_only`）、`daily_mode=true`、`memcomp=true`、`pgo=use`、`lto=full`、`pins=follow`、`jobs=16`。
   - `lto` 开关已支持 `thin` / `full` / `none`（`31ea442`）；Full LTO 默认 `--lto-partitions=1`（`2e68634`）。
   - Run #115 起用 68s `fast_relink` 跳过第二遍 Full LTO，`HDR_SCHEME=3`；`.text` 实测瘦身 1.23 MiB。
   - `pgo` 开关支持 `off` / `gen` / `use`；`use` 使用上面已合并的 B1+CS `vmlinux.profdata`，会自动判断是否带 CS 数据并注入 `--lto-cs-profile-file`。
2. 取镜像：直接从 Windows 访问 `\\wsl.localhost\Ubuntu-k618\home\lily\k618\out-runs\<run>-<提交>\`（或用 `wsl.exe -d Ubuntu-k618` 查看 `/home/dev/k618/out-runs/`）。
3. 刷机后以 root 跑 `opt/device_check.sh`，并验证 `io_prefetch` 守护进程在线、`dmesg` 无异常警告；当前运行 Run #123 已通过真机验收（注意 `boot_b` 仍为 Run #120，需先将 Run #123 刷入 `boot_b` 才算持久化），`mm_osvelte` 的 `lowmem_dbg/dump` 可安全执行（返回 0，不再 Panic）。
4. memcomp 回归测试在 `opt/memcomp/test/`（`mc64k` 全过；`uffd64k` 仅"相邻且不对齐"布局 12 次 EEXIST 属预期）。
5. 2026-12-17 只读剖析确认的 CS-PGO 热点（历史；其中 `memcomp` 64B 展开与 `binder_debug` 宏短路已在 Run #115 落地）：`memcomp_store_after_unmap` 的最高 38.6 亿是内联 `page_same_filled` 的整页 64-bit 同值扫描块（后续块计数 24.98 亿→7.90 亿→7.13 亿→5.09 亿递减），不是函数调用次数也不是 LZ4；`memchr_inv` 的 2.31 亿调用点包括 `anon_store.h:17` 的 `mc16_folio_zero_hint`（另有 z_erofs 调用），arm64 未覆盖它、`lib/string.c` 是标量 u64 循环；`LZ4_compress_default` 在 `mm/memcomp.c:2289`，内核 `lib/lz4/lz4_compress.c` 已有 `LZ4_compress_fast`（Default 即 acceleration=1 包装）。`binder_debug` 是 out-of-line varargs 函数，入口块 140,133,089 次、打印分支仅 302/131；手机实际 `binder/debug_mask=7`、`binder_alloc/debug_mask=1`。10s `simpleperf record -a -g ... instructions:k` 中 `format_decode/string/number` 的大头来自 `ipc_log_string` 的 WiFi/PCIe/display 日志、`dynamic_dname`/dma-buf mmap、以及 simpleperf 自身读 `/proc/*/maps`；`tcp_diag_dump` 由 Binder:netd 66% 的 OplusNetdCmd `handleGetTcpStatsCmd` 和 OwmBaseUtils 34% 的 OWM TCP socket tracker 驱动。

## 已知问题（都已查明，不需要修）

- **KernelSU 跟随 main**：上游提高内核和 ksud 之间的 uapi 版本后，第一次开机模块不会加载，`su` 也不能用。打开管理器更新 ksud，再重启即可。
- **6.6 记录的 64K mTHP"最后一块 UFFDIO_MOVE EAGAIN→EEXIST"** & **userfaultfd 区间按 4K 读回** & **shmem 不开 64K 大页**：均为设计/测试预期行为。
- **开机时 3 个 init 服务 SIGABRT**（`init.qti.ufs.debug.sh`、`oplus_kmsg_wb_helper`、`qti-testscripts`）：ROM SELinux 策略缺少对应域，与内核无关。
- **memcomp 压缩池在 `dumpsys meminfo` 中记为 "Lost RAM"**，不出现在 `/proc/meminfo`。
- **`dmesg` 偶发 `qdss already unprepared` / `clk_core_disable` WARN**：休眠 `s2idle` 时 `coresight_funnel` 运行时电源管理非致命警告，不会导致重启。
- **`oplus_btuart_ux.ko` 硬编码偏移 kprobe**：与 PGO/LTO 函数布局不兼容，已通过 `opt/pgo/mods-drop.txt` 剔除（`71de462`），不影响蓝牙核心。

## 未完成 / 后续方向

**后续大工程路线**：#1 SLUB Sheaves Everywhere 已闭环（Run #120）→ #2 原生 Rust Binder + Oplus Hans 桥接已闭环（Run #123）→ 下一项 #3 opt/scx_oryon 真机实测打磨 → #4 6.19 SCHED_MM_CID + VMA 无锁扩展。

1. **CS-PGO 剩余热点**：2026-12-17 的只读剖析还留下 `page_same_filled` 整页同值扫描、`mc16_folio_zero_hint`、`LZ4_compress_fast` acceleration、`ipc_log_string` / `tcp_diag_dump` 轮询等线索；`memcomp` 64B 展开与 `binder_debug` 宏短路已在 Run #115 落地，其余待评估。
2. **`opt/scx_oryon/` 自有 `sched_ext` 调度器（下一项 #3；本地有未提交改动）**：
   - 本地修改文件：`opt/scx_oryon/{build.sh,scx_oryon.h,scx_oryon.bpf.c,scx_oryon.c}`（尚未提交）。
   - 已修复两个前期根因：① 移除非法的 `scx_bpf_dsq_move_to_local(SCX_DSQ_GLOBAL)`，改用用户自定义 `DSQ_FALLBACK = 4` + `kick_idle_range` + `.timeout_ms = 5000U`，已在 **8 核 QEMU 压测 + CPU 热插拔中 0 报错通过**；② 定位到前期真机卡死重启是因为 OPPO `oplus_bsp_sched_assist.ko` 会把 `sched_ext` 任务塞进 CPU-A 的 `orq->ux_list` 红黑树、跨核迁移后在 CPU-B 无锁 `rb_erase` 破坏树结构，已在 `scx_oryon.c` 挂载前关闭 `sched_assist_enabled=0`、`lb_enable=0`、`sched_ddl_enabled=0`、`panic_on_walt_bug=0` 并等待 80 ms 排空。
   - 下一步（#3）：编译 arm64 二进制并上真机实测验证，稳定后再提交推送。
3. **可选项**：
   - 将 `mm_osvelte` 的 `lowmem-dbg.c` / `proc-memstat.c` 修复整理成上游 PR（开分支生成 compare 链接，交由仓库主人决定是否提给 `palazik/op13_kernel_6.18`）。
   - 清理过时远程分支（`origin/dev`、`fix/cnss2-kcfi-update-status`）及是否创建 GitHub Release 草稿。
   - Windows 管理员深度清理脚本已备好在 `D:\k618_backup\win_deep_clean_admin.ps1`（WinSxS `/ResetBase`、CBS/WPR 日志、Windows Update 缓存），需要时右键以管理员运行。
   - 本地未跟踪临时目录 `.workbuddy-ai/`、`_forensics/` 不要误提交。

## 环境（已迁至原生 WSL2）

- **编译宿主**：已彻底废弃并删除旧 Hyper-V VM（`g615lm.local`、`Z:` 映射与 `.vhdx`），迁移至原生 **WSL `3.0.5.0` + `Ubuntu-k618`（Ubuntu 26.04.1 LTS）**，磁盘镜像位于独立 238.5 GB NVMe **`G:\WSL\Ubuntu`**。
  - 启动命令：`C:\Program Files\WSL\wsl.exe -d Ubuntu-k618`
  - 默认用户 **`lily`**（`/home/lily`，已建兼容软链 **`/home/dev -> /home/lily`**，免密 sudo `/etc/sudoers.d/lily-nopasswd`，`systemd=true`，NJU apt 源）。
  - `C:\Users\Administrator\.wslconfig`：`memory=34359738368`（32 GB）、`processors=16`、`swap=8GB`、`networkingMode=mirrored`、`nestedVirtualization=false`、`autoMemoryReclaim=gradual`、`sparseVhd=true`。
- **GitHub Self-Hosted Runner**：`kbuild-618`（`id=22`，标签 `self-hosted, Linux, X64, k618`，systemd 服务常驻在线），工作目录 `/home/dev/k618/actions-runner-618/_work/op13_kernel_6.18/op13_kernel_6.18`。
- **工具链**：`clang-22` / `lld-22` `22.1.2`（`/usr/lib/llvm-22/bin`）、`pahole v1.31`、`rustc 1.100.1` + `rust-src`（`/home/lily/.cargo/bin`，runner `.path` 已将其排在系统 `/usr/bin/rustc` 之前）、`bindgen 0.72.1`、`qemu-system-arm 10.2.1`、`ccache 4.12.3`。
- **关键数据目录**：`/home/dev/k618/`（Windows 冷备份与校验清单位于 `D:\k618_backup\`，含 `SHA256SUMS.txt`），包含 `pgo/`、`avb_pack/`、`arm64-sysroot/`、`out-runs/`、`scx_oryon_build/`、`.ccache/`。
