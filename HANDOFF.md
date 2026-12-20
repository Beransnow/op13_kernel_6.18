# 交接说明（2026-12-21 00:30）

fork 的长期说明在 [FORK.md](FORK.md)。这里写交接时的状态、环境迁移、约定和没做完的事。

## 现状

- `main` 是唯一的工作分支（`origin/main` 最新内核提交 **`352972a`**，最新 `chaos` 提交见 `git log -1`）；手机持久运行 **Run #130**（构建提交 `352972a`，构建时间 `#1 SMP PREEMPT Sun Dec 20 08:11:54 UTC 2026`，活动槽 `_b`；当前通过 KSU 模块 `chaos_sched` **v5.5** 运行 **`chaos` v5.5 `auto`（`native-gated` + `sensor_bridge=yes`，零 `guard`）**，可随时 `/data/adb/modules/chaos_sched/bin/chaos stop` 或 `/data/local/tmp/chaos stop` 还原 100% 原厂 `walt`）。
  - Linux **6.18.68**，Full LTO（补齐 `load-pre`/`constraint-elimination`）+ B1 VP + CS-PGO + 2MB `TEXT_HOT` + `CONFIG_CFI=n` + `SHADOW_CALL_STACK=n`（释放 `x18`，硬件 PAC 在位）+ `HARDENED_USERCOPY=n` + `memcomp` 64B 展开 + `binder_debug` 宏短路 + 68s `fast_relink` + `HDR_SCHEME=3`。
  - **Tier 1（Run #119 起）**：`SLAB_FREELIST_HARDENED=n`、`SLAB_FREELIST_RANDOM=n`、`KASAN=n`、`KFENCE=n`、`SCHED_CLASS_EXT=y`。两个 6.18 永久黑名单：`INIT_STACK_ALL_ZERO=y` 不可关；`SCHEDSTATS=y` 不可关；另永久禁用 `IOMMU_DEFAULT_DMA_LAZY`。
  - **工程 #1 SLUB Sheaves Everywhere（Run #120 已闭环，`13a5a27`）**、**工程 #2 原生 Rust Binder + Oplus Hans 桥接（Run #123 已闭环，`ad565f9`）**。
  - **工程 #3 自研通用多场景 `sched_ext` 调度器 `chaos`（Run #130 内核原生门控 + 语义桥接 + v5.3 `auto` 重型日用与 PMU 双反超原厂闭环）**：
    - **内核地基补丁**：
      - `opt/patches/0024-sched-fair-skip-vendor-newidle-balance-when-scx-enabled.patch`（`ecf3834`，防 WALT newidle 活锁）。
      - `opt/patches/0025-sched-cpufreq-add-chaos-governor-for-scx.patch`（`5c9acee`，内置 1:1 `cpufreq_chaos` + EM 跳低效频点 + sysfs 防死锁）。
      - `opt/patches/0026-sched-ext-chaos-sensor-bridge.patch`（`352972a`，无锁只读语义桥：`chaos_vendor_{task,frame}_hint_fn` + `scx_bpf_chaos_{task,frame}_hint` kfunc，零 `task_struct` 改动、零 BTF 膨胀）。
      - `opt/vendor_fix.py`（20 条锚点，`op13` 树 `scx_switched_all()` 门控 + `android_vh_scx_enabled` 异步解锁 + 传感器注册）+ `opt/walt_chaos_gate.py`（`sched-walt` 含 `core_ctl` `PAUSE_SBT` 门控 + `sched-penalty` 门控）+ `opt/apply_inject.py`（20 条 `OP13FIX` 硬核对）。
    - **`chaos` v5.5（`opt/chaos/`，在 v5.4 零子程序/无定时器/宽限窗稳定性闭环基础上，把 SM8750 响应速度、6T 重压流畅度、满载吞吐与内核开销全部刷新历史纪录）**：
      - **v5.5 四项精准性能与能效突破**：
        1. **对称零延迟 DVFS 通道（6 旋钮 `up0=dn0=up6=dn6=0`）**：消除 v5.4 `up=500us / down=0us` 非对称锁死陷阱（微空闲瞬间掉频后 500 µs 内拒升频），将微调防抖（`diff <= 128` 500 µs）与突发唤醒即时穿透全权收口到 `chaos.bpf.c` 单层。
        2. **C1 双簇对称 4 ms 忙态降频门控（`c1_last_down_ts`）+ SM8750 C0 EM 拐点对齐（`c1_promote=700 / c1_demote=480`）**：避免 Prime 大核在 1017–4320 MHz 间无谓锯齿抖动，同时让重核线程恰在 C0 能效拐点附近果断晋升。
        3. **活动帧按比例 `fputil` C0 地板（`260 + (fputil >> 1)`，限幅 `330..565` = `1152–1996 MHz`）**：精准贴合 C0 黄金甜点区间上沿（仍低于 C1 最低档 `1017 MHz` 成本），零额外待机功耗下显著压平掉帧与冷启抖动。
        4. **零 kfunc 既闲核快返（`chaos_dispatch()`）**：对已降频且静默的空闲核跳过 `bpf_ktime_get_ns()` 与 `drop_cpuperf_idle()`，进一步压缩轻载与静置期内核周期。
      - **继承 v5.4 三大硬件取证稳定性基石**：0 个 `.text` BPF-to-BPF 子程序（根治 ARM64 `Oops - FPAC`）、零 `bpf_timer`（根治 `rq->lock ↔ hrtimer` ABBA 死锁）、`dsq_enq_ts[8]` 500 µs 宽限窗 + `!(enq_flags & SCX_ENQ_REENQ)` 保护（根治 `direct_dispatch()` 竞态与看门狗 `runnable task stall`）。
      - **KSU 模块 `chaos_sched`（用户明确保留以便迭代）**：`opt/chaos/ksu/`、`chaos-ksu.zip`（`1,295,314` B，SHA256 `4c88c9a3d9f961f97351fe4cf5cece1e02b2a719be20e25a803fb8f6eea4fe82`）与手机 `/data/adb/modules/chaos_sched/`（`version=v5.5`、`versionCode=550`，`bin/chaos` `3,022,864` B、SHA256 `b6a495fd82202028c905fdaf88a9530629074f1f3a22dc0094904a0be5dc97dc`）已全部同步并开启 `profile=auto`。
    - **Run #130 真机重型日用连续 2 轮 + 6T 重压 + 8s 8T 同口径 PMU 实测（`chaos` v5.5 `auto` vs 原厂 `walt`，全部亮屏满血）**：
      - **8 款重型日用冷启动（历史新纪录）**：v5.5 暖缓存 **`4,436ms`（均 `554ms`）** vs 原厂 `walt` `6,309ms`（均 `788ms`）= **快 `-29.7%`**（Chrome `178ms`、微信 `293ms`、设置 `372ms`、抖音 `470ms`、小黑盒 `583ms`、B 站 `1,407ms`）。
      - **6 应用 12 次快速热切（历史新纪录）**：v5.5 **`882ms` / `869ms`（均 `72–73ms`）** vs `walt` `1,145ms`（均 `95ms`）= **快 `-23.0% ~ -24.1%`**。
      - **120Hz 信息流滑动 + 6T 后台重压（`nice -n 15`）**：正常滑动 X **`0.00%` jank（`P50=5ms P99=7ms`）**、小黑盒 **`0.00%–0.29%`**、桌面 **`0.00%–0.25%`**、B 站 `0.27%–0.55%`；**6 线程后台满载压测下桌面 120Hz 滑动 `527 帧 Janky=0 (0.00%) P50=P90=P95=P99=5ms`**！
      - **10s 8T `sha256sum` + 20 路并发 `grep`（历史新纪录）**：v5.5 **`2,556 / 2,472 MiB/s`（+37.7% vs `walt` `1,856`）**，8 核极差 `<0.6%`（`796..801`），`grep_probes=20/20`，温升仅 `+0.3°C`。
      - **8s 8T 纯算力同口径 `simpleperf` PMU（历史新纪录）**：**`cpu-cycles:k = 2.726B`（vs `walt` `5.19B`，`-47.5%`）**、**`instructions:k = 0.999B`（vs `walt` `6.42B`，`-84.4%`）**、`L1i-refill=5.05M`、`branch-misses=4.55M`。
      - **15s 亮屏静置频点驻留（有线充电复测，比 v5.4 更安静；纯电池静置待机功耗 v5.4 同源实测 `723 mW` vs `walt` `812 mW` `-11.0%`）**：**C0 `556 MHz 97.8%`（`avg=570 MHz`，`ineff=0.0%`，`high_2400+=0.0%`）、C1 `1017 MHz 100.0%`（`p6_trans=0`）**；全套测毕 `state=enabled nr_rejected=0 online=0-7`，`dmesg` 零报错。
  - **Run #130 镜像与产物路径**：
    - `boot-full-flash-avb.img`：精确 96 MiB（`100,663,296` B），SHA256 `3965716c2c16611e4f10878e45ab5b7ad94757714ebd880f102981bea9b85ecf`。
    - WSL2：`/home/lily/k618/out-runs/130-352972a/` | Windows UNC：`\\wsl.localhost\Ubuntu-k618\home\lily\k618\out-runs\130-352972a\`（前代 `128-5c9acee/`、`127-3e363e8/` 仍在）。
    - **`chaos` v5.5 产物**：`/home/lily/k618/chaos_build/{chaos,chaos-ksu.zip,*.txt}`（含 `realworld_v55_auto.txt`、`realworld_v55_r2.txt`、`extra_v55_pmu.txt` 与 KSU 包，已双向同步）| UNC：`\\wsl.localhost\Ubuntu-k618\home\lily\k618\chaos_build\` | D 盘镜像备份：`D:\Kernelbuild\_wsl_chaos_backup\`（未追踪，勿 `git add`）。
    - **日常主力无需重编内核**：仅跑 `bash /mnt/d/Kernelbuild/opt/chaos/build.sh`（秒级）。
  - 本地仍有未提交的 `opt/scx_oryon/*` 与未追踪目录 `_wsl_chaos_backup/`、`Microsoft/`（均勿误提交）。

### SM8750 实机 Energy Model 与 v1 升频偏激根因（Layer 1 实测档案）

- **Cluster 0（`cpu0..5`，Perf，cap=836，`EM_PERF_DOMAIN_SKIP_INEFFICIENCIES`）**：
  - `384 MHz`（cost 1136）与 `748 MHz`（cost 1289）均标 `inefficient=1`，能效劣于 `556 MHz`（1131）与 `960 MHz`（1288）。
  - 黄金甜点区间：`556(1131) → 960(1288) → 1152(1290) → 1363(1404) → 1555(1521) → 1785(1647) → 1996(1776) → 2400(2074)`；`2745(2417)` 之上进入陡升区，顶频 `3532(3702)`。
- **Cluster 1（`cpu6..7`，Prime，cap=1024）**：
  - 最低档 `1017 MHz`（cost 1800）已贵过 C0 `1996 MHz`（1776）；`3513 MHz`（4287）贵过 C0 满频 `3532 MHz`（3702）。
  - **晋升原则**：仅在单核需求逼近/超过 C0 能效拐点（v5.5 `c1_promote=700 / c1_demote=480` 或 `uclamp >= 560`）或 C0 6 核全满且有关键任务溢出时才唤醒 C1。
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

**四大工程路线**：✅ #1 SLUB Sheaves Everywhere（Run #120）→ ✅ #2 原生 Rust Binder + Hans 桥接（Run #123）→ ✅ **#3 自研多场景 `sched_ext` 调度器 `chaos`（Run #130 原生门控 + 语义桥接 + v5.5 `auto` 零崩溃稳定闭环与全维度新纪录）** → ⏳ #4 Linux 6.19 `SCHED_MM_CID` + VMA 无锁扩展 → 🏁 统一重采 B1 VP + CS-PGO。

1. **`chaos` 后续收尾（无需重编内核）**：
   - 多日日常长跑验证（信息流/视频/相机/游戏/`s2idle`），核查 `msm_performance`/`game_opt`/`oplus_omrg`/用户态 `scaling_governor` 有无旁路写入；后续迭代 `chaos` 后同步重打 `BUILD_OUT=/home/lily/k618/chaos_build bash opt/chaos/ksu/build_ksu_zip.sh` 并更新手机 `/data/adb/modules/chaos_sched/`，另可评估清理旧轮询 `guard` 代码。
2. **可选小项（随下次内核编包顺手带）**：`cpufreq_chaos.c` `chaos_update_shared()` 里 `cpu_bw_dl()` 绕过限流同步检查同簇兄弟核；或直接把 `chaos` 调频器 `up/down_rate_limit_us` 默认值设为 `0`（由 `chaos.bpf.c` 独家限流）。
3. **工程 #4**：Linux 6.19 `SCHED_MM_CID` 重写 + Per-VMA 无锁扩展；之后统一重采 B1+CS PGO。

## 已知问题（已查明，无需修）

- KernelSU 跟随 main 提升 uapi 后首次开机需在管理器更新 ksud 并重启。
- 开机 3 个 init 服务 SIGABRT（ROM SELinux 策略缺失，与内核无关）；`dmesg` 偶发 `qdss already unprepared` / `clk_core_disable` WARN（高通 `s2idle` 非致命警告）；`memcomp` 压缩池计入 `dumpsys meminfo` 的 Lost RAM；`oplus_btuart_ux.ko` 已通过 `opt/pgo/mods-drop.txt` 剔除。
- **交接避坑**：
  - 勿在 `cpufreq_chaos` 与 `chaos.bpf.c` 两层同时开 `down_rate_limit_us`（会拦掉 `cpuperf_set(cpu, 0)`，NOHZ 休眠核不重试导致双簇锁死高频）。
  - **ARM64 `CONFIG_ARM64_PTR_AUTH_KERNEL=y` + `sched_ext` 永久红线**：(1) 严禁在 `rq->lock` 回调内调用 `bpf_timer_start()`（`rq->lock ↔ hrtimer` ABBA 死锁）；(2) 保持零 `__noinline` BPF-to-BPF 子程序（避免 ARM64 多遍 `prog->is_func` JIT 触发 `Oops - FPAC`）；(3) `ops.enqueue()` 内的 `scx_bpf_dsq_insert*()` 为 `direct_dispatch()` 延迟提交，任何空队列 hint 必须带 `dsq_enq_ts` 宽限窗保护，防止异核提前清零导致看门狗 `runnable task stall`；(4) 严禁零间隔连环循环 `chaos stop && chaos start`（`00:11` `minidump.bin` 证实此时 `scx_root=NULL` 零 `Oops`/零 `FPAC`，属内核 `chaos ↔ walt` 卸载切换期 rq 竞态，启停测试之间务必至少间隔 `sleep 1`）。
  - 每次修改 `opt/chaos/` 后，务必同时重打 `BUILD_OUT=/home/lily/k618/chaos_build bash opt/chaos/ksu/build_ksu_zip.sh` 并同步手机 `/data/adb/modules/chaos_sched/`（保持 `0755`/`0644` 与 `u:object_r:system_file:s0`）及 D 盘 `_wsl_chaos_backup/chaos_build/`，避免重启回退旧版。
  - `bench_suite` 首轮冷启动易受冷缓存干扰（如 `settings=566ms`），对比冷启动请同温复测；`simpleperf` 仅在同负载（8s 8T `dd|sha256sum`）下横向比较。
  - 暂勿删 `opt/chaos/ksu/`（用户明确选择保留 KSU 模块）。
- 本地长期保留的脏文件/未追踪目录：`M opt/scx_oryon/*`、`?? _wsl_chaos_backup/`、`?? Microsoft/`（均勿误提交）。

## 环境（原生 WSL2）

- **编译宿主**：原生 **WSL `3.0.5.0` + `Ubuntu-k618`**（Ubuntu 26.04.1 LTS，独立 NVMe `G:\WSL\Ubuntu`），默认用户 `lily`（`/home/dev -> /home/lily`），32 GB RAM / 16 核 / `networkingMode=mirrored`。
- **WSL Git 直推已打通**：`/home/lily/.gitconfig` 已配 `whats_up` 身份、`http.version=HTTP/1.1` 及 `credential.helper` 桥接 Windows `gh.exe auth git-credential`（剥离 `\r`），在 WSL 内可直接 `git push origin main < /dev/null`。
- **WSL 直连手机 ADB**：`/mnt/c/WINDOWS/system32/adb.exe` 可从 WSL 直接调用（`adb.exe -s ba46281e`，务必带 `< /dev/null`）；传输二进制文件**务必用 `adb.exe push` / `adb.exe pull`**（勿用 `adb.exe shell "cat ..." < bin` 或 `> bin`，Windows 文本管道会破坏二进制或挂起 WSL 互操作）。若 Windows `adb` 报 `cannot connect to daemon`，多为僵死 `adb.exe`，`taskkill /F /IM adb.exe && adb start-server` 即可恢复。
- **GitHub Self-Hosted Runner**：`kbuild-618`（`id=22`，systemd 常驻），工作目录 `/home/dev/k618/actions-runner-618/_work/op13_kernel_6.18/op13_kernel_6.18`（Run #127 `mode=full` 后热工作区与 `.ccache` / `vendor-prep-cache` 均完好）。
- **工具链**：`clang-22`/`lld-22` `22.1.2`、`pahole v1.31`、`rustc 1.100.1` + `rust-src`、`bindgen 0.72.1`、`qemu-system-arm 10.2.1`、`ccache 4.12.3`；树内 `bpftool` 位于 `$WORK/src/mods8850/kernel_platform/oplus/tools/bpftool`；`arm64-sysroot` 位于 `/home/lily/k618/arm64-sysroot/lib`。
