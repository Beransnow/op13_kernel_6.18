# 交接说明（2026-12-20）

fork 的长期说明在 [FORK.md](FORK.md)。这里写交接时的状态、环境迁移、约定和没做完的事。

## 现状

- `main` 是唯一的工作分支（`origin/main` 最新内核提交 **`5c9acee`**）；手机当前持久运行 **Run #127**（构建提交 `3e363e8`，含内置 `chaos` 调频器与 `0024` WALT newidle 活锁修复）。
  - Linux **6.18.68**，Full LTO（补齐 `load-pre`/`constraint-elimination`）+ B1 VP + CS-PGO + 2MB `TEXT_HOT` + `CONFIG_CFI=n` + `SHADOW_CALL_STACK=n`（释放 `x18`，硬件 PAC 在位）+ `HARDENED_USERCOPY=n` + `memcomp` 64B 展开 + `binder_debug` 宏短路 + 68s `fast_relink` + `HDR_SCHEME=3`。
  - **Tier 1（Run #119 起）**：`SLAB_FREELIST_HARDENED=n`、`SLAB_FREELIST_RANDOM=n`、`KASAN=n`、`KFENCE=n`、`SCHED_CLASS_EXT=y`。两个 6.18 永久黑名单：`INIT_STACK_ALL_ZERO=y` 不可关（`trace_android_vh_*` 传参未初始化会在极早期 `alloc_slab_page` 触发写只读内存 Oops，同 `5d2c372`）；`SCHEDSTATS=y` 不可关（`oplus_bsp_schedinfo`/`oplus_bsp_task_sched` 直接引用 `register_trace_sched_stat_{wait,sleep,blocked}`）；另永久禁用 `IOMMU_DEFAULT_DMA_LAZY`。
  - **工程 #1 SLUB Sheaves Everywhere（Run #120 已闭环，`13a5a27`，`opt/patches/0022-mm-slub-sheaves-everywhere.patch`）**：dmesg `SLUB: sheaves everywhere: 33 kmalloc caches enabled (sheaf32=288B sheaf16=160B) + auto <=2048B`；唯一缓存中 `sheaf_capacity>0` 172 个（123×32 + 49×16）。
  - **工程 #2 原生 Rust Binder + Oplus Hans 桥接（Run #123 已闭环，`ad565f9`，`opt/patches/0023-rust-binder-bridge-oplus-hans-vendor-hooks.patch`）**：纯内置 Rust Binder（`CONFIG_ANDROID_BINDER_IPC_RUST=y`、`# CONFIG_ANDROID_BINDER_IPC is not set`），桥接 `rust_binder_vh_{preset,trans,reply}`；5 个 Oplus 模块全 Live，`hans_handler` 冻结正常、零 Oops。
  - **工程 #3 自研通用多场景 `sched_ext` 调度器 `chaos`（进行中 — 四层地基已打完前两层）**：
    - **统一命名**：全栈去 `scx_` 前缀，统一叫 **`chaos`**——内置 cpufreq 调频器名 `chaos`、`sched_ext` `ops.name` 为 `chaos`、后续目录/二进制/bpffs pin/KSU 模块统一为 `opt/chaos/`、`chaos`、`/sys/fs/bpf/chaos/{link,stats,cfg}`。
    - **关键内核补丁 1（`ecf3834`，Run #124 验收通过）**：`opt/patches/0024-sched-fair-skip-vendor-newidle-balance-when-scx-enabled.patch`。根治外置 `sched-walt.ko` `walt_newidle_balance()` 将低优先级 `ext_sched_class` 误判为高优先级并返回 `pulled_task=-1` 引发 `RETRY_TASK` 无限活锁；`scx_minimal` M2（partial）与 M3（switch_all）均真机 PASS。
    - **关键内核补丁 2（`8c2cf43` + `3e363e8` + `5c9acee`，Layer 2 内置 `chaos` 调频器）**：`opt/patches/0025-sched-cpufreq-add-chaos-governor-for-scx.patch`（零 ABI 改动，可 `mode=gki_only`）。
      - `scx_switched_all()` 时精确 1:1 映射 `(scx_perf * max_cap) >> SCHED_CAPACITY_SHIFT`（彻底消除 `schedutil` 二次 `1.25×` 与 C0 `1024/836` 放大）；非全切时安全回退 `sugov_effective_cpu_perf()`。
      - 支持非对称限速 `up_rate_limit_us=500` / `down_rate_limit_us=4000` + EM 低效 OPP 跳过 `skip_ineff_opp=1`（自动跳过 SM8750 C0 的低效 `384`/`748 MHz`）。
      - `3e363e8` 修复审计发现的 3 个 Bug（`cached_raw_freq` 降频限速锁频、`CHAOS_CPUFREQ_DL` 死代码顺序、`min > max` 边界反转）并加 O(1) 提前剪枝；**`5c9acee` 修复 Run #127 真机测出的 `chaos_{up,down}_rate_limit_us_store()` 重复加锁 `attr_set->update_lock` 自死锁**（`governor_store()` 已持有该锁）。
    - **v1 原型（`opt/scx_oryon/`，本地未提交，留作对照/回退）真机实证**：
      - 查明并修复 `stop` 崩溃两根因：① **严禁写 `lb_enable=0`**（保持 `1` 让 `sa_balance.c` 走 `is_hmbird_enabled()` 同时压制 Oplus LB 与 WALT `walt_lb_tick()`）；② `stop` 必须轮询 `/sys/kernel/sched_ext/state == "disabled"`（20ms×250）+ `usleep(50000)` 后再逆序恢复节点（`panic_on_walt_bug` 须保存原值 `1162141211` 并在 stop 后恢复）。
      - 真机通过 3 档压测门限（10s 常规、15s 12 线程压测、2 轮 `cpu7/cpu5` 热插拔；stop 207ms、9/9 节点恢复、0 重启），并**连续稳定运行 10 小时 15 分 48 秒**（`local_fast` 3197 万次、L2 命中率 93.9%、`nr_rejected=0`、桌面 Janky 1.09%、P50 5ms / P95 8ms）。
      - 10h 长跑发现 ColorOS 后台守护进程（`oiface`/`horae`/`urcc-service`/`perf2-hal-service`）会把 `sched_assist_enabled` 写回 `3`、`cpufreq_bouncing` 写回 `1`（热插拔会把 `core_ctl` 写回 `1/1`），留待 Layer 4 KSU 模块做轻量守护。
  - **Run #127 镜像与验收（当前手机持久刷入版本）**：
    - `boot-full-flash-avb.img`：精确 96 MiB（`100,663,296` B，AVB VBMeta `2368 B`），SHA256 `c31ff227e57c7bd52a6a661628bf2dfad82f887df4606a7a6f3987dbe03b3cca`，构建时间 `#1 SMP PREEMPT Sun Dec 20 06:06:11 UTC 2026`。
    - WSL2 存档：`/home/lily/k618/out-runs/127-3e363e8/`（Windows UNC：`\\wsl.localhost\Ubuntu-k618\home\lily\k618\out-runs\127-3e363e8\`）；上一代稳定存档 `/home/lily/k618/out-runs/124-ecf3834/`（`00f479ee...`）。
    - **持久化状态**：活动槽 `_b`，`/dev/block/by-name/boot_b` 实测 SHA256 与 Run #127 完全一致（已持久刷入）。
    - **真机验收**：`device_check.sh` **`fails: 0`**（`modules_loaded: 619`、`kernel_warnings: 0`、`memcomp` `lz4` `3.42x`、`adios`、`bbr`、`Enforcing`）；全量 `dmesg`（20,532 行）8 项异常全为 0，`Loaded Rust Binder`、`SLUB: sheaves everywhere` 在位；`scaling_available_governors` 显示 `walt conservative powersave performance chaos schedutil`，且用户已在 Scene/FKM 将 `policy0`/`policy6` 切至 `chaos` 正常运行（C0 `1152–3532 MHz`、C1 `1017 MHz`）。
    - **⚠ 待刷 Run #128**：Run #127 不含 `5c9acee`（写入 `policy*/chaos/{up,down}_rate_limit_us` 会自死锁，重启刷 Run #128 前勿再写这两个节点）。热工作区已由 Run #127 `mode=full` 完全重建，直接跑一次 **`mode=gki_only`**（~3–4 分钟）即可产出带 `5c9acee` 的 Run #128。
  - **其余已闭环基线**（详见历史记录）：`mm_osvelte` 已根治、`io_prefetch` v2 含 `trim_profiles.sh` 双格式修复与重启保档已验证（51 个 `.prof` 存活）、`fgetpriority` 跨 UID 拦截已验证（kprobe 回退）、`opt/pins.py` 与 `.env` 代理在位、Full LTO 默认 `--lto-partitions=1`（32 GB 宿主防 OOM）。
  - 本地仍有未提交的 `opt/scx_oryon/` 4 个修改与 `.workbuddy-ai/`（均勿误提交）。

### SM8750 实机 Energy Model 与 v1 升频偏激根因（Layer 1 实测档案）

- **Cluster 0（`cpu0..5`，Perf，cap=836，`EM_PERF_DOMAIN_SKIP_INEFFICIENCIES`）**：
  - `384 MHz`（cost 1136）与 `748 MHz`（cost 1289）均标 `inefficient=1`，能效劣于 `556 MHz`（1131）与 `960 MHz`（1288）。
  - 黄金甜点区间：`556(1131) → 960(1288) → 1152(1290) → 1363(1404) → 1555(1521) → 1785(1647) → 1996(1776) → 2400(2074)`；`2745(2417)` 之上进入陡升区，顶频 `3532(3702)`。
- **Cluster 1（`cpu6..7`，Prime，cap=1024）**：
  - 最低档 `1017 MHz`（cost 1800）已贵过 C0 `1996 MHz`（1776）；`3513 MHz`（4287）贵过 C0 满频 `3532 MHz`（3702）。
  - 晋升原则：仅在单核需求逼近/超过 C0 上限（`util >= 760` 或 `uclamp >= 560`）或 C0 6 核全满且有关键任务溢出时才唤醒 C1。
- **v1 升频偏激的四层叠加根因**：
  1. BPF 1.25× 余量 + `schedutil` 二次 1.25× 余量 + `schedutil` C0 `1024/836=1.225×` 畸变 = **1.91× 放大**（已由 `cpufreq_chaos` 根治为精确 1:1）。
  2. v1 `eval_task()` 将 `run_avg <= 1.8ms` 全部标 `is_crit` 且允许唤醒链病毒式传染，导致 10h 内 **99.7% C0 入队被标为 `crit`**（349.6 万 vs 1.1 万），反复触发 `C0_CRIT_PERF_FLOOR=420` 直接跳过 `1152–1785 MHz` 甜点区并饿死 `light_pack_hit`（10h 仅 1,624 次）。v2 将通过**四级分类 + per-CPU 聚合 `cctx->util_ewma` + BPF `cfg` 热调表**根治。

### 五代同口径 PMU（Run #111–#123 档案）

固定命令（root，18s，全核 `:k` 事件 + 20s 轻量活动 loop）：

```sh
simpleperf stat -a --duration 18 -e cpu-cycles:k,instructions:k,raw-l1i-cache-refill:k,raw-l1i-tlb-refill:k,branch-misses:k
```

| 代际 | 均值 CPI | L1-icache MPKI | iTLB MPKI | branch-miss MPKI | 备注 |
|---|---:|---:|---:|---:|---|
| Run #111 | 0.6919 | 0.7154 | 0.0580 | 2.8461 | 历史基线 |
| Run #112 | 0.6830 | 0.7506 | 0.0404 | 2.8563 | — |
| Run #115 | 0.6559 | 0.7302 | 0.0588 | 2.7911 | Full LTO + CS-PGO + memcomp/binder_debug |
| Run #120 | 0.6406 | 0.6296 | 0.0454 | 2.7248 | Tier 1 + SLUB Sheaves Everywhere |
| Run #123 | 0.7198 | 1.5757 | 0.1266 | 3.3733 | Rust Binder + Hans（启动微信/X后紧接测量，非同前置条件） |

### CS-PGO 资产

- `/home/dev/k618/pgo/vmlinux.profdata`（B1+CS 合并版，25,689,704 B，SHA256 `7b9c970d...078`）；纯 B1 备份 `vmlinux-61868-b1-only.profdata`；`csgen` 备份 `boot-csgen-7d9ee27.img`（100.65 MiB，仅 `fastboot boot` 不可直刷）。待四大工程全部收官后统一重采。

## 2026-12-18 实验结论（已证伪 / 暂不推）

- 全局 `64kB=always` mTHP（68% fallback）、F2FS `IS_VERITY` Large Folios（覆盖率 0%）、`MADV_COLLAPSE`（order-9=0 ENOMEM）、`memcomp` 0016–0018 唤醒（60s 仅省 64 KiB）、`oplus_locking_strategy` 位掩码裁剪（无净收益，保持 `32879`）、HMBird II（不接入）。

## 约定

- 直接提交、推送到 fork 的 `main`，不开分支，不开 PR；**不触碰**上游 `scripts/`/`tools/`，改动放 `opt/` 由构建期注入。
- 提交身份：`whats_up <123578293+walunt236@users.noreply.github.com>`（作者和提交者均为它）。
- **每次编译完成必须同时发送 Windows UNC（`\\wsl.localhost\Ubuntu-k618\home\lily\k618\out-runs\...`）与 WSL（`/home/lily/k618/out-runs/...`）两个绝对路径**。
- **CI 编译均由用户手动触发**，不自动触发 workflow。
- 分工偏好：重型多文件编码/脚手架/批量构建可开清晰任务单交给执行模型，主代理负责架构设计、提交逐行审计（必跑 `git show <sha>`）与真机根因排查。

## 未完成 / 下一步（按顺序）

**四大工程路线**：✅ #1 SLUB Sheaves Everywhere（Run #120）→ ✅ #2 原生 Rust Binder + Hans 桥接（Run #123）→ 🔥 **#3 自研多场景 `sched_ext` 调度器 `chaos`**（当前）→ ⏳ #4 Linux 6.19 `SCHED_MM_CID` + VMA 无锁扩展 → 🏁 统一重采 B1 VP + CS-PGO。

1. **立即项 A — 编译并刷入 Run #128（`mode=gki_only`，~3–4 分钟）**：
   - 将 `5c9acee`（`chaos` 调频器 sysfs 写入防死锁修复）编入内核，开机后验收写入 `policy{0,6}/chaos/{up_rate_limit_us,down_rate_limit_us,skip_ineff_opp}` 秒返不卡死。
2. **立即项 B — 落地 `opt/chaos/`（Layer 1 `bench_suite.sh` + Layer 3 `chaos` v2 核心，可派给执行模型）**：
   - 全部去 `scx_` 前缀：`opt/chaos/{chaos.h,chaos.bpf.c,chaos.c,build.sh,bench_suite.sh}`，二进制 `chaos`，pin `/sys/fs/bpf/chaos/{link,stats,cfg}`。
   - 核心升级：双轨利用率引擎（per-task + per-CPU 聚合 `cctx->util_ewma`）、四级任务分类（Tier 0 真交互 / Tier 1 短脉冲低延迟不拉底频 / Tier 2 普通 / Tier 3 后台限流打包 `cpu0..1`）、对齐 SM8750 EM 的 C0/C1 曲线、pinned `cfg` map 热调（`chaos profile balanced|performance|powersave` 与 `chaos tune key=val` 毫秒级免重启生效）、默认切换 `policy0/6` 到内置 `chaos` 调频器（写入前处理 `0444` 权限，完整继承 `lb_enable=untouched`、`panic_on_walt_bug` 备份恢复与 `stop` 轮询 `disabled` 安全逻辑）。
   - `bench_suite.sh`：纯 Android `/system/bin/sh`（禁 bashisms / GNU `sed \x1b`），覆盖 15s 轻载功耗（µA×µV→mW）+ `time_in_state` OPP 分布（含 `384`/`748 MHz` 占比）、5 应用冷启动、桌面 `gfxinfo` 滑动帧率、10s 多核吞吐 + `dmesg -r` 体检。
3. **A/B 真机实测与调优**：
   - 在 Run #128 上跑 `bench_suite.sh` 对比 `walt` vs `chaos`（`balanced`/`performance`/`powersave`），按实测数据精细标定参数；达标后清理旧 `opt/scx_oryon/` 未提交草稿。
4. **Layer 4 — `chaos` KernelSU 生产模块**：
   - 开机自动挂载、防重启循环自动回退 `walt`、轻量守护被 ColorOS 后台改回的 `sched_assist_enabled=0` / `cpufreq_bouncing=0` / `core_ctl=0`。
5. **工程 #4**：Linux 6.19 `SCHED_MM_CID` 重写 + Per-VMA 无锁扩展；之后统一重采 B1+CS PGO。

## 已知问题（已查明，无需修）

- KernelSU 跟随 main 提升 uapi 后首次开机需在管理器更新 ksud 并重启。
- 开机 3 个 init 服务 SIGABRT（ROM SELinux 策略缺失，与内核无关）；`dmesg` 偶发 `qdss already unprepared` / `clk_core_disable` WARN（高通 `s2idle` 非致命警告）；`memcomp` 压缩池计入 `dumpsys meminfo` 的 Lost RAM；`oplus_btuart_ux.ko` 已通过 `opt/pgo/mods-drop.txt` 剔除。
- 本地未跟踪临时目录 `.workbuddy-ai/`、`_forensics/` 勿误提交。

## 环境（原生 WSL2）

- **编译宿主**：原生 **WSL `3.0.5.0` + `Ubuntu-k618`**（Ubuntu 26.04.1 LTS，独立 NVMe `G:\WSL\Ubuntu`），默认用户 `lily`（`/home/dev -> /home/lily`），32 GB RAM / 16 核 / `networkingMode=mirrored`。
- **WSL Git 直推已打通**：`/home/lily/.gitconfig` 已配 `whats_up` 身份、`http.version=HTTP/1.1` 及 `credential.helper` 桥接 Windows `gh.exe auth git-credential`（剥离 `\r`），在 WSL 内可直接 `git push origin main < /dev/null`。
- **WSL 直连手机 ADB**：`/mnt/c/WINDOWS/system32/adb.exe` 可从 WSL 直接调用（`adb.exe -s ba46281e`）；向手机传 WSL 文件可用 `adb.exe shell "cat > /data/local/tmp/..." < localfile`。若 Windows `adb` 报 `cannot connect to daemon`，多为僵死 `adb.exe`，`taskkill /F /IM adb.exe && adb start-server` 即可恢复。
- **GitHub Self-Hosted Runner**：`kbuild-618`（`id=22`，systemd 常驻），工作目录 `/home/dev/k618/actions-runner-618/_work/op13_kernel_6.18/op13_kernel_6.18`（Run #127 `mode=full` 后热工作区与 `.ccache` / `vendor-prep-cache` 均完好）。
- **工具链**：`clang-22`/`lld-22` `22.1.2`、`pahole v1.31`、`rustc 1.100.1` + `rust-src`、`bindgen 0.72.1`、`qemu-system-arm 10.2.1`、`ccache 4.12.3`；树内 `bpftool` 位于 `$WORK/src/mods8850/kernel_platform/oplus/tools/bpftool`；`arm64-sysroot` 位于 `/home/lily/k618/arm64-sysroot/lib`。
