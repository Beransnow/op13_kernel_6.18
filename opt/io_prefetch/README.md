# io_prefetch

冷启动 I/O 录制 + io_uring 并发预读引擎。单文件 C，仅依赖 libc 与 Linux UAPI。

## 编译

```
clang --target=aarch64-linux-gnu -static -O3 -Wall -Wextra -o io_prefetch io_prefetch.c
```

## 子命令

| 命令 | 说明 |
| --- | --- |
| `record <pkg> [duration_ms] [--profile-dir <d>] [--discard-weak]` | 建独立 tracefs 实例 `/sys/kernel/tracing/instances/io_prefetch`，录 `mm_filemap_add_to_page_cache`，写 `<profile-dir>/<pkg>.prof`，退出清理实例；`--discard-weak` 时结果不足 1 MiB 或不足 5 个 extent 则不写盘 |
| `replay <pkg>` | 读 profile，经 io_uring `IORING_OP_FADVISE` 批量 `POSIX_FADV_WILLNEED`；`io_uring_setup` 失败时回退 `posix_fadvise` + `readahead` |
| `daemon [--profile-dir <dir>] [--auto-learn] [--no-ebpf]` | 优先用内置只读 eBPF `task:task_rename` + 64 KiB `BPF_MAP_TYPE_RINGBUF` 毫秒级捕获 Zygote/USAP 子进程特化并即时回放已知 profile，同时通过统一 `poll()` 监听 `logcat -b events` 的 `am_proc_start` 驱动 `--auto-learn` 与兜底；多程序挂载安全，不影响其他 eBPF hook；eBPF 不可用时自动退回纯 logcat |
| `confirm` | `io_uring` 与 eBPF `task_rename` 触发器自检，输出 `mode=io_uring ... ebpf=ok` |

## auto-learn

仅当同时满足以下条件才后台录制（4000 ms），否则一律跳过：

1. `uid >= 10000`，跳过系统服务与 root 守护进程；
2. `hostingType` 含 `activity`，跳过 service / broadcast / provider 后台唤醒；
3. 进程名不含 `:`，跳过 `:push` `:remote` `:sandboxed_process` 等子进程；
4. 无正在运行的录制子进程（`waitpid(WNOHANG)` 确认，单并发，避免抢占 tracefs 实例）；
5. profile 总数 < 64；
6. 该包距上次学习尝试 > 1800 s。

录制结果总预读量 < 1 MiB 或有效 extent < 5 时丢弃不写盘。

## stale profile 自愈

`replay` 结束统计 `unique_files` 与 `open_fail`（按去重后的文件计）。当 `unique_files >= 4` 且 `open_fail * 2 > unique_files`（App 更新后 `/data/app/~~hash==/` 路径变化导致多数文件打不开）时，自动 `unlink` 该 profile 并写日志 `stale profile removed pkg=... (open_fail=X/Y)`，下次冷启动由 `--auto-learn` 重录新版路径。

## profile 格式

每行 `<offset> <len> <path>`，`offset`/`len` 均为字节。`ofs` 取自 trace 的 `REC->index << 12`，已是字节偏移；长度按 `4096 << order`。

录制时按首次访问时间排序，同文件内间隔 ≤ 16384 B 的区间合并，总预读量上限 64 MiB；仅保留属于目标包 PID/TID 且为真实磁盘文件的事件（排除 `/proc` `/dev` `/sys` `anon_inode` `memfd` socket/pipe 与 deleted 文件）。

回放时按 `fstat` 裁剪超出 EOF 的 extent，失败分 `failed_sqe`（SQE/CQE 失败）与 `open_fail`（按去重文件计的打开失败）两类统计。

## 部署

```
/data/adb/modules/io_prefetch/
├── bin/io_prefetch     0755
├── module.prop
├── service.sh          开机拉起 daemon --auto-learn
└── profiles/<pkg>.prof
```

## 注意

- 录制与回放只读用户数据文件，不修改系统全局 `/sys/kernel/tracing` 配置，实例目录用完即删。
- `service.sh` 与模块内脚本保持 LF 换行。
- daemon 需 `SIGKILL` 才能立即退出（阻塞在 logcat 管道读上，`SIGTERM` 只置停止标志）。
