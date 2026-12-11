# OnePlus 13 · Linux 6.18.67 实验性稳定版（run #60）

- 机型与 ROM：CPH2653，ColorOS 17（17.0.1.202 EX01）实测
- 镜像：`boot-full-flash-avb.img`（96 MiB，可直接刷 boot，也可 `fastboot boot`）
- SHA256：`5f1527047e701ad21770884845471c51c2302ec5d33e2b8cc13e1363e2cb17d4`
- 源码：walunt236/op13_kernel_6.18 `ae9fe55`（之后的提交只加了测试程序，不影响镜像内容）

## 主要内容

### 内存
- **memcomp 代替 zram（实验）**：回收的匿名页和 shmem 页用 lz4 压缩后直接存在内存里，不经过块设备，也不用 swap。支持 16K/64K 大页整块压缩，2 MB 大页先拆成 64K 再压缩。实测开机后存 2 GB 左右，压缩率约 3.3 倍。
- **代替一加 zram_opt 的回收策略**：kswapd 和直接回收分开设 swappiness（160 / 60）；压缩池存量超过内存的 75% 时停止回收匿名页；RT 任务在直接回收时不被节流。参数可在 `/sys/module/memcomp/parameters/` 调整。
- **缺页处理优化**（移植自 Barry Song 的补丁，上游 linux-mm 仍在审）：缺页时等完 I/O，不再退回 mmap_lock，而是继续在 per-VMA 锁下重试；页已经读好、只是被锁着时，直接等锁，不再重试。作者在手机上实测，应用热启动时 mmap_lock 的读等待减少约 96%。
- **线性映射用大块页（BBML2，实验）**：让骁龙 8 至尊版的 Oryon 核按 BBML2 处理，内核的线性映射可以用大块页，减轻 TLB 压力，页表还省出约 30 MB 内存。8 个核都报告支持 BBML2；高通没有公开保证不会触发 TLB 冲突异常，目前实测没有出现。

### 稳定性
- **重启不再 panic**：Wi-Fi 平台驱动 cnss2 回调 Wi-Fi 驱动时，两边的函数原型不一致，被 kCFI 拦下，以前每次重启都会内核崩溃并写一份 256 MB 的 minidump。已修复，并已合入上游（PR #4）。重启明显变快。
- **日志刷屏限频**：充电、蓝牙 UART、eSIM、显示（ADFR、背光、面板命令）、触摸、指纹、Wi-Fi 挂起唤醒、binder 等高频的 info 日志，每个调用点每分钟最多 3 行。error 级别的日志不动。
- **其他修复**：充电 plc 的 proc 告警、亮屏时的 vblank 告警。

### Root 与模块
- **KernelSU 编进内核**：官方 tiann/KernelSU 32765（`419f6772`），跟随 main 最新。
- **NoMount 编进内核**：v2.3.1-1，模块通过 VFS 路径重定向生效，不用 OverlayFS 或 magic mount。
- **HMBird 管理器永久关闭**：一加 13 的 ROM 没有它需要的插件，它在 6.18 上会循环崩溃。

### 性能
- **ThinLTO**（上游已去掉，本版保留），以及上游的性能层：针对 Oryon 调优、热点路径 `-O3`、AutoFDO、ADIOS 调度器、BBRv3、NEON LZ4。上游的性能层最初也来自本 fork。
- **网络**：TTL/HL 改写（热点共享）、IPv6 NAT 和 MASQUERADE、ipset 等 netfilter 功能。
- **裁剪**：去掉手机上用不到的模块。

### 外部源码跟随
- KernelSU、ACK LTS、参考移植、一加 13 源码、touch-drivers 等改为每次构建跟随各自仓库的最新提交。本版用到的 touch-drivers 是 LA.VENDOR.15.4.0.r1-22500。

## 已知问题和注意事项
- **刷入后第一次开机，KernelSU 模块可能不加载，`su` 也可能不能用**：内核里的 KernelSU 比手机上的 ksud 新时会这样。打开 KernelSU 管理器（它会装上匹配的 ksud），再重启一次即可。
- **需要信号修复模块的设备，仍要装那个模块（nvbk）**：它是 KernelSU 模块，模块不加载时会没有信号。
- **memcomp 的压缩池不在 `/proc/meminfo` 里**：系统里看不到 swap（SwapTotal 为 0）；`dumpsys meminfo` 里压缩池算在 "Lost RAM" 里，以前 zram 会单独显示。lmkd 和 ColorOS 的内存管理看不到它，目前没有观察到杀后台变多，请留意。
- **开机日志里有 3 个 init 服务 SIGABRT**（`init.qti.ufs.debug.sh`、`oplus_kmsg_wb_helper`、`qti-testscripts`）：ROM 的 SELinux 策略里没有这些调试服务的域，init 切换上下文失败（`setexeccon ... Invalid argument`）。与内核无关，不影响使用。
- **memcomp 和 BBML2 都是实验性的**：已经在 QEMU 和真机上测试，但时间还不长。遇到问题时请保留日志（minidump 目录、`/proc/last_boot_reason`）再反馈。
