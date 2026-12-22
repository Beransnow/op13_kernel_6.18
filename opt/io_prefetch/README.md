# io_prefetch v2 (Rust)

冷启动 I/O 纯 eBPF 自学习录制 + io_uring 并发预读引擎。零外部 crate、静态链接 `aarch64-unknown-linux-musl`（`-C target-cpu=oryon-1`），仅调用 Linux UAPI，零 libbpf 依赖。

## 编译

```bash
BUILD_OUT=/home/lily/k618/chaos_build bash opt/io_prefetch/build.sh
```

## 源码布局

- `src/sys.rs`：Linux UAPI 结构体、syscall 封装与信号处理
- `src/ebpf.rs`：`task_rename` 64 KiB + `filemap` 256 KiB eBPF ringbuf 引擎（RAII）
- `src/uring.rs`：`io_uring` `IORING_OP_FADVISE` 并发预读环（RAII）
- `src/profile.rs`：`/proc` 映射扫描、PSI 预算、v1/v2 profile 融合/去噪/LRU/原子写盘
- `src/daemon.rs`：8 槽预录状态机、`logcat` 前台确认/rekey/late-start 与冷却管理
- `src/main.rs`：`record` / `replay` / `daemon` / `confirm` 入口与日志轮转

## 子命令

| 命令 | 说明 |
| --- | --- |
| `record <pkg> [duration_ms] [--profile-dir <d>] [--discard-weak] [--no-ebpf]` | 默认用 `filemap:mm_filemap_add_to_page_cache` eBPF 录制：动态读 tracefs `id`，`watch_tgid`（HASH 32）+ `rec_rb`（256 KiB RINGBUF），`--no-ebpf` 或不可用时回退原 tracefs 实例；结果与已有 profile 融合写入 `<profile-dir>/<pkg>.prof` |
| `replay <pkg> [--profile-dir <d>]` | 读 profile，经 io_uring `IORING_OP_FADVISE` 批量 `POSIX_FADV_WILLNEED`；`io_uring_setup` 失败回退 `posix_fadvise` + `readahead`；受 PSI 自适应预算约束 |
| `daemon [--profile-dir <dir>] [--auto-learn] [--no-ebpf]` | `task_rename` eBPF 触发器 + 8 个内存预录槽位 + `logcat -b events` `am_proc_start` 前台确认；命中 profile 即异步 replay，满足条件时同时启动 4000 ms 精炼采集 |
| `confirm` | 自检 `io_uring`、`task_rename` 触发器、`filemap` 录制引擎与 PSI，输出 `mode=io_uring ... ebpf_trigger=ok ebpf_record=ok psi=ok` |

## eBPF 录制 ABI（Linux 6.18 arm64）

- tracepoint id 每次从 `/sys/kernel/tracing/events/filemap/mm_filemap_add_to_page_cache/id` 动态读取（当前 244，不写死）。
- 事件字段：offset 16 `i_ino` (u64)、offset 24 `index` (u64，`bytes_off = index << 12`)、offset 32 `s_dev` (u32，内核 MKDEV：`maj = s_dev >> 20`, `min = s_dev & 0xFFFFF`)、offset 36 `order` (u8，`len = 4096UL << order`)。
- 内核事件结构固定 32 B：`{ u32 tgid; u32 s_dev; u64 ino; u64 index; u8 order; u8 pad[7]; }`，pad 显式清零；`tgid = bpf_get_current_pid_tgid() >> 32`，仅 `watch_tgid` 命中才 reserve；`bpf_ringbuf_submit(..., flags=0)` 自适应唤醒。
- `cmd_record` 优先 eBPF；路径映射优先直接扫目标 `/proc/<pid>/maps`、`/proc/<pid>/fd`（已知 pid 时不再全扫 `/proc`）。

## daemon v2：毫秒级预录 + 零误学确认

1. `task_rename` 触发器（原 64 KiB 触发表不变）命中已有 profile：立即异步入队 replay（带 PSI 预算）；若 `runs < 4` 且距 `updated` > 3600 s，同时把该 tgid 加入 `watch_tgid` 录 4000 ms 精炼并融合写回。
2. 未命中 profile 的 `uid >= 10000`、进程名不含 `:` 的主进程：`task_rename` 时（0 ms）立刻加入 `watch_tgid` 开始内存预录；最多 **8** 个活跃槽位，每槽 **65536** 条事件上限。事件数组按需 `mmap` 增长（首块 1024 条），槽结束/丢弃时 `munmap` 归还；`watch_tgid` HASH 上限 **32**，为 8 槽并留余量。
   - 建槽时优先读 `/proc/<tgid>/cmdline` 的完整 argv[0] 作为 `proc/base`，同时单独保留原始 15 字节 `comm`（如 `com.twitter.android` → `twitter.android`），后者只用于未确认槽的后缀匹配，避免长包名在建槽/日志阶段被截断。
3. `am_proc_start` 先按 tgid/pid 精确匹配未确认槽；若 pid 无槽，才尝试 exact `proc` 或**唯一**的原始 15 字节 comm 后缀候选（多候选不猜）。后缀命中旧 tgid 槽时丢弃它，并以 ActivityManager 报告的 pid 重新 `slot_start` 一个 confirmed 槽（重新 `ts_add`、scan、开 4000 ms 窗口，不继承旧事件），记 `preelearn rekey`。正常同 pid 确认时用完整 `proc` 覆盖槽内 comm 名。`hostingType` 含 `activity` 后才标为已确认前台启动，从槽起点录满 4000 ms（或进程退出）后融合写 `.prof`。**2500 ms** 内未确认（`reason=confirm_timeout`），或确认前明确看到非 activity（service/broadcast，`reason=no_activity`）立即从 `watch_tgid` 移除并丢弃内存缓冲，零落盘。
4. 若 `am_proc_start` 到达时没有预录槽（例如 task_rename 未匹配），对满足 `uid >= 10000`、无 `:`、activity 的前台启动会补建 late-start 槽录 4000 ms；槽位未满（最多 8 个）时可直接接住。
5. `SIGTERM`/`SIGINT`：主循环 `poll()` 100 ms 超时 + 信号中断，清理全部 `watch_tgid`、关闭 record/trigger BPF fd 与 map、终止并等待子 `logcat` 后干净退出（无需 SIGKILL）。

## profile v2 格式与多轮融合

```
# iopref_v2 runs=<N> updated=<epoch_sec>
<off> <len> <hits> <path>
```

- 旧 v1 三列格式 `<off> <len> <path>` 继续可读，视为 `runs=1, hits=1`。
- 已有 profile 的第 2~4 轮精炼：新录制 extents 与旧 profile 按文件 + 区间重叠匹配，命中旧 extent `hits++`（并合并区间），新出现以 `hits=1` 纳入。
- `runs >= 3` 自动剔除 `hits == 1` 的偶发噪声（若剔除后总字节 < 1 MiB 则保留）；结果按 `hits` 降序、同 hits 按 `first_t` 升序排序，总预读上限 64 MiB。
- 写盘使用同目录临时文件 + `fsync` + `rename()` 原子替换。`runs >= 4` 后再次 record 则以新录制重新建 runs=1 profile。
- `replay` 结束若 `unique_files >= 4` 且 `open_fail * 2 > unique_files`，仍自动 `unlink` 该 profile 并写 `stale profile removed pkg=...` 自愈。

## PSI 自适应预算 + 回放优化

- 回放前读取 `/proc/pressure/memory`、`/proc/pressure/io` 的 `some avg10` 与 `/proc/meminfo` 的 `MemAvailable`：
  - 正常：64 MiB；
  - 中压（`mem avg10 >= 15.0` 或 `io avg10 >= 25.0` 或 `MemAvailable < 2500 MiB`）：16 MiB，只取排在前面的核心热段；
  - 高压（`mem avg10 >= 40.0` 或 `MemAvailable < 1500 MiB`）：跳过并打印 `replay skipped pkg=... reason=psi_high`。
- `fdentry` 缓存 `uint64_t size`，每个打开的文件只 `fstat()` 一次；`FD_CACHE_MAX` 提升到 **256**。
- 回放成功（非 stale、非 skip、queued > 0）后 `utimensat()` 刷新该 `.prof` 的 mtime。

## LRU（128 profiles）

- `LEARN_MAX_PROFILES` 提升至 **128**；写**新** profile 前若 `.prof` 数量已达上限，按 mtime 淘汰最久未使用的旧 `.prof`，并写日志 `lru evicted pkg=...`。
- 仅成功回放的活跃包刷新 mtime；跳过、stale 或失败不会刷新。

## stale profile 自愈与弱结果

- 弱结果阈值不变：总字节 < 1 MiB 或有效 extent < 5 时丢弃不写盘。
- `unique_files >= 4` 且 `open_fail * 2 > unique_files` 时删除旧 profile 等待重新学习。

## 部署

```
/data/adb/modules/io_prefetch/
├── bin/io_prefetch            0755 (v2)
├── bin/io_prefetch.bak-v1     旧版回滚备份
├── bin/io_prefetch.bak-v2     Bug 修复前 v2 回滚备份
├── module.prop
├── service.sh                 开机拉起 daemon --auto-learn
├── service.sh.bak             修改前脚本备份
├── trim_profiles.sh
├── trim_profiles.sh.bak       修改前脚本备份
└── profiles/<pkg>.prof        v1/v2 兼容，LRU 上限 128
```

- **开机 CE 解锁保护**：`service.sh` 调 `trim_profiles.sh` 之前等待 user 0 CE 就绪（`/data/user/0/android` 存在，且 `sys.user.0.ce_available` 为 `1`/`true` 或 `dumpsys user` 为 `RUNNING_UNLOCKED`；本机实际返回 `true`），最多轮询约 120 s；若仍未解锁则跳过 trim 并记日志。`trim_profiles.sh` 入口再做同一 guard，CE 未解锁时只记一行 `trim profiles: skipped ...` 并 `exit 0`，绝不把 `/data/user/0/...` 路径误判为 missing 而删除 `.prof`。

## 注意

- 录制/回放只读用户数据文件；eBPF 录制不再创建 tracefs 实例，tracefs 回退路径退出时会清理 `/sys/kernel/tracing/instances/io_prefetch`。
- 录制事件只读 `watch_tgid` 命中的目标 tgid；不修改全局 tracing 配置。
- daemon 现在可由 `SIGTERM`/`SIGINT` 优雅退出；`service.sh` 会 5 秒后自动拉起。
