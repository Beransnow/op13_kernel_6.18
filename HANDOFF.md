# 交接说明（2026-12-11）

fork 的长期说明在 [FORK.md](FORK.md)。这里写交接时的状态、约定和没做完的事。

## 现状

- `main` 是唯一的工作分支，所有改动都已推送。
- 手机（CPH2653，ColorOS 17.0.1.202，slot _b）刷的是 **run #60**（`ae9fe55`，memcomp 打开）。
  - 镜像 SHA256：`5f1527047e701ad21770884845471c51c2302ec5d33e2b8cc13e1363e2cb17d4`
  - 存档：编译机 `/home/dev/k618/out-runs/60-ae9fe55/`
- 真机检查 fails 0，内核警告 0。两张 SIM 都在网，KernelSU 模块全部加载，memcomp 压缩率约 3.5 倍。基线是 `device/op13/checks/run60-flashed.txt`。
- 发布说明草稿：[docs/release-run60.md](docs/release-run60.md)。

## 约定

- 直接提交、推送到 fork 的 `main`，不开分支，不开 PR。
- 不改上游的 `scripts/`、`tools/`。fork 的改动放在 `opt/`，构建时注入。
- 不往上游（palazik/op13_kernel_6.18）的 main 或 dev 推送。要给上游提修复，就在 fork 里开一个分支，生成 compare 链接，由仓库主人自己提交。PR 正文一句话说清楚，其余交给上游判断。
- 提交身份用 `whats_up <123578293+walunt236@users.noreply.github.com>`，作者和提交者都是它。每次提交时用 `--author` 和 `GIT_COMMITTER_NAME`/`GIT_COMMITTER_EMAIL` 指定，不改 git config。
- 对现有功能有影响的改动先不动。没被证伪的新技术可以试，但默认关闭，用 workflow 输入打开。

## 构建与验证

1. 构建：Actions 里运行 "OnePlus 13 6.18 本地编译"（`build-local.yml`）。当前发布版的输入是 `mode=full`、`memcomp=true`、`pins=follow`。
2. 取镜像：Windows 网络位置 **g615lm (VM 根目录)**，路径 `home\dev\k618\out-runs\<run>-<提交>\`。
3. 刷机后以 root 跑 `opt/device_check.sh`，输出和 `device/op13/checks/run60-flashed.txt` 做 diff。开机后 1–2 分钟内跑的话，`user0_unlocked` 可能因为还没解锁而 FAIL，解锁后重跑即可。
4. memcomp 回归测试在 `opt/memcomp/test/`，用法写在各文件开头。真机上的预期结果：
   - `mc64k`：64 个 64K 块整块压缩、整块读回，数据正确。
   - `uffd64k`：只有"相邻且不对齐"的布局失败，共 12 次，其余都通过。这是预期结果，原因见下面的已知问题。

## 已知问题（都已查明，不需要修）

- **KernelSU 跟随 main**：上游提高内核和 ksud 之间的 uapi 版本后，第一次开机模块不会加载，`su` 也不能用。打开管理器更新 ksud，再重启即可。run #58 遇到过一次（uapi 6 → 7）。
- **6.6 记录的 64K mTHP"最后一块 UFFDIO_MOVE EAGAIN→EEXIST"**：这是测试布局造成的，不是 bug。测试先写 src、后注册 dst，两段地址相邻又不按 64K 对齐，写 src 时分配的 64K 大页有 48K 落在 dst 末尾，于是 dst 已有页，返回 EEXIST 是正确结果。页不经过 memcomp 时也会这样，上游行为相同。
- **注册了 userfaultfd 的内存区，memcomp 按 4K 读回**：这是原作者为正确性加的限制。ART 的 GC 只在整理堆的短暂窗口里注册，实测没有命中。memcomp 本来就按页压缩，按 4K 读回时总解压量不变。
- **shmem 没开 64K 大页**：全机 Shmem 约 27 MB，开了也没有收益，所以维持原状。
- **开机时 3 个 init 服务 SIGABRT**（`init.qti.ufs.debug.sh`、`oplus_kmsg_wb_helper`、`qti-testscripts`）：ROM 的 SELinux 策略里没有这几个服务的域（`setexeccon ... Invalid argument`），与内核无关。
- **memcomp 的压缩池不出现在 `/proc/meminfo`**：它在 `dumpsys meminfo` 里算作 "Lost RAM"。lmkd 看不到它，目前没观察到杀后台变多。

## 等仓库主人决定

- 是否删除过时的远程分支 `origin/dev`（12 月 6 日的 5 个提交）和 `fix/cnss2-kcfi-update-status`（PR #4 已合入上游）。
- 是否建 GitHub release 草稿：需要 tag 名。96 MiB 镜像由主人自己上传，因为编译机上行只有约 85 KB/s。

## 后续方向

- 日常使用中观察 memcomp：切换应用卡不卡、lmkd 杀后台的次数、`/sys/kernel/mm/memcomp/stat`。
- run 摘要标出 watch-only 来源（memcomp 上游的两个分支、上游 fork 的 dev）有新提交时，手工合并或重新移植。上游 dev 的无冲突修复可以直接合并，上游的实现优先，fork 里重复的部分删掉。
- 还没做的实验：sched_ext（scx_lavd）运行时实验；AutoFDO/Propeller 重新采样放最后。
- AutoFDO：`perf/kernel.afdo` 是在 6.18.32（fork run #44）上采的。按 clang 的覆盖率报告，在 run #60 的源码上只有约 61% 的采样还能用上（`kernel/sched` 约 31%），所以值得重采。手机只能做 PMU 周期采样：设备树里没有 CPU 的 ETM/ETE/TRBE 节点，Oryon 也没有 SPE 和 BRBE。重采只能让 profile 重新对上代码，质量和原来一样。测量方法：编译时加 `KCFLAGS="-Wno-error=backend-plugin -mllvm -sample-profile-check-sample-coverage=101"`，再汇总 "were applied" 那些行。
- 可选：KSU uapi 版本变化时，在 run 摘要里提醒"刷机后先更新 ksud 再重启"。

## 环境

- 编译机：`dev@g615lm.local`（Ubuntu），runner 标签 `k618`，工作目录 `/home/dev/k618/actions-runner-618/_work/op13_kernel_6.18/op13_kernel_6.18`，工具链 `/usr/lib/llvm-22/bin`。主人的 Windows 电脑用 `~/.ssh/dsh_kbuild` 登录这台机器，手机也通过这台电脑上的 adb 连接。
- memcomp 开发克隆：`/home/dev/k618/mc/common`（分支 `memcomp-618`），输出目录 `/home/dev/k618/mc/out`。这棵树的配置开了 `MEMCOMP_DEBUG_STATS=y`，QEMU 测试用的 initramfs 目录是 `rd*`。改动定稿后导出成 `opt/memcomp/*.patch`。
- 6.6 版 memcomp 的资料在编译机的 `/home/dev/actions-runner/_work/oppo_oplus_realme_sm8750/oppo_oplus_realme_sm8750/other_patch/memcomp/`。
