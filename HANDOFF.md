# 交接说明（2026-12-20）

fork 的长期说明在 [FORK.md](FORK.md)。这里写交接时的状态、环境迁移、约定和没做完的事。

## 现状

- `main` 是唯一的工作分支（`origin/main` 最新内核提交 **`5c9acee`**）；手机当前持久运行 **Run #128**（构建提交 `5c9acee`，含内置 `chaos` 调频器、`5c9acee` sysfs 防死锁修复与 `0024` WALT newidle 活锁修复；手机当前已安全还原至 `walt` 待命）。
  - Linux **6.18.68**，Full LTO（补齐 `load-pre`/`constraint-elimination`）+ B1 VP + CS-PGO + 2MB `TEXT_HOT` + `CONFIG_CFI=n` + `SHADOW_CALL_STACK=n`（释放 `x18`，硬件 PAC 在位）+ `HARDENED_USERCOPY=n` + `memcomp` 64B 展开 + `binder_debug` 宏短路 + 68s `fast_relink` + `HDR_SCHEME=3`。
  - **Tier 1（Run #119 起）**：`SLAB_FREELIST_HARDENED=n`、`SLAB_FREELIST_RANDOM=n`、`KASAN=n`、`KFENCE=n`、`SCHED_CLASS_EXT=y`。两个 6.18 永久黑名单：`INIT_STACK_ALL_ZERO=y` 不可关（`trace_android_vh_*` 传参未初始化会在极早期 `alloc_slab_page` 触发写只读内存 Oops，同 `5d2c372`）；`SCHEDSTATS=y` 不可关（`oplus_bsp_schedinfo`/`oplus_bsp_task_sched` 直接引用 `register_trace_sched_stat_{wait,sleep,blocked}`）；另永久禁用 `IOMMU_DEFAULT_DMA_LAZY`。
  - **工程 #1 SLUB Sheaves Everywhere（Run #120 已闭环，`13a5a27`，`opt/patches/0022-mm-slub-sheaves-everywhere.patch`）**：dmesg `SLUB: sheaves everywhere: 33 kmalloc caches enabled (sheaf32=288B sheaf16=160B) + auto <=2048B`；唯一缓存中 `sheaf_capacity>0` 172 个（123×32 + 49×16）。
  - **工程 #2 原生 Rust Binder + Oplus Hans 桥接（Run #123 已闭环，`ad565f9`，`opt/patches/0023-rust-binder-bridge-oplus-hans-vendor-hooks.patch`）**：纯内置 Rust Binder（`CONFIG_ANDROID_BINDER_IPC_RUST=y`、`# CONFIG_ANDROID_BINDER_IPC is not set`），桥接 `rust_binder_vh_{preset,trans,reply}`；5 个 Oplus 模块全 Live，`hans_handler` 冻结正常、零 Oops。
  - **工程 #3 自研通用多场景 `sched_ext` 调度器 `chaos`（四层地基全部落地并真机闭环 — v3.0）**：
    - **统一命名**：全栈去 `scx_` 前缀，统一叫 **`chaos`**——内置 cpufreq 调频器名 `chaos`、`sched_ext` `ops.name` 为 `chaos`、`opt/chaos/`、静态二进制 `chaos`、bpffs pin `/sys/fs/bpf/chaos/{link,stats,cfg}`、KernelSU 模块 `chaos-ksu.zip`。
    - **关键内核补丁 1（`ecf3834`，Run #124 验收通过）**：`opt/patches/0024-sched-fair-skip-vendor-newidle-balance-when-scx-enabled.patch`。
    - **关键内核补丁 2（`8c2cf43` + `3e363e8` + `5c9acee`，Run #128 验收通过）**：`opt/patches/0025-sched-cpufreq-add-chaos-governor-for-scx.patch`。`5c9acee` 修复 sysfs 写入死锁已在 Run #128 真机验证 `policy{0,6}/chaos/{up_rate_limit_us,down_rate_limit_us,skip_ineff_opp}` 秒返零死锁。
    - **v3.0 核心（`opt/chaos/`，已提交 `3307744` 并升级 v3.0）**：
      - 四级自主分类 + 双轨 16 ms 累积忙碌窗口（Track A + Track B，彻底修复短周期管道/IPC 低估）+ 精确 1:1 调频契约 + 250 µs DVFS kfunc 限流（节省 **49%–74%** `scx_bpf_cpuperf_set()`）。
      - 根治 `root_task_group`（`tg->parent == NULL`）`uclamp_min=1024` 误判（`t0_why_uclamp: 1500→0`）；`disp_seq` 周期保底排空 + `SLICE_T3_NS=2.5 ms` 数学无饥饿；C0 队列非空时 C1 空闲溢出与 `DSQ_C0_NORM` 工作窃取。
      - 更广接管回调：`cpu_release` + `scx_bpf_reenqueue_local()` / `cpu_acquire`（RT/DL 抢占感知，实测立即救回 **95%+** 阻塞任务）、`set_cpumask` O(1) 缓存、`yield()`。
      - 原生 C `chaos guard --daemon` 轻量守护（自适应 `300 ms`/`1.5 s`、`nice=19`）：接管并自动纠偏 **12 个冲突节点**（`sched_assist`/`sched_ddl`/`sched_group`/`frame_boost`/`frame_boost_stage`/`input_boost_ms`/`input_boost_freq` [根除 `748.8 MHz` 低效触摸升频]/`core_ctl{0,6}`/`cpufreq_bouncing`/`policy{0,6}` `chaos` 调频器）+ `panic_on_walt_bug`；严守 `lb_enable=1`、`audio/enable`、`scmi` 热控与 `ufs_qcom` 不动；`SIGTERM` 或 `sched_ext` 异常退出时自动 12/12 位级还原。
      - Layer 4 KernelSU 模块（`opt/chaos/ksu/` → `/home/lily/k618/chaos_build/chaos-ksu.zip`）：开机自动启动、2 次启动失败自动回退 `walt` 防重启循环、`action.sh` 一键循环切换 `balanced → performance → powersave → disabled`。
    - **Run #128 同温热缓存 A/B 实测（v3.0 原生 C guard vs 原厂 `walt_final`）**：
      - 5 应用冷启动：`balanced` **`985ms`（-9.7%）** / `performance` **`994ms`（-8.9%）** / `powersave` **`1066ms`（-2.3%）** vs `walt_final` `1091ms`。
      - 桌面滑动 `gfxinfo`：三档全 **`0.00%` Janky、`P50=P90=P95=5ms`、`P99=6ms`** vs `walt_final` `1/681 (0.15%) P99=7ms`。
      - 10s 8 线程 `sha256sum`：`powersave` **`1525 MiB/s`（+8.2%）** / `balanced` **`1565 MiB/s`（+11.0%）** / `performance` **`1716 MiB/s`（+21.7%）** vs `walt_final` `1410 MiB/s`。
      - 轻载 `ineff_748`：全三档 **`0.0%`** vs `walt_final` `5.4%`；L2 簇命中率 **92.0%–96.5%**；16T + 2× 热插拔酷刑 PASS，`stop` 120 ms 完整还原。
  - **Run #128 镜像与验收（当前手机持久刷入版本）**：
    - `boot-full-flash-avb.img`：精确 96 MiB（`100,663,296` B），SHA256 `f947efdd3772a11cd9b4671160509742417c829d01711f68d28ff12dc11af1b0`，构建时间 `#1 SMP PREEMPT Sun Dec 20 06:43:27 UTC 2026`。
    - WSL2 存档：`/home/lily/k618/out-runs/128-5c9acee/`（Windows UNC：`\\wsl.localhost\Ubuntu-k618\home\lily\k618\out-runs\128-5c9acee\`）；前代存档 `/home/lily/k618/out-runs/127-3e363e8/`、`/home/lily/k618/out-runs/124-ecf3834/`。
    - **真机验收**：`device_check.sh` **`fails: 0`**（`modules_loaded: 619`、`kernel_warnings: 0`、`memcomp` `lz4` `3.35x`、`adios`、`bbr`、`Enforcing`）；`Loaded Rust Binder`、`SLUB: sheaves everywhere` 在位，9 项崩溃/锁死全 0。
    - **chaos 产物**：`/home/lily/k618/chaos_build/{chaos,chaos-ksu.zip}`（UNC：`\\wsl.localhost\Ubuntu-k618\home\lily\k618\chaos_build\`）。
    - **日常迭代无需重编内核**：仅需跑 `opt/chaos/build.sh` 与 `opt/chaos/ksu/build_ksu_zip.sh`（秒级）。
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

**四大工程路线**：✅ #1 SLUB Sheaves Everywhere（Run #120）→ ✅ #2 原生 Rust Binder + Hans 桥接（Run #123）→ ✅ **#3 自研多场景 `sched_ext` 调度器 `chaos`（v3.0 + C guard + KSU 模块，Run #128 已真机闭环）** → ⏳ #4 Linux 6.19 `SCHED_MM_CID` + VMA 无锁扩展 → 🏁 统一重采 B1 VP + CS-PGO。

1. **准备 Run #129（`mode=full`，用户手动触发）—— `chaos` 原生所有权门控 + 零开销语义传感器桥接（一步到位）**：
   - 原生所有权门控：`opt/vendor_fix.py`（20 条锚点，`op13` 树，含 `cpufreq_bouncing.c` [+ `android_vh_scx_enabled` 异步解锁]、`frame_group.c` [含 `fbg_update_freq_hook`、保留语义更新]、`cfbt_boost.c`、`sa_balance.c`、`sa_fair.c` [含 `oplus_check_preempt_wakeup`]）、`opt/walt_chaos_gate.py`（`sched-walt`: `input-boost.c`/`walt_lb.c`/`walt.c`/`core_ctl.c` [`PAUSE_SBT` 门控并恢复已暂停核]；`sched-penalty`: `penalty.c`，保留 CRLF/LF）、以及 `opt/apply_inject.py`（注入 `scripts/build_walt.sh` 与 20 条 `OP13FIX` 硬核对；`opt/vendor_fix.py` 在 `VK1` 键内自动失效 `vendor-prep-cache`）。
   - ColorOS 语义传感器桥接（`CONFIG_DEBUG_INFO_BTF_MODULES` 未开，避免全模块 BTF 膨胀）：`opt/patches/0026-sched-ext-chaos-sensor-bridge.patch` 在 `kernel/sched/ext.c` 导出 `chaos_vendor_task_hint_fn` / `chaos_vendor_frame_hint_fn` 并注册 kfunc `scx_bpf_chaos_task_hint(p)`（`UX` / `im_flag` / `fbg_state` / `fbg_depth`）与 `scx_bpf_chaos_frame_hint(cluster_id)`（`policy_util` / `active_mask` / `pref_mask` / `frame_zone`）；由 `sched_assist.c` 与 `frame_group.c` 在 init 完成后无锁注册。
   - 全部 **12 个**受改 C 文件（含 `build_policy.c`/`ext.c`）已在 `/tmp` 副本通过真实 Kbuild `clang` 编译（0 错误、0 新增警告，导出与导入符号全部核实）与二次幂等验证。
   - **Run #129 刷入验收后**：验证纯 `chaos start balanced`（**不启 `guard`、不装 KSU 模块**）下 ColorOS 守护自由运行时零 `2438MHz` 钳制、`ineff_748=0.0%`、`core_ctl`/`PAUSE_SBT` 不隔离核心，顺带实测确认 `msm_performance`/`game_opt`/`oplus_omrg`/userspace `scaling_governor` 无旁路干扰，且 `walt` 模式 100% 原厂；随后立刻把 `chaos.bpf.c` 接上两个原生传感器 kfunc、精简 `chaos.c`、收敛单一自适应主模式、补齐唤醒延迟/BPF 开销/能效微基准与构建期 `init.rc` 无模块自启。
2. **精雕 `chaos` 与微基准闭环**：
   - 排查 `balanced` 轻载偶发高均值（vs `powersave` 762 MHz）；建立 BPF 开销、唤醒延迟直方图、帧节奏 P99/P99.9 与能效（mW/工作量）基准；仅在算法定型且实测卡在 BPF 边界时才评估局部下沉内核 C。
3. **工程 #4**：Linux 6.19 `SCHED_MM_CID` 重写 + Per-VMA 无锁扩展；之后统一重采 B1+CS PGO。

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
