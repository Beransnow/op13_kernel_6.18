#!/usr/bin/env python3
"""Fork 专属 vendor 驱动源码修复（Rust ashmem 兼容、chaos 原生所有权门控与传感器桥接；幂等）。"""
import os
import pathlib
import sys

args = sys.argv[1:]
IF_PRESENT = False
ONLY = None	# --only <text>: just the fixes whose file pattern contains it (the op15 tree: its Wi-Fi only)
while args and args[0].startswith("--"):
    if args[0] == "--if-present":
        IF_PRESENT = True
        args = args[1:]
    elif args[0] == "--only":
        ONLY = args[1]
        args = args[2:]
    else:
        sys.exit(f"vendor_fix: unknown option {args[0]}")
T = os.path.abspath(args[0])

# (文件 glob, 旧文本, 新文本, 已修标记)
FIXES = [
    # 0) Adreno 830 governor_msm_adreno_tz: chaos 帧截止时间前瞻 GPU 提频/保频
    ("**/graphics-kernel/governor_msm_adreno_tz.c",
     "#include \"msm_adreno_devfreq.h\"\n",
     "#include \"msm_adreno_devfreq.h\"\n"
     "#include <linux/ktime.h>\n"
     "#include <linux/static_key.h>\n"
     "#include <linux/chaos_soc.h>\n"
     "/* op13 fork: chaos-soc kgsl header (opt/vendor_fix.py) */\n"
     "extern struct static_key_false __scx_enabled;\n",
     "chaos-soc kgsl header"),
    ("**/graphics-kernel/governor_msm_adreno_tz.c",
     "\tif ((stats->total_time == 0) ||\n"
     "\t\t(priv->bin.total_time < FLOOR) ||\n"
     "\t\t(unsigned int) priv->bin.busy_time < MIN_BUSY) {\n"
     "\t\treturn 0;\n"
     "\t}\n",
     "\t/* op13 fork: chaos-soc kgsl lookahead (opt/vendor_fix.py) */\n"
     "\tif (static_branch_unlikely(&__scx_enabled) &&\n"
     "\t    (READ_ONCE(chaos_soc_ctrl.enable_mask) & CHAOS_SOC_EN_KGSL) &&\n"
     "\t    ktime_get_ns() < READ_ONCE(chaos_soc_ctrl.gpu_boost_until_ns)) {\n"
     "\t\tu32 step = READ_ONCE(chaos_soc_ctrl.gpu_min_boost);\n"
     "\t\tint cur_lv = devfreq_get_freq_level(devfreq, stats->current_frequency);\n"
     "\t\tif (step && cur_lv > 0) {\n"
     "\t\t\tint dst_lv = max(0, cur_lv - (int)step);\n"
     "\t\t\t*freq = devfreq->profile->freq_table[dst_lv];\n"
     "\t\t\tatomic64_inc(&chaos_soc_ctrl.kgsl_boosts);\n"
     "\t\t\treturn 0;\n"
     "\t\t}\n"
     "\t}\n"
     "\tif ((stats->total_time == 0) ||\n"
     "\t\t(priv->bin.total_time < FLOOR) ||\n"
     "\t\t(unsigned int) priv->bin.busy_time < MIN_BUSY) {\n"
     "\t\treturn 0;\n"
     "\t}\n",
     "chaos-soc kgsl lookahead"),
    ("**/graphics-kernel/governor_msm_adreno_tz.c",
     "\tif (val) {\n"
     "\t\tlevel += val;\n"
     "\t\tlevel = max(level, 0);\n"
     "\t\tlevel = min_t(int, level, devfreq->profile->max_state - 1);\n"
     "\t}\n",
     "\t/* op13 fork: chaos-soc kgsl hold (opt/vendor_fix.py) */\n"
     "\tif (val > 0 && static_branch_unlikely(&__scx_enabled) &&\n"
     "\t    (READ_ONCE(chaos_soc_ctrl.enable_mask) & CHAOS_SOC_EN_KGSL) &&\n"
     "\t    ktime_get_ns() < READ_ONCE(chaos_soc_ctrl.gpu_boost_until_ns)) {\n"
     "\t\tval = 0;\n"
     "\t\tatomic64_inc(&chaos_soc_ctrl.kgsl_boosts);\n"
     "\t}\n"
     "\tif (val) {\n"
     "\t\tlevel += val;\n"
     "\t\tlevel = max(level, 0);\n"
     "\t\tlevel = min_t(int, level, devfreq->profile->max_state - 1);\n"
     "\t}\n",
     "chaos-soc kgsl hold"),
    # 5) sched_assist_locking: chaos 接管时跳过全机 mutex/rwsem 锁耗时写回（WALT 下为单条 NOP）
    ("**/synchronize/sched_assist_locking.c",
     "#include <trace/hooks/sched.h>\n",
     "#include <trace/hooks/sched.h>\n"
     "#include <linux/static_key.h>\n"
     "\n"
     "/* op13 fork: chaos-gate: sched_assist_locking header (opt/vendor_fix.py) */\n"
     "extern struct static_key_false __scx_enabled;\n",
     "chaos-gate: sched_assist_locking header"),
    ("**/synchronize/sched_assist_locking.c",
     "static void update_locking_time(unsigned long time, bool in_cs)\n"
     "{\n"
     "\tstruct oplus_task_struct *ots;\n",
     "static void update_locking_time(unsigned long time, bool in_cs)\n"
     "{\n"
     "\tstruct oplus_task_struct *ots;\n"
     "\n"
     "\t/* op13 fork: chaos-gate: sched_assist_locking time (opt/vendor_fix.py) */\n"
     "\tif (static_branch_unlikely(&__scx_enabled))\n"
     "\t\treturn;\n",
     "chaos-gate: sched_assist_locking time"),
    # 6.18 Rust ashmem 不再是 C struct ashmem_area，跳过两处裸解引用防 Panic
    ("**/mm_osvelte/lowmem-dbg.c",
     "static int iter_ashmem(const void *p, struct file *file, unsigned fd)\n"
     "{\n"
     "\tstruct files_acct *acct = (struct files_acct*)p;\n"
     "\tstruct ashmem_area *asma;\n"
     "\n"
     "\tif (!file || !file->private_data || !is_ashmem_file(file))\n"
     "\t\treturn 0;\n"
     "\n"
     "\tasma = file->private_data;\n"
     "\tif (!asma->size || !asma->file)\n"
     "\t\treturn 0;\n"
     "\n"
     "\tif (acct->show) {\n"
     "\t\tosvelte_info(\"inode: %8ld sz: %8zu name: %s\",\n"
     "\t\t\t     file_inode(asma->file)->i_ino, asma->size / SZ_1K,\n"
     "\t\t\t     asma->name[ASHMEM_NAME_PREFIX_LEN] != '\\0' ?\n"
     "\t\t\t     asma->name + ASHMEM_NAME_PREFIX_LEN : ASHMEM_NAME_DEF);\n"
     "\t\treturn 0;\n"
     "\t}\n"
     "\n"
     "\tacct->sz += asma->size;\n"
     "\treturn 0;\n"
     "}\n",
     "static int iter_ashmem(const void *p, struct file *file, unsigned fd)\n"
     "{\n"
     "\t/* op13 fork: 6.18 Rust ashmem private_data is not C struct ashmem_area (opt/vendor_fix.py) */\n"
     "\treturn 0;\n"
     "}\n",
     "op13 fork: 6.18 Rust ashmem private_data"),
    ("**/mm_osvelte/proc-memstat.c",
     "#ifdef CONFIG_ASHMEM\n"
     "\tif (is_ashmem_file(file)) {\n"
     "\t\tstruct ashmem_area *ashmem_data = file->private_data;\n"
     "\n"
     "\t\tif (ashmem_data->file && ashmem_data->size)\n"
     "\t\t\tms->ashmem += SIZE_TO_PAGES(ashmem_data->size);\n"
     "\t\treturn 0;\n"
     "\t}\n"
     "#endif /* CONFIG_ASHMEM */\n",
     "#ifdef CONFIG_ASHMEM\n"
     "\tif (is_ashmem_file(file)) {\n"
     "\t\t/* op13 fork: 6.18 Rust ashmem private_data is not C struct ashmem_area (opt/vendor_fix.py) */\n"
     "\t\treturn 0;\n"
     "\t}\n"
     "#endif /* CONFIG_ASHMEM */\n",
     "op13 fork: 6.18 Rust ashmem private_data"),
    # chaos 原生所有权门控（WALT 下为单条 NOP）
    ("**/cpufreq_bouncing/cpufreq_bouncing.c",
     "#include <linux/cpufreq_bouncing.h>\n",
     "#include <linux/cpufreq_bouncing.h>\n"
     "#include <linux/static_key.h>\n"
     "#include <trace/hooks/sched.h>\n"
     "\n"
     "/* op13 fork: chaos-gate: cpufreq_bouncing header (opt/vendor_fix.py) */\n"
     "extern struct static_key_false __scx_enabled;\n"
     "static __always_inline bool chaos_scx_owns_all(void)\n"
     "{\n"
     "\treturn static_branch_unlikely(&__scx_enabled);\n"
     "}\n",
     "chaos-gate: cpufreq_bouncing header"),
    ("**/cpufreq_bouncing/cpufreq_bouncing.c",
     "\tif (unlikely(!cb))\n"
     "\t\treturn;\n"
     "\n"
     "\t/* check isolated status */\n",
     "\tif (unlikely(!cb))\n"
     "\t\treturn;\n"
     "\n"
     "\t/* op13 fork: chaos-gate: cpufreq_bouncing cb_update (opt/vendor_fix.py) */\n"
     "\tif (chaos_scx_owns_all()) {\n"
     "\t\tcb->acc = 0;\n"
     "\t\tcb->cur_level = cb->max_level;\n"
     "\t\tcb->last_ts = time;\n"
     "#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 4, 0)\n"
     "\t\tif (freq_qos_check &&\n"
     "\t\t    cb->qos_req.pnode.prio != FREQ_QOS_MAX_DEFAULT_VALUE &&\n"
     "\t\t    likely(cb_qos_wq))\n"
     "\t\t\tqueue_work(cb_qos_wq, &cb->qos_work);\n"
     "#endif\n"
     "\t\treturn;\n"
     "\t}\n"
     "\n"
     "\t/* check isolated status */\n",
     "chaos-gate: cpufreq_bouncing cb_update"),
    ("**/cpufreq_bouncing/cpufreq_bouncing.c",
     "#if IS_ENABLED(CONFIG_OPLUS_FEATURE_CEILING_FREE)\n"
     "\tif (atomic_read(&is_cb_ceiling_free))\n"
     "\t\ttarget = FREQ_QOS_MAX_DEFAULT_VALUE;\n"
     "#endif\n"
     "\n"
     "\tif (freq_qos_update_request(&cb->qos_req, target) < 0)\n",
     "#if IS_ENABLED(CONFIG_OPLUS_FEATURE_CEILING_FREE)\n"
     "\tif (atomic_read(&is_cb_ceiling_free))\n"
     "\t\ttarget = FREQ_QOS_MAX_DEFAULT_VALUE;\n"
     "#endif\n"
     "\t/* op13 fork: chaos-gate: cpufreq_bouncing qos_work (opt/vendor_fix.py) */\n"
     "\tif (chaos_scx_owns_all())\n"
     "\t\ttarget = FREQ_QOS_MAX_DEFAULT_VALUE;\n"
     "\n"
     "\tif (freq_qos_update_request(&cb->qos_req, target) < 0)\n",
     "chaos-gate: cpufreq_bouncing qos_work"),
    ("**/cpufreq_bouncing/cpufreq_bouncing.c",
     "static int __init cb_init(void)\n"
     "{\n"
     "\tint ret = 0;\n"
     "\n"
     "\tinit_complete = false;\n"
     "\tret = cpufreq_register_notifier(&cpufreq_bouncing_register_notifier,\n"
     "\t\t\t\t\tCPUFREQ_POLICY_NOTIFIER);\n"
     "\tif (ret) {\n"
     "\t\tpr_info(\"cpufreq_bouncing register failed!\\n\");\n"
     "\t\treturn -EINVAL;\n"
     "\t}\n"
     "\tpr_info(\"cpufreq bouncing init\\n\");\n"
     "\n"
     "\treturn 0;\n"
     "}\n"
     "\n"
     "static void __exit cb_exit(void)\n"
     "{\n"
     "\tinit_complete = false;\n"
     "\tcpufreq_unregister_notifier(&cpufreq_bouncing_register_notifier,\n"
     "\t\t\t\t\tCPUFREQ_POLICY_NOTIFIER);\n"
     "\tpr_info(\"cpufreq bouncing exit\\n\");\n"
     "}\n",
     "/* op13 fork: chaos-gate: cpufreq_bouncing scx hook (opt/vendor_fix.py) */\n"
     "static void cb_scx_enabled_cb(void *unused, int enabled)\n"
     "{\n"
     "\tint i;\n"
     "\n"
     "\tif (!enabled || !init_complete)\n"
     "\t\treturn;\n"
     "\n"
     "\tfor (i = 0; i < min(NR_CLUS_MAX, cb_pol_idx); ++i) {\n"
     "\t\tstruct cpufreq_bouncing *cb = &cb_stuff[i];\n"
     "\n"
     "\t\tif (!cb->ctl_inited)\n"
     "\t\t\tcontinue;\n"
     "\t\tcb->acc = 0;\n"
     "\t\tcb->cur_level = cb->max_level;\n"
     "#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 4, 0)\n"
     "\t\tif (cb->qos_req.pnode.prio != FREQ_QOS_MAX_DEFAULT_VALUE &&\n"
     "\t\t    likely(cb_qos_wq))\n"
     "\t\t\tqueue_work(cb_qos_wq, &cb->qos_work);\n"
     "#endif\n"
     "\t}\n"
     "}\n"
     "\n"
     "static int __init cb_init(void)\n"
     "{\n"
     "\tint ret = 0;\n"
     "\n"
     "\tinit_complete = false;\n"
     "\tret = cpufreq_register_notifier(&cpufreq_bouncing_register_notifier,\n"
     "\t\t\t\t\tCPUFREQ_POLICY_NOTIFIER);\n"
     "\tif (ret) {\n"
     "\t\tpr_info(\"cpufreq_bouncing register failed!\\n\");\n"
     "\t\treturn -EINVAL;\n"
     "\t}\n"
     "\tregister_trace_android_vh_scx_enabled(cb_scx_enabled_cb, NULL);\n"
     "\tpr_info(\"cpufreq bouncing init\\n\");\n"
     "\n"
     "\treturn 0;\n"
     "}\n"
     "\n"
     "static void __exit cb_exit(void)\n"
     "{\n"
     "\tinit_complete = false;\n"
     "\tunregister_trace_android_vh_scx_enabled(cb_scx_enabled_cb, NULL);\n"
     "\tcpufreq_unregister_notifier(&cpufreq_bouncing_register_notifier,\n"
     "\t\t\t\t\tCPUFREQ_POLICY_NOTIFIER);\n"
     "\tpr_info(\"cpufreq bouncing exit\\n\");\n"
     "}\n",
     "chaos-gate: cpufreq_bouncing scx hook"),
    # 2) frame_boost/frame_group.c: 保留 policy_util / preferred_cluster 语义更新，跳过所有调频执行器
    ("**/frame_boost/frame_group.c",
     "\tint sf_freq_gpu = 0, sf_freq_nongpu = 0, sf_migr_gpu = 0, sf_migr_nongpu = 0;\n"
     "\n"
     "\tif (!__frame_boost_enabled())\n"
     "\t\treturn false;\n"
     "\n"
     "#if IS_ENABLED(CONFIG_OPLUS_FEATURE_SCHED_CFBT)\n",
     "\tint sf_freq_gpu = 0, sf_freq_nongpu = 0, sf_migr_gpu = 0, sf_migr_nongpu = 0;\n"
     "\n"
     "\tif (!__frame_boost_enabled())\n"
     "\t\treturn false;\n"
     "\t/* op13 fork: chaos-gate: frame_group policy_util (opt/vendor_fix.py) */\n"
     "\tif (scx_enabled())\n"
     "\t\treturn false;\n"
     "\n"
     "#if IS_ENABLED(CONFIG_OPLUS_FEATURE_SCHED_CFBT)\n",
     "chaos-gate: frame_group policy_util"),
    ("**/frame_boost/frame_group.c",
     "\trcu_read_lock();\n"
     "\tif (need_update_prev_freq) {\n"
     "\t\trq = cpu_rq(prev_cpu);\n"
     "\t\tif (fbg_hook.update_freq)\n"
     "\t\t\tfbg_hook.update_freq(rq, SCHED_CPUFREQ_DEF_FRAMEBOOST);\n"
     "\t\telse\n"
     "\t\t\tcpufreq_update_util_wrap(rq, SCHED_CPUFREQ_DEF_FRAMEBOOST);\n"
     "\t}\n"
     "\n"
     "\tif (need_update_next_freq) {\n"
     "\t\trq = cpu_rq(next_cpu);\n"
     "\t\tif (fbg_hook.update_freq)\n"
     "\t\t\tfbg_hook.update_freq(rq, SCHED_CPUFREQ_DEF_FRAMEBOOST);\n"
     "\t\telse\n"
     "\t\t\tcpufreq_update_util_wrap(rq, SCHED_CPUFREQ_DEF_FRAMEBOOST);\n"
     "\t}\n"
     "\trcu_read_unlock();\n",
     "\t/* op13 fork: chaos-gate: frame_group def_update (opt/vendor_fix.py) */\n"
     "\tif (!scx_enabled()) {\n"
     "\t\trcu_read_lock();\n"
     "\t\tif (need_update_prev_freq) {\n"
     "\t\t\trq = cpu_rq(prev_cpu);\n"
     "\t\t\tif (fbg_hook.update_freq)\n"
     "\t\t\t\tfbg_hook.update_freq(rq, SCHED_CPUFREQ_DEF_FRAMEBOOST);\n"
     "\t\t\telse\n"
     "\t\t\t\tcpufreq_update_util_wrap(rq, SCHED_CPUFREQ_DEF_FRAMEBOOST);\n"
     "\t\t}\n"
     "\n"
     "\t\tif (need_update_next_freq) {\n"
     "\t\t\trq = cpu_rq(next_cpu);\n"
     "\t\t\tif (fbg_hook.update_freq)\n"
     "\t\t\t\tfbg_hook.update_freq(rq, SCHED_CPUFREQ_DEF_FRAMEBOOST);\n"
     "\t\t\telse\n"
     "\t\t\t\tcpufreq_update_util_wrap(rq, SCHED_CPUFREQ_DEF_FRAMEBOOST);\n"
     "\t\t}\n"
     "\t\trcu_read_unlock();\n"
     "\t}\n",
     "chaos-gate: frame_group def_update"),
    ("**/frame_boost/frame_group.c",
     "\tif (need_update) {\n"
     "\t\trq = task_rq(tsk);\n"
     "\t\tif (fbg_hook.update_freq)\n"
     "\t\t\tfbg_hook.update_freq(rq, SCHED_CPUFREQ_SF_FRAMEBOOST);\n"
     "\t\telse\n"
     "\t\t\tcpufreq_update_util_wrap(rq, SCHED_CPUFREQ_SF_FRAMEBOOST);\n"
     "\t}\n",
     "\t/* op13 fork: chaos-gate: frame_group sf_update (opt/vendor_fix.py) */\n"
     "\tif (need_update && !scx_enabled()) {\n"
     "\t\trq = task_rq(tsk);\n"
     "\t\tif (fbg_hook.update_freq)\n"
     "\t\t\tfbg_hook.update_freq(rq, SCHED_CPUFREQ_SF_FRAMEBOOST);\n"
     "\t\telse\n"
     "\t\t\tcpufreq_update_util_wrap(rq, SCHED_CPUFREQ_SF_FRAMEBOOST);\n"
     "\t}\n",
     "chaos-gate: frame_group sf_update"),
    ("**/frame_boost/frame_group.c",
     "\traw_spin_unlock_irqrestore(&grp->lock, flags);\n"
     "\n"
     "\trq = task_rq(tsk);\n"
     "\tif (fbg_hook.update_freq)\n"
     "\t\tfbg_hook.update_freq(rq, SCHED_CPUFREQ_IMS_FRAMEBOOST);\n"
     "\telse\n"
     "\t\tcpufreq_update_util_wrap(rq, SCHED_CPUFREQ_IMS_FRAMEBOOST);\n",
     "\traw_spin_unlock_irqrestore(&grp->lock, flags);\n"
     "\n"
     "\t/* op13 fork: chaos-gate: frame_group input_update (opt/vendor_fix.py) */\n"
     "\tif (scx_enabled())\n"
     "\t\treturn;\n"
     "\n"
     "\trq = task_rq(tsk);\n"
     "\tif (fbg_hook.update_freq)\n"
     "\t\tfbg_hook.update_freq(rq, SCHED_CPUFREQ_IMS_FRAMEBOOST);\n"
     "\telse\n"
     "\t\tcpufreq_update_util_wrap(rq, SCHED_CPUFREQ_IMS_FRAMEBOOST);\n",
     "chaos-gate: frame_group input_update"),
    ("**/frame_boost/frame_group.c",
     "\tif (unlikely(fbg_hook.update_freq == NULL))\n"
     "\t\treturn;\n"
     "\n"
     "\tif (fbg_is_ed_task(next, fbg_wall_clock)) {\n",
     "\tif (unlikely(fbg_hook.update_freq == NULL))\n"
     "\t\treturn;\n"
     "\t/* op13 fork: chaos-gate: frame_group ed_hook (opt/vendor_fix.py) */\n"
     "\tif (scx_enabled())\n"
     "\t\treturn;\n"
     "\n"
     "\tif (fbg_is_ed_task(next, fbg_wall_clock)) {\n",
     "chaos-gate: frame_group ed_hook"),
    # 3) frame_boost/cfbt_boost.c: 静默 CFBT 调频通知与选核
    ("**/frame_boost/cfbt_boost.c",
     "inline void notify_update_freq(void)\n"
     "{\n"
     "\tstruct oplus_sched_cluster *cluster;\n"
     "\tint cpu;\n"
     "\tstruct rq *rq = NULL;\n"
     "\n"
     "\trcu_read_lock();\n",
     "inline void notify_update_freq(void)\n"
     "{\n"
     "\tstruct oplus_sched_cluster *cluster;\n"
     "\tint cpu;\n"
     "\tstruct rq *rq = NULL;\n"
     "\n"
     "\t/* op13 fork: chaos-gate: cfbt notify_update_freq (opt/vendor_fix.py) */\n"
     "\tif (scx_enabled())\n"
     "\t\treturn;\n"
     "\n"
     "\trcu_read_lock();\n",
     "chaos-gate: cfbt notify_update_freq"),
    ("**/frame_boost/cfbt_boost.c",
     "bool cfbt_select_task_rq(struct task_struct *p, int *target_cpu)\n"
     "{\n"
     "\tstruct oplus_task_struct *ots;\n"
     "\tint orig_cls_id = -1;\n"
     "\tint cpu;\n"
     "\tstruct oplus_sched_cluster *cluster;\n"
     "\tstruct rq *rq;\n"
     "\n"
     "\tif (!is_cfbt_enabled())\n",
     "bool cfbt_select_task_rq(struct task_struct *p, int *target_cpu)\n"
     "{\n"
     "\tstruct oplus_task_struct *ots;\n"
     "\tint orig_cls_id = -1;\n"
     "\tint cpu;\n"
     "\tstruct oplus_sched_cluster *cluster;\n"
     "\tstruct rq *rq;\n"
     "\n"
     "\t/* op13 fork: chaos-gate: cfbt select_task_rq (opt/vendor_fix.py) */\n"
     "\tif (scx_enabled())\n"
     "\t\treturn false;\n"
     "\n"
     "\tif (!is_cfbt_enabled())\n",
     "chaos-gate: cfbt select_task_rq"),
    # 4) sched_assist/sa_balance.c: chaos 全权接管时跳过 Oplus tick/newidle 均衡
    ("**/sched_assist/sa_balance.c",
     "bool __oplus_tick_balance(void *data, struct rq *rq)\n"
     "{\n"
     "\tif (unlikely(!lb_enable))\n"
     "\t\treturn false;\n",
     "bool __oplus_tick_balance(void *data, struct rq *rq)\n"
     "{\n"
     "\tif (unlikely(!lb_enable))\n"
     "\t\treturn false;\n"
     "\t/* op13 fork: chaos-gate: sa_balance tick (opt/vendor_fix.py) */\n"
     "\tif (scx_enabled())\n"
     "\t\treturn true;\n",
     "chaos-gate: sa_balance tick"),
    ("**/sched_assist/sa_balance.c",
     "\tif (unlikely(!lb_enable))\n"
     "\t\treturn false;\n"
     "\t/*\n"
     "\t * Do not pull tasks towards unavailable cpus.\n",
     "\tif (unlikely(!lb_enable))\n"
     "\t\treturn false;\n"
     "\t/* op13 fork: chaos-gate: sa_balance newidle (opt/vendor_fix.py) */\n"
     "\tif (scx_enabled())\n"
     "\t\treturn true;\n"
     "\t/*\n"
     "\t * Do not pull tasks towards unavailable cpus.\n",
     "chaos-gate: sa_balance newidle"),
    # 5) sched_assist/sa_fair.c: chaos 全权接管时跳过 UX 选核插队 / 抢占干预 / 迁移否决
    ("**/sched_assist/sa_fair.c",
     "\tif (unlikely(!global_sched_assist_enabled))\n"
     "\t\treturn;\n"
     "\n"
     "\tspin_lock_irqsave(orq->ux_list_lock, irqflag);\n",
     "\tif (unlikely(!global_sched_assist_enabled))\n"
     "\t\treturn;\n"
     "\t/* op13 fork: chaos-gate: sa_fair replace_next (opt/vendor_fix.py) */\n"
     "\tif (scx_enabled())\n"
     "\t\treturn;\n"
     "\n"
     "\tspin_lock_irqsave(orq->ux_list_lock, irqflag);\n",
     "chaos-gate: sa_fair replace_next"),
    ("**/sched_assist/sa_fair.c",
     "\t/* this cpu is running in this function, no rcu primitives needed*/\n"
     "\tcurr = rq->curr;\n",
     "\t/* op13 fork: chaos-gate: sa_fair check_preempt (opt/vendor_fix.py) */\n"
     "\tif (scx_enabled())\n"
     "\t\treturn;\n"
     "\n"
     "\t/* this cpu is running in this function, no rcu primitives needed*/\n"
     "\tcurr = rq->curr;\n",
     "chaos-gate: sa_fair check_preempt"),
    ("**/sched_assist/sa_fair.c",
     "void android_rvh_can_migrate_task_handler(void *unused, struct task_struct *p, int dst_cpu, int *can_migrate)\n"
     "{\n"
     "\tif (should_ux_task_skip_cpu(p, dst_cpu))\n",
     "void android_rvh_can_migrate_task_handler(void *unused, struct task_struct *p, int dst_cpu, int *can_migrate)\n"
     "{\n"
     "\t/* op13 fork: chaos-gate: sa_fair can_migrate (opt/vendor_fix.py) */\n"
     "\tif (scx_enabled())\n"
     "\t\treturn;\n"
     "\n"
     "\tif (should_ux_task_skip_cpu(p, dst_cpu))\n",
     "chaos-gate: sa_fair can_migrate"),
    # chaos 语义传感器桥接（配合 0026-sched-ext-chaos-sensor-bridge.patch）
    ("**/sched_assist/sched_assist.c",
     "#include \"sa_common.h\"\n",
     "#include \"sa_common.h\"\n"
     "\n"
     "/* op13 fork: chaos-sensor: sched_assist task hint (opt/vendor_fix.py) */\n"
     "extern u64 (*chaos_vendor_task_hint_fn)(const struct task_struct *p);\n"
     "static u64 chaos_sa_task_hint(const struct task_struct *p)\n"
     "{\n"
     "\tstruct oplus_task_struct *ots;\n"
     "\tu32 ux, im;\n"
     "\tu8 fbg_st, fbg_dp;\n"
     "\n"
     "\tif (unlikely(!p))\n"
     "\t\treturn 0;\n"
     "\tots = get_oplus_task_struct((struct task_struct *)p);\n"
     "\tif (IS_ERR_OR_NULL(ots))\n"
     "\t\treturn 0;\n"
     "\tux = (u32)get_ots_ux_state(ots);\n"
     "\tim = (u32)(READ_ONCE(ots->im_flag) & 0xffffUL);\n"
     "\tfbg_st = (u8)(READ_ONCE(ots->fbg_state) & 0xff);\n"
     "\tfbg_dp = (u8)(READ_ONCE(ots->fbg_depth) & 0xff);\n"
     "\treturn (u64)ux | ((u64)im << 32) | ((u64)fbg_st << 48) | ((u64)fbg_dp << 56);\n"
     "}\n",
     "chaos-sensor: sched_assist task hint"),
    ("**/sched_assist/sched_assist.c",
     "\tux_debug(\"sched assist init succeed!\\n\");\n"
     "\treturn 0;\n",
     "\t/* op13 fork: chaos-sensor: sched_assist register (opt/vendor_fix.py) */\n"
     "\tWRITE_ONCE(chaos_vendor_task_hint_fn, chaos_sa_task_hint);\n"
     "\tux_debug(\"sched assist init succeed!\\n\");\n"
     "\treturn 0;\n",
     "chaos-sensor: sched_assist register"),
    # 7) frame_group.c: 注册无锁 frame/cluster 语义只读回调（policy_util / active / preferred / zone）
    ("**/frame_boost/frame_group.c",
     "int frame_group_init(void)\n",
     "/* op13 fork: chaos-sensor: frame_group hint (opt/vendor_fix.py) */\n"
     "extern u64 (*chaos_vendor_frame_hint_fn)(u32 cluster_id);\n"
     "static u64 chaos_fbg_frame_hint(u32 cluster_id)\n"
     "{\n"
     "\tu64 max_putil = 0;\n"
     "\tu32 active_mask = 0, pref_mask = 0, zone = 0;\n"
     "\tint i;\n"
     "\n"
     "\tfor (i = DEFAULT_FRAME_GROUP_ID; i < MAX_NUM_FBG_ID; i++) {\n"
     "\t\tstruct frame_group *grp = READ_ONCE(frame_boost_groups[i]);\n"
     "\t\tstruct oplus_sched_cluster *pc;\n"
     "\t\tu64 putil;\n"
     "\n"
     "\t\tif (!grp || list_empty_careful(&grp->tasks))\n"
     "\t\t\tcontinue;\n"
     "\t\tactive_mask |= (1U << i);\n"
     "\t\tzone |= (READ_ONCE(grp->frame_zone) & 0xffU);\n"
     "\t\tpc = READ_ONCE(grp->preferred_cluster);\n"
     "\t\tif (cluster_id == U32_MAX || (pc && (u32)READ_ONCE(pc->id) == cluster_id)) {\n"
     "\t\t\tpref_mask |= (1U << i);\n"
     "\t\t\tputil = (u64)atomic64_read(&grp->policy_util);\n"
     "\t\t\tif (putil > max_putil)\n"
     "\t\t\t\tmax_putil = putil;\n"
     "\t\t}\n"
     "\t}\n"
     "\tif (max_putil > 0xffffULL)\n"
     "\t\tmax_putil = 0xffffULL;\n"
     "\treturn max_putil | ((u64)(active_mask & 0xffffU) << 16) |\n"
     "\t       ((u64)(pref_mask & 0xffffU) << 32) | ((u64)(zone & 0xffffU) << 48);\n"
     "}\n"
     "\n"
     "int frame_group_init(void)\n",
     "chaos-sensor: frame_group hint"),
    ("**/frame_boost/frame_group.c",
     "\tif (!build_clusters()) {\n"
     "\t\tret = -1;\n"
     "\t\tofb_err(\"failed to build sched cluster\\n\");\n"
     "\t\tgoto out;\n"
     "\t}\n",
     "\tif (!build_clusters()) {\n"
     "\t\tret = -1;\n"
     "\t\tofb_err(\"failed to build sched cluster\\n\");\n"
     "\t\tgoto out;\n"
     "\t}\n"
     "\t/* op13 fork: chaos-sensor: frame_group register (opt/vendor_fix.py) */\n"
     "\tWRITE_ONCE(chaos_vendor_frame_hint_fn, chaos_fbg_frame_hint);\n",
     "chaos-sensor: frame_group register"),
    # 8) 上游实机修复：热点切信道 panic / IPA GSI 超时防 BUG / 非原装线 100W 充电 / smcinvoke 日志降噪
    ("**/hdd/inc/wlan_hdd_main.h",
     "#else\nstatic inline void hdd_wiphy_lock(struct wiphy *wiphy, struct wireless_dev *dev_ptr)\n"
     "{\n\twiphy_lock(wiphy);\n}\n\n"
     "static inline void hdd_wiphy_unlock(struct wiphy *wiphy, struct wireless_dev *dev_ptr)\n"
     "{\n\twiphy_unlock(wiphy);\n}\n#endif",
     "#else\nstatic inline void hdd_wiphy_lock(struct wiphy *wiphy, struct wireless_dev *dev_ptr)\n"
     "{\n\tif (!wiphy && dev_ptr)\t/* op13: wdev->wiphy fallback (opt/vendor_fix.py) */\n"
     "\t\twiphy = dev_ptr->wiphy;\n\tif (wiphy)\n\t\twiphy_lock(wiphy);\n}\n\n"
     "static inline void hdd_wiphy_unlock(struct wiphy *wiphy, struct wireless_dev *dev_ptr)\n"
     "{\n\tif (!wiphy && dev_ptr)\n\t\twiphy = dev_ptr->wiphy;\n\tif (wiphy)\n\t\twiphy_unlock(wiphy);\n}\n#endif",
     "wdev->wiphy fallback"),
    ("**/gsi/gsi.c",
     "\t\tgsi_dump_ch_info(chan_hdl);\n\t\tGSI_ASSERT();\n\t}\n\n\tGSIDBG(\"GSI Channel=%lu Start success\\n\", chan_hdl);\n",
     "\t\tgsi_dump_ch_info(chan_hdl);\n"
     "\t\tmutex_unlock(&gsi_ctx->mlock);\t/* op13: error instead of BUG (opt/vendor_fix.py) */\n"
     "\t\treturn -GSI_STATUS_ERROR;\n\t}\n\n\tGSIDBG(\"GSI Channel=%lu Start success\\n\", chan_hdl);\n",
     "error instead of BUG"),
    ("**/v2/charger_ic/oplus_hal_adsp.c",
     "#define MODEL_DEBUG_BOARD\t\"Debug_Board\"\nstatic void handle_message(struct battery_chg_dev *bcdev, void *data,\n",
     "#define MODEL_DEBUG_BOARD\t\"Debug_Board\"\n"
     "/* op13: remap ADSP 6.6 APPLE_BRICK_ID(9) -> 6.18 (opt/vendor_fix.py) */\n"
     "#define OP13_FW_USB_TYPE_APPLE_BRICK_ID\t9\n"
     "static inline u32 op13_fw_usb_type(u32 v)\n"
     "{\n\treturn v == OP13_FW_USB_TYPE_APPLE_BRICK_ID ? POWER_SUPPLY_USB_TYPE_APPLE_BRICK_ID : v;\n}\n\n"
     "static void handle_message(struct battery_chg_dev *bcdev, void *data,\n",
     "op13_fw_usb_type"),
    ("**/v2/charger_ic/oplus_hal_adsp.c",
     "\tcase BC_USB_STATUS_GET:\n\t\tpst = &bcdev->psy_list[PSY_TYPE_USB];\n"
     "\t\tif (validate_message(bcdev, resp_msg, len) &&\n\t\t    resp_msg->property_id < pst->prop_count) {\n"
     "\t\t\tpst->prop[resp_msg->property_id] = resp_msg->value;\n",
     "\tcase BC_USB_STATUS_GET:\n\t\tpst = &bcdev->psy_list[PSY_TYPE_USB];\n"
     "\t\tif (validate_message(bcdev, resp_msg, len) &&\n\t\t    resp_msg->property_id < pst->prop_count) {\n"
     "\t\t\tpst->prop[resp_msg->property_id] = resp_msg->property_id == USB_ADAP_TYPE ?\n"
     "\t\t\t\top13_fw_usb_type(resp_msg->value) : resp_msg->value;\t/* op13 */\n",
     "resp_msg->property_id == USB_ADAP_TYPE"),
    ("**/v2/charger_ic/oplus_hal_adsp.c",
     "\tcase OPLUS_OPCODE_GET_REQ:\n\t\tpst = &bcdev->oplus_psy;\n"
     "\t\tif (validate_message(bcdev, resp_msg, len) &&\n\t\t    resp_msg->property_id < pst->prop_count) {\n"
     "\t\t\tpst->prop[resp_msg->property_id] = resp_msg->value;\n",
     "\tcase OPLUS_OPCODE_GET_REQ:\n\t\tpst = &bcdev->oplus_psy;\n"
     "\t\tif (validate_message(bcdev, resp_msg, len) &&\n\t\t    resp_msg->property_id < pst->prop_count) {\n"
     "\t\t\tpst->prop[resp_msg->property_id] = resp_msg->property_id == OPLUS_USB_TYPE ?\n"
     "\t\t\t\top13_fw_usb_type(resp_msg->value) : resp_msg->value;\t/* op13 */\n",
     "resp_msg->property_id == OPLUS_USB_TYPE"),
    ("**/smcinvoke/compat/smcinvoke.c",
     "pr_err(\"%s: invalid scenario\\n\", __func__);",
     "pr_debug(\"%s: invalid scenario\\n\", __func__);",
     "pr_debug(\"%s: invalid scenario\\n\", __func__);"),
    # 6.18.70 socinfo.h dropped SOCINFO_FC_UNKNOWN; its value is 0
    ('**/graphics-kernel/adreno.c', '\tfeature_code = max_t(int, socinfo_get_feature_code(), SOCINFO_FC_UNKNOWN);\n', '\tfeature_code = max_t(int, socinfo_get_feature_code(), 0);\t/* op13: SOCINFO_FC_UNKNOWN missing in 6.18.70 socinfo.h */\n', 'SOCINFO_FC_UNKNOWN missing in 6.18.70 socinfo.h'),
    # msm_adreno_tz_set_dcvs_boost has no implementation in any 6.18.70 tree; use the existing no-op fallback
    ('**/graphics-kernel/adreno_sysfs.c', '#include "kgsl_sysfs.h"\n', '#include "kgsl_sysfs.h"\n\n/* op13: the graphics tree calls this newer devfreq helper, but neither its\n * local msm_adreno_devfreq.h nor the 6.18 header defines it.  Match the\n * non-CONFIG_DEVFREQ_GOV_QCOM_ADRENO_TZ fallback (success, no-op) so the\n * dcvs_boost sysfs toggle remains writable without an unresolved symbol. */\nstatic inline int msm_adreno_tz_set_dcvs_boost(struct devfreq *devfreq, bool val)\n{\n\treturn 0;\n}\n', 'dcvs_boost sysfs toggle remains writable'),
    # kgsl.c: declare exported mm_get_unmapped_area
    ('**/graphics-kernel/kgsl.c', '#include <linux/mm_types.h>\n', '#include <linux/mm_types.h>\n#include <linux/sched/mm.h>\t/* op13: mm_get_unmapped_area used below */\n', 'op13: mm_get_unmapped_area used below'),
    # kgsl.c: mm_struct::get_unmapped_area was removed; call exported helper #1
    ('**/graphics-kernel/kgsl.c', '\tret = current->mm->get_unmapped_area(file, addr, len, 0,\n', '\tret = mm_get_unmapped_area(current->mm, file, addr, len, 0,\t/* op13: get_unmapped_area#1 */\n', 'op13: get_unmapped_area#1'),
    # kgsl.c: mm_struct::get_unmapped_area was removed; call exported helper #2
    ('**/graphics-kernel/kgsl.c', '\t\tval = current->mm->get_unmapped_area(file, addr, len, 0, flags);\n', '\t\tval = mm_get_unmapped_area(current->mm, file, addr, len, 0, flags);\t/* op13: get_unmapped_area#2 */\n', 'op13: get_unmapped_area#2'),
    # kgsl_gmu_core.c: include iommu.h
    ('**/graphics-kernel/kgsl_gmu_core.c', '#include <linux/platform_device.h>\n', '#include <linux/platform_device.h>\n#include <linux/iommu.h>\t/* op13: iommu_paging_domain_alloc */\n', 'op13: iommu_paging_domain_alloc'),
    # kgsl_gmu_core.c: iommu_domain_alloc(platform_bus_type) was removed; use device-based paging allocator
    ('**/graphics-kernel/kgsl_gmu_core.c', '\tdevice->gmu_core.domain = iommu_domain_alloc(&platform_bus_type);\n', '\tdevice->gmu_core.domain = iommu_paging_domain_alloc(gmu_pdev_dev);\t/* op13: iommu_paging_domain_alloc */\n', 'gmu_core.domain = iommu_paging_domain_alloc'),
    # kgsl_iommu.c: include iommu.h
    ('**/graphics-kernel/kgsl_iommu.c', '#include <linux/platform_device.h>\n', '#include <linux/platform_device.h>\n#include <linux/iommu.h>\t/* op13: iommu_paging_domain_alloc */\n', 'op13: iommu_paging_domain_alloc'),
    # kgsl_iommu.c: iommu_domain_alloc(platform_bus_type) was removed (name context)
    ('**/graphics-kernel/kgsl_iommu.c', '\tcontext->name = name;\n\tcontext->kgsldev = device;\n\tcontext->pdev = pdev;\n\tratelimit_default_init(&context->ratelimit);\n\n\t/* Set the adreno_smmu priv data for the device */\n\tdev_set_drvdata(&pdev->dev, &context->adreno_smmu);\n\n\t/* Create a new context */\n\tcontext->domain = iommu_domain_alloc(&platform_bus_type);\n', '\tcontext->name = name;\n\tcontext->kgsldev = device;\n\tcontext->pdev = pdev;\n\tratelimit_default_init(&context->ratelimit);\n\n\t/* Set the adreno_smmu priv data for the device */\n\tdev_set_drvdata(&pdev->dev, &context->adreno_smmu);\n\n\t/* Create a new context */\n\tcontext->domain = iommu_paging_domain_alloc(&pdev->dev);\t/* op13: iommu_paging_domain_alloc #1 */\n', 'op13: iommu_paging_domain_alloc #1'),
    # kgsl_iommu.c: iommu_domain_alloc(platform_bus_type) was removed (gfx3d_secure context)
    ('**/graphics-kernel/kgsl_iommu.c', '\tcontext->name = "gfx3d_secure";\n\tcontext->kgsldev = device;\n\tcontext->pdev = pdev;\n\tratelimit_default_init(&context->ratelimit);\n\n\tcontext->domain = iommu_domain_alloc(&platform_bus_type);\n', '\tcontext->name = "gfx3d_secure";\n\tcontext->kgsldev = device;\n\tcontext->pdev = pdev;\n\tratelimit_default_init(&context->ratelimit);\n\n\tcontext->domain = iommu_paging_domain_alloc(&pdev->dev);\t/* op13: iommu_paging_domain_alloc #2 */\n', 'op13: iommu_paging_domain_alloc #2'),
    # kgsl_sharedmem.c: vmap/vunmap/VM_IOREMAP need vmalloc.h
    ('**/graphics-kernel/kgsl_sharedmem.c', '#include <linux/highmem.h>\n', '#include <linux/highmem.h>\n#include <linux/vmalloc.h>\t/* op13: vmap/vunmap/VM_IOREMAP (6.18) */\n', 'op13: vmap/vunmap/VM_IOREMAP (6.18)'),
    # kgsl_timeline.c: 6.18 dma_fence_ops has no use_64bit_seqno
    ('**/graphics-kernel/kgsl_timeline.c', '\t.use_64bit_seqno = true,\n', '\t/* op13: use_64bit_seqno was removed from dma_fence_ops */\n', 'use_64bit_seqno was removed from dma_fence_ops'),
    # kgsl_timeline.c: provide the kgsl_timeline_fence_value_str() declared in its header
    ('**/graphics-kernel/kgsl_timeline.c', 'static void timeline_get_value_str(struct dma_fence *fence,\n', 'void kgsl_timeline_fence_value_str(struct dma_fence *fence,\n', 'void kgsl_timeline_fence_value_str(struct dma_fence *fence,'),
    # adreno_gen7_coresight.c: match const void *data callback argument
    ('**/graphics-kernel/adreno_gen7_coresight.c', '\tchar *child_name = data;\n', '\tconst char *child_name = data;\t/* op13: data is const void * */\n', 'op13: data is const void *'),
    # adreno_gen8_coresight.c: match const void *data callback argument
    ('**/graphics-kernel/adreno_gen8_coresight.c', '\tchar *child_name = data;\n', '\tconst char *child_name = data;\t/* op13: data is const void * */\n', 'op13: data is const void *'),
    # kgsl_pwrscale.h: use kernel header; governor is a separate module
    ('**/graphics-kernel/kgsl_pwrscale.h', '#if IS_ENABLED(CONFIG_DEVFREQ_GOV_QCOM_ADRENO_TZ)\n#include <linux/soc/qcom/msm_adreno_devfreq.h>\n', '#if 1\t/* op13: external governor .ko; kernel-provided header path */\n#include <linux/soc/qcom/msm_adreno_devfreq.h>\n', 'op13: external governor .ko; kernel-provided header path'),
    # kgsl_pwrscale.h: use inline tz init/exit stubs
    ('**/graphics-kernel/kgsl_pwrscale.h', '#if IS_ENABLED(CONFIG_DEVFREQ_GOV_QCOM_ADRENO_TZ)\nstatic inline int msm_adreno_tz_init(void)\n', '#if 1\t/* op13: external governor .ko; inline init/exit, not exported */\nstatic inline int msm_adreno_tz_init(void)\n', 'op13: external governor .ko; inline init/exit, not exported'),
    # kgsl_pwrscale.h: use inline gpubw init/exit stubs
    ('**/graphics-kernel/kgsl_pwrscale.h', '#if IS_ENABLED(CONFIG_DEVFREQ_GOV_QCOM_GPUBW_MON)\nstatic inline int devfreq_gpubw_init(void)\n', '#if 1\t/* op13: external gpubw_mon.ko; inline init/exit, not exported */\nstatic inline int devfreq_gpubw_init(void)\n', 'op13: external gpubw_mon.ko; inline init/exit, not exported'),
    # msm8750 dcvs.c: 6.18 needs of_platform.h for of_platform_populate
    ('**/msm8750/drivers/soc/qcom/dcvs/dcvs.c', '#include <linux/of_address.h>\n', '#include <linux/of_address.h>\n#include <linux/of_platform.h>\t/* op13: of_platform_populate (6.18) */\n', 'op13: of_platform_populate (6.18)'),
    # msm8750 memlat.c: 6.18 needs of_platform.h for of_platform_populate
    ('**/msm8750/drivers/soc/qcom/dcvs/memlat.c', '#include <linux/of_address.h>\n', '#include <linux/of_address.h>\n#include <linux/of_platform.h>\t/* op13: of_platform_populate (6.18) */\n', 'op13: of_platform_populate (6.18)'),
]

RL_MARK = "/* op13 fork: rate-limited (opt/vendor_fix.py) */"
RL_COND = ("({ static struct ratelimit_state op13_rs = RATELIMIT_STATE_INIT_FLAGS(op13_rs, 60 * HZ, 3, "
           "RATELIMIT_MSG_ON_RELEASE); __ratelimit(&op13_rs); })")
RL_WRAP = []


def stmt_end(t, i):
    """index just past the ';' that ends the call statement starting at t[i] (parentheses and literals aware)"""
    j = t.index("(", i)
    depth, k = 0, j
    while k < len(t):
        c = t[k]
        if c in "\"'":
            q, k = c, k + 1
            while t[k] != q:
                k += 2 if t[k] == "\\" else 1
        elif c == "(":
            depth += 1
        elif c == ")":
            depth -= 1
            if depth == 0:
                break
        k += 1
    k += 1
    while t[k] in " \t":
        k += 1
    if t[k] != ";":
        sys.exit(f"vendor_fix: call at offset {i} is not a statement")
    return k + 1


def files(pattern):
    if pattern.startswith("**/"):
        # by the end of the full path, the tree's own directory included: build_extra's copy of
        # touchpanel/synaptics_hbp is <W>/synaptics_hbp, whose files sit right in the tree passed
        tail = "/" + pattern[3:]
        paths = sorted(pathlib.Path(dp, fn) for dp, _dn, fns in os.walk(T) for fn in fns
                       if os.path.join(dp, fn).endswith(tail))
        paths = [p for p in paths if p.is_file() and not p.is_symlink()]
    else:
        paths = sorted(p for p in pathlib.Path(T).glob(pattern) if p.is_file() and not p.is_symlink())
    if not paths and not IF_PRESENT:
        sys.exit(f"vendor_fix: no {pattern} in {T}")
    return paths


n = 0
for pattern, call in RL_WRAP:
    if ONLY and ONLY not in pattern:
        continue
    for p in files(pattern):
        rel = p.relative_to(T)
        t = p.read_text(encoding="utf-8", errors="surrogateescape")
        if f"{RL_MARK} {call}" in t:
            continue
        if t.count(call) != 1:
            sys.exit(f"vendor_fix: {rel}: call found {t.count(call)} times: {call[:70]!r}")
        i = t.index(call)
        e = stmt_end(t, i)
        # the marker sits right before the call: "<RL_MARK> <call>" is how a patched file is recognised
        t = t[:i] + f"{{ if ({RL_COND}) {RL_MARK} " + t[i:e] + " }" + t[e:]
        with open(p, "w", encoding="utf-8", errors="surrogateescape", newline="") as f:
            f.write(t)
        print(f"vendor_fix: {rel}: rate-limited {call[:40]}")
        n += 1

for pattern, old, new, done in FIXES:
    if ONLY and ONLY not in pattern:
        continue
    paths = files(pattern)
    if not paths:
        continue
    for p in paths:
        rel = p.relative_to(T)
        t = p.read_text(encoding="utf-8", errors="surrogateescape")
        if done in t:
            continue
        if t.count(old) != 1:
            sys.exit(f"vendor_fix: {rel}: anchor found {t.count(old)} times: {old.strip()[:70]!r}")
        with open(p, "w", encoding="utf-8", errors="surrogateescape", newline="") as f:
            f.write(t.replace(old, new, 1))
        print(f"vendor_fix: {rel}")
        n += 1
print(f"vendor_fix: {n} fixes applied to {T}")
