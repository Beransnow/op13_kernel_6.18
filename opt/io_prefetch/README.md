# io_prefetch

冷启动 I/O 录制 + io_uring 并发预读引擎。单文件 C，仅依赖 libc 与 Linux UAPI。

## 编译

```
clang --target=aarch64-linux-gnu -static -O3 -Wall -Wextra -o io_prefetch io_prefetch.c
```

## 子命令

| 命令 | 说明 |
| --- | --- |
| `record <pkg> [duration_ms]` | 建独立 tracefs 实例 `/sys/kernel/tracing/instances/io_prefetch`，录 `mm_filemap_add_to_page_cache`，写 `profiles/<pkg>.prof`，退出清理实例 |
| `replay <pkg>` | 读 profile，经 io_uring `IORING_OP_FADVISE` 批量 `POSIX_FADV_WILLNEED`；`io_uring_setup` 失败时回退 `posix_fadvise` + `readahead` |
| `daemon [--profile-dir <dir>]` | 阻塞监听 `logcat -b events`，解析 `am_proc_start`，命中 profile 且过 10 s 冷却即 fork 回放 |
| `confirm` | io_uring 自检，输出 `mode=io_uring` 或 `mode=fallback` |

## profile 格式

每行 `<offset> <len> <path>`，`offset`/`len` 均为字节。`ofs` 取自 trace 的 `REC->index << 12`，已是字节偏移；长度按 `4096 << order`。

录制时按首次访问时间排序，同文件内间隔 ≤ 16384 B 的区间合并，总预读量上限 64 MiB；仅保留属于目标包 PID/TID 且为真实磁盘文件的事件（排除 `/proc` `/dev` `/sys` `anon_inode` `memfd` socket/pipe 与 deleted 文件）。

回放时按 `fstat` 裁剪超出 EOF 的 extent，失败分 `failed_sqe`（SQE/CQE 失败）与 `open_fail`（文件已不存在）两类统计。

## 部署

```
/data/adb/modules/io_prefetch/
├── bin/io_prefetch     0755
├── module.prop
├── service.sh          开机拉起 daemon
└── profiles/<pkg>.prof
```

## 注意

- 录制与回放只读用户数据文件，不修改系统全局 `/sys/kernel/tracing` 配置，实例目录用完即删。
- `service.sh` 与模块内脚本保持 LF 换行。
