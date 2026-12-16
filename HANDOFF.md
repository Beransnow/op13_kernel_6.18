# 交接说明（2026-12-16）

fork 的长期说明在 [FORK.md](FORK.md)。这里写交接时的状态、环境迁移、约定和没做完的事。

## 现状

- `main` 是唯一的工作分支，已同步至 `209073e`（除本地暂未提交的 `opt/scx_oryon/` 调试改动外，见下方"未完成 / 待推进"）。
- 手机（CPH2653，序列号 `ba46281e`，ColorOS 17，内置 KernelSU）当前刷的是 **run #97**（`f0c4fa7`，Linux **6.18.68**，Full LTO + B1 Value Profiling PGO + `CONFIG_CFI=n` + `memcomp=true` + `CONFIG_FRAME_WARN=3072`）。
  - 内核 `Image` SHA256：`d1ac47c90ec4bf76a0ba1f07002fd01889829b3d38532270e7a2ac2bd7be7bd2`
  - 实测内核 CPI 降至 **1.0916**（对比 ThinLTO+B1 PGO `1.196`、基线 `1.354`；L1-icache MPKI `3.65`，iTLB MPKI `0.39`，branch-miss MPKI `5.11`），开机 0 警告。
  - 存档：WSL2 `/home/lily/k618/out-runs/97-f0c4fa7/`，冷备 `D:\k618_backup\out-runs\97-f0c4fa7\`。
  - `opt/io_prefetch` 已升级为 eBPF `task_rename` ringbuf 毫秒级触发版（`dcb310f`），并热更新到手机 `/data/adb/modules/io_prefetch/bin/io_prefetch`（常驻约 644 KB RSS，与 `honk` eBPF 共存无冲突）。
- **刚修复的必崩 Bug（`209073e`）与正在运行的构建**：
  - 2026-12-16 手机两次意外重启的根因已 100% 锁定：`oplus_bsp_mm_osvelte.ko` 在 Linux 6.18 的 Rust `ashmem_rust` 下仍把 `file->private_data` 强转为老 C `struct ashmem_area` 解引用，在 `lowmem-dbg.c:iter_ashmem()`（低内存 `direct_reclaim` 或 `lmkd` 杀 `oom_score_adj <= 200` 进程触发 `lowmem_dbg_dump` 时）必发内核缺页 Panic（同源炸弹还存在于 `proc-memstat.c:match_file()`）。Full LTO / PGO / `CONFIG_CFI=n` 均无问题。
  - 已在 `opt/vendor_fix.py` 短路上述两处并在 `opt/apply_inject.py` 的 `OP13FIX` 加上落地断言（提交 `209073e`）；同时在当前运行中的 run #97 上临时写入 `wm_low 0` 到 `/sys/kernel/oplus_mm/osvelte/lowmem_dbg/config` 止血（**注意：刷入新包前切勿 `cat /sys/kernel/oplus_mm/osvelte/lowmem_dbg/dump`，读该节点会直接触发 `iter_ashmem()` Panic**）。
  - 正在新 WSL2 runner 上跑含该修复的首次 `mode=full` 构建：**Run `49832884291`**（`mode=full`、`daily_mode=true`、`memcomp=true`、`pgo=use`、`lto=full`、`pins=follow`、`jobs=16`）。编完刷机后再验一次 `cat /sys/kernel/oplus_mm/osvelte/lowmem_dbg/dump` 即可确认根治。

## 约定

- 直接提交、推送到 fork 的 `main`，不开分支，不开 PR。
- 不改上游的 `scripts/`、`tools/`。fork 的改动放在 `opt/`，构建时由 `opt/apply.sh` / `opt/apply_inject.py` 注入。
- 不往上游（`palazik/op13_kernel_6.18`）的 main 或 dev 推送。要给上游提修复，就在 fork 里开一个分支，生成 compare 链接，由仓库主人自己提交。
- 提交身份用 `whats_up <123578293+walunt236@users.noreply.github.com>`，作者和提交者都是它。每次提交时用 `--author` 和 `GIT_COMMITTER_NAME`/`GIT_COMMITTER_EMAIL` 指定，不改 `git config`。
- 对现有功能有影响的改动先不动。没被证伪的新技术可以试，但默认关闭，用 workflow 输入打开。

## 构建与验证

1. 构建：Actions 里运行 "OnePlus 13 6.18 本地编译"（`build-local.yml`）。当前主力组合为 `mode=full`（只改 GKI 且已有本机 `out/` 时用 `gki_only`）、`daily_mode=true`、`memcomp=true`、`pgo=use`、`lto=full`、`pins=follow`、`jobs=16`。
   - `lto` 开关已支持 `thin` / `full` / `none`（`31ea442`）。
   - `pgo` 开关支持 `off` / `gen` / `use`，合并好的 6.18.68 B1 Value Profiling profile 在 `/home/dev/k618/pgo/vmlinux.profdata`。
2. 取镜像：直接从 Windows 访问 `\\wsl.localhost\Ubuntu-k618\home\lily\k618\out-runs\<run>-<提交>\`（或用 `wsl.exe -d Ubuntu-k618` 查看 `/home/dev/k618/out-runs/`）。
3. 刷机后以 root 跑 `opt/device_check.sh`，并验证 `io_prefetch` 守护进程在线、`dmesg` 无异常警告；本次 `209073e` 刷机后可安全执行 `cat /sys/kernel/oplus_mm/osvelte/lowmem_dbg/dump` 验证 `mm_osvelte` 修复。
4. memcomp 回归测试在 `opt/memcomp/test/`（`mc64k` 全过；`uffd64k` 仅"相邻且不对齐"布局 12 次 EEXIST 属预期）。

## 已知问题（都已查明，不需要修）

- **KernelSU 跟随 main**：上游提高内核和 ksud 之间的 uapi 版本后，第一次开机模块不会加载，`su` 也不能用。打开管理器更新 ksud，再重启即可。
- **6.6 记录的 64K mTHP"最后一块 UFFDIO_MOVE EAGAIN→EEXIST"** & **userfaultfd 区间按 4K 读回** & **shmem 不开 64K 大页**：均为设计/测试预期行为。
- **开机时 3 个 init 服务 SIGABRT**（`init.qti.ufs.debug.sh`、`oplus_kmsg_wb_helper`、`qti-testscripts`）：ROM SELinux 策略缺少对应域，与内核无关。
- **memcomp 压缩池在 `dumpsys meminfo` 中记为 "Lost RAM"**，不出现在 `/proc/meminfo`。
- **`dmesg` 偶发 `qdss already unprepared` / `clk_core_disable` WARN**：休眠 `s2idle` 时 `coresight_funnel` 运行时电源管理非致命警告，不会导致重启。
- **`oplus_btuart_ux.ko` 硬编码偏移 kprobe**：与 PGO/LTO 函数布局不兼容，已通过 `opt/pgo/mods-drop.txt` 剔除（`71de462`），不影响蓝牙核心。

## 未完成 / 后续方向

1. **跟进当前构建 Run `49832884291`**：编完后刷机验收 `mm_osvelte` 修复（`lowmem_dbg/dump` 不再 Panic），并在 WSL2 首次 `full` 完成后保留好热工作区与 `vendor-prep-cache`。
2. **`opt/scx_oryon/` 自有 `sched_ext` 调度器（本地有未提交改动，暂挂）**：
   - 本地修改文件：`opt/scx_oryon/{build.sh,scx_oryon.h,scx_oryon.bpf.c,scx_oryon.c}`（尚未提交）。
   - 已修复两个前期根因：① 移除非法的 `scx_bpf_dsq_move_to_local(SCX_DSQ_GLOBAL)`，改用用户自定义 `DSQ_FALLBACK = 4` + `kick_idle_range` + `.timeout_ms = 5000U`，已在 **8 核 QEMU 压测 + CPU 热插拔中 0 报错通过**；② 定位到前期真机卡死重启是因为 OPPO `oplus_bsp_sched_assist.ko` 会把 `sched_ext` 任务塞进 CPU-A 的 `orq->ux_list` 红黑树、跨核迁移后在 CPU-B 无锁 `rb_erase` 破坏树结构，已在 `scx_oryon.c` 挂载前关闭 `sched_assist_enabled=0`、`lb_enable=0`、`sched_ddl_enabled=0`、`panic_on_walt_bug=0` 并等待 80 ms 排空。
   - 下一步：主人决定继续时，编译 arm64 二进制并上真机实测验证，稳定后再提交推送。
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
