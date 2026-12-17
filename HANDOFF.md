# 交接说明（2026-12-17）

fork 的长期说明在 [FORK.md](FORK.md)。这里写交接时的状态、环境迁移、约定和没做完的事。

## 现状

- `main` 是唯一的工作分支；手机当前为 **Run #111**，源码 `2e68634`（本文件随后只有文档提交），Linux **6.18.68**，Full LTO + B1 Value Profiling + CS-PGO + 2MB `TEXT_HOT` + `CONFIG_CFI=n` + `memcomp=true`。`CONFIG_DEBUG_INFO_DWARF5=y`；`mm_osvelte` 修复已验收根治，不再需要临时写 `wm_low 0` 止血。
  - 当前刷入的 `boot-full-flash-avb.img` SHA256：`21e9e2d18a8e7de714ddc2ab8494dac60ce6b3d1de52a7f8b30d3be1d99c71bc`。
  - 存档：WSL2 `/home/lily/k618/out-runs/111-2e68634/`；冷备 `D:\k618_backup\out-runs\111-2e68634\`（SHA256 一致）。
  - `vmlinux` 的 `__hot_text`：`0xffffffc081600000`–`0xffffffc08195c840`，**3.36 MiB**，精准覆盖 2 个连续 2MB PMD 块。
  - 真机验收：`device_check.sh` **fails 0**、`kernel_warnings 0`；`dmesg` 的 Oops/BUG/KASAN/Call trace 等全部 0。手机加载的 `oplus_bsp_mm_osvelte` Build ID `9586367f8c605e1a5af4f2617009e2df634a56e2` 与含 `209073e` 修复的 Run #105 `out/vendormods/oplus_bsp_mm_osvelte.ko` 一致；`lowmem_dbg/dump` 返回 0，未重启、无新增 Oops/BUG/WARN。
  - `opt/io_prefetch` 已升级为 **v2 纯 eBPF 自学习引擎**（`c9a2290`，PSI + LRU）；手机端 `/data/adb/modules/io_prefetch/bin/io_prefetch` SHA256 `2bc9d7b70d61f4261a0ab24fd45f21ebe24b49b801296c32374e2f224c6a8665`，daemon 在线，`confirm mode=io_uring ring_entries=128 sqe_rc=0 failed=0 ... ebpf=ok tp_id=67 ... psi=ok`（rc=0）验收通过。
  - 2026-12-17 的 Run #111 PMU 两轮均值：Kernel CPI **0.6919**、L1-icache MPKI **0.7154**、iTLB MPKI **0.0580**、branch-miss MPKI **2.8461**（Run #97 历史值为 1.0916 / 3.65 / 0.39 / 5.11；Run #97 的 exact 命令未存档，这里是现行固定命令下的对照）。
  - 本地仍有未提交的 `opt/scx_oryon/` 4 个修改与 `.workbuddy-ai/`，见下。
- **4 分区 OOM 教训**：`CONFIG_DEBUG_INFO_DWARF5=y` 下 `SplitModule(4)` 会为每个分区深拷贝 DWARF5 元数据；32 GB WSL2 宿主实测 `total-vm` 43.6 GB、被 OOM Killer 杀掉。`opt/thinlto.py` 的 Full LTO `--lto-partitions` 默认已回退为 **1**；仅在更大内存宿主用 `OP13_LTO_PARTITIONS` 手动调大。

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

## 约定

- 直接提交、推送到 fork 的 `main`，不开分支，不开 PR。
- 不改上游的 `scripts/`、`tools/`。fork 的改动放在 `opt/`，构建时由 `opt/apply.sh` / `opt/apply_inject.py` 注入。
- 不往上游（`palazik/op13_kernel_6.18`）的 main 或 dev 推送。要给上游提修复，就在 fork 里开一个分支，生成 compare 链接，由仓库主人自己提交。
- 提交身份用 `whats_up <123578293+walunt236@users.noreply.github.com>`，作者和提交者都是它。每次提交时用 `--author` 和 `GIT_COMMITTER_NAME`/`GIT_COMMITTER_EMAIL` 指定，不改 `git config`。
- 对现有功能有影响的改动先不动。没被证伪的新技术可以试，但默认关闭，用 workflow 输入打开。

## 构建与验证

1. 构建：Actions 里运行 "OnePlus 13 6.18 本地编译"（`build-local.yml`）。当前主力组合为 `mode=full`（只改 GKI 且已有本机 `out/` 时用 `gki_only`）、`daily_mode=true`、`memcomp=true`、`pgo=use`、`lto=full`、`pins=follow`、`jobs=16`。
   - `lto` 开关已支持 `thin` / `full` / `none`（`31ea442`）；Full LTO 默认 `--lto-partitions=1`（`2e68634`）。
   - `pgo` 开关支持 `off` / `gen` / `use`；`use` 使用上面已合并的 B1+CS `vmlinux.profdata`，会自动判断是否带 CS 数据并注入 `--lto-cs-profile-file`。
2. 取镜像：直接从 Windows 访问 `\\wsl.localhost\Ubuntu-k618\home\lily\k618\out-runs\<run>-<提交>\`（或用 `wsl.exe -d Ubuntu-k618` 查看 `/home/dev/k618/out-runs/`）。
3. 刷机后以 root 跑 `opt/device_check.sh`，并验证 `io_prefetch` 守护进程在线、`dmesg` 无异常警告；当前 Run #111 已通过真机全量验收，`mm_osvelte` 的 `lowmem_dbg/dump` 可安全执行（返回 0，不再 Panic）。
4. memcomp 回归测试在 `opt/memcomp/test/`（`mc64k` 全过；`uffd64k` 仅"相邻且不对齐"布局 12 次 EEXIST 属预期）。
5. 本次只读剖析确认的 CS-PGO 热点（2026-12-17，未改代码）：`memcomp_store_after_unmap` 的最高 38.6 亿是内联 `page_same_filled` 的整页 64-bit 同值扫描块（后续块计数 24.98 亿→7.90 亿→7.13 亿→5.09 亿递减），不是函数调用次数也不是 LZ4；`memchr_inv` 的 2.31 亿调用点包括 `anon_store.h:17` 的 `mc16_folio_zero_hint`（另有 z_erofs 调用），arm64 未覆盖它、`lib/string.c` 是标量 u64 循环；`LZ4_compress_default` 在 `mm/memcomp.c:2289`，内核 `lib/lz4/lz4_compress.c` 已有 `LZ4_compress_fast`（Default 即 acceleration=1 包装）。`binder_debug` 是 out-of-line varargs 函数，入口块 140,133,089 次、打印分支仅 302/131；手机实际 `binder/debug_mask=7`、`binder_alloc/debug_mask=1`。10s `simpleperf record -a -g ... instructions:k` 中 `format_decode/string/number` 的大头来自 `ipc_log_string` 的 WiFi/PCIe/display 日志、`dynamic_dname`/dma-buf mmap、以及 simpleperf 自身读 `/proc/*/maps`；`tcp_diag_dump` 由 Binder:netd 66% 的 OplusNetdCmd `handleGetTcpStatsCmd` 和 OwmBaseUtils 34% 的 OWM TCP socket tracker 驱动。

## 已知问题（都已查明，不需要修）

- **KernelSU 跟随 main**：上游提高内核和 ksud 之间的 uapi 版本后，第一次开机模块不会加载，`su` 也不能用。打开管理器更新 ksud，再重启即可。
- **6.6 记录的 64K mTHP"最后一块 UFFDIO_MOVE EAGAIN→EEXIST"** & **userfaultfd 区间按 4K 读回** & **shmem 不开 64K 大页**：均为设计/测试预期行为。
- **开机时 3 个 init 服务 SIGABRT**（`init.qti.ufs.debug.sh`、`oplus_kmsg_wb_helper`、`qti-testscripts`）：ROM SELinux 策略缺少对应域，与内核无关。
- **memcomp 压缩池在 `dumpsys meminfo` 中记为 "Lost RAM"**，不出现在 `/proc/meminfo`。
- **`dmesg` 偶发 `qdss already unprepared` / `clk_core_disable` WARN**：休眠 `s2idle` 时 `coresight_funnel` 运行时电源管理非致命警告，不会导致重启。
- **`oplus_btuart_ux.ko` 硬编码偏移 kprobe**：与 PGO/LTO 函数布局不兼容，已通过 `opt/pgo/mods-drop.txt` 剔除（`71de462`），不影响蓝牙核心。

## 未完成 / 后续方向

1. **CS-PGO 热点优化（只读剖析已完成，未改代码）**：优先看 `page_same_filled` 与 `mc16_folio_zero_hint` 的重复整页扫描/向量化、`LZ4_compress_fast` 的 acceleration 调参、`binder_debug` 的静态门控；另降低 OplusNetdCmd / OWM 对 `sock_diag` 的 TCP 统计轮询，确认 `ipc_log_string` 的高频调用点。
2. **消除 `build_bootimg.sh` 第二遍 Full LTO（只读评估，未实施）**：`relink()` 改 `CONFIG_CMDLINE` + `INITRAMFS_SOURCE`（及 ZSTD 选项）导致 25 个源 `.o` 重编并使 `vmlinux.a` 变化，随后 `LD vmlinux.o` 再次全量 Full LTO；其中 17 个 `.o` 的 `.cmd` 依赖 `CONFIG_CMDLINE`。只固化 CMDLINE 或只把 `usr/initramfs_data.o` 挪出 `vmlinux.a` 都不够：还可能由 `INITRAMFS_SOURCE` 的 Rust/kernel config 依赖和 `KBUILD_BUILD_TIMESTAMP`（`build_bootimg.sh` 再次 source `env.sh`）触发 `init/version.o` 重编。若做，需把 CMDLINE 提前固化、initramfs 外部对象留到最终 `vmlinux` link，并冻结时间戳，且验证 `.tmp_initcalls.lds`、`vmlinux.symvers`、BTF、kallsyms 和 `diag-nolayer.img` 兼容；只能走 `opt/` 注入。
3. **`opt/scx_oryon/` 自有 `sched_ext` 调度器（本地有未提交改动，暂挂）**：
   - 本地修改文件：`opt/scx_oryon/{build.sh,scx_oryon.h,scx_oryon.bpf.c,scx_oryon.c}`（尚未提交）。
   - 已修复两个前期根因：① 移除非法的 `scx_bpf_dsq_move_to_local(SCX_DSQ_GLOBAL)`，改用用户自定义 `DSQ_FALLBACK = 4` + `kick_idle_range` + `.timeout_ms = 5000U`，已在 **8 核 QEMU 压测 + CPU 热插拔中 0 报错通过**；② 定位到前期真机卡死重启是因为 OPPO `oplus_bsp_sched_assist.ko` 会把 `sched_ext` 任务塞进 CPU-A 的 `orq->ux_list` 红黑树、跨核迁移后在 CPU-B 无锁 `rb_erase` 破坏树结构，已在 `scx_oryon.c` 挂载前关闭 `sched_assist_enabled=0`、`lb_enable=0`、`sched_ddl_enabled=0`、`panic_on_walt_bug=0` 并等待 80 ms 排空。
   - 下一步：主人决定继续时，编译 arm64 二进制并上真机实测验证，稳定后再提交推送。
4. **可选项**：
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
