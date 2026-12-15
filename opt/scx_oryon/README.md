# scx_oryon

专为 **骁龙 8 Elite（SM8750 Oryon 2+6 双 12 MiB 独立 L2 簇）+ Android 17 / ColorOS 17** 设计的全自动、零常驻守护进程、极低开销 `sched_ext` BPF 调度器。

## 核心架构

1. **零报错不变量**：
   - 窄亲和性任务（`cpuset` 的 `l-background` `0-3`、`limited` `1-5`、绑核内核线程）永远不进簇 DSQ，统一走已校验空闲直派或 `SCX_DSQ_GLOBAL`；
   - 簇队列（`DSQ_C0_CRIT/NORM`、`DSQ_C1_CRIT/NORM`）采用有界 vtime（最大滞后 8 ms）+ 完备消费顺序，数学上杜绝饥饿与 watchdog 踢出；
   - `init_task` 预分配 `task_ctx`，热路径零动态分配；`bpffs` 钉死 `/sys/fs/bpf/scx_oryon`，加载器退出后内核态自治（用户态 0% CPU，不被 `lmkd` 杀掉）。
2. **与 OPPO 官调零冲突**：
   - `SCX_OPS_SWITCH_ALL` 天然绕过挂在 `fair_sched_class` 上的 10 层 `sched_walt` / `oplus_bsp_sched_assist` / `oplus_locking_strategy` 钩子；
   - `start` 时自动关闭 `core_ctl` 与 `cpufreq_bouncing` 并切至 `schedutil`（`stop` 时完整还原）；
   - 完整保留并合作利用系统温控上限、`cpuset` 以及 ColorOS `uclamp_min` / `latency_sensitive`。
3. **极低自身开销 + 全自动自适应**：
   - `select_cpu()` 空闲命中直派 `SCX_DSQ_LOCAL`（跳过 `enqueue`/`dispatch`/DSQ 锁）；
   - 零额外 tracepoint：在 `select_cpu`/`enqueue` 唤醒者上下文里直接通过 `bpf_get_current_task_btf()` 实现唤醒链临界度继承；
   - 16 ms 快速 EWMA + 48 ms Prime 簇防乒乓滞回 + 轻载自动向 `cpu0–cpu1` 聚核 + `scx_bpf_cpuperf_set()` 自主快响应调频。

## 编译与验证

在编译机 `g615lm` 上执行：
```bash
bash opt/scx_oryon/build.sh
```

手机端操作：
```bash
scx_oryon start
scx_oryon status
sh stress_test.sh /data/local/tmp/scx_oryon 30
scx_oryon stop
```
