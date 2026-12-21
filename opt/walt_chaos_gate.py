#!/usr/bin/env python3
"""opt/walt_chaos_gate.py [--penalty] <dir> —— sched-walt / sched-penalty 原生 chaos 所有权门控（幂等）。

由 opt/apply_inject.py 注入 scripts/build_walt.sh：
- 默认模式（$W/walt，在 scripts/walt_fix.py 之后调用）：
  统一采用 scx_enabled() 覆盖 enabling+all / enabled / disabling 全过渡窗口：
  1) input-boost.c: do_input_boost() 取消待处理 boost 并清 sched_boost_active 后直接返回；
     inputboost_input_event() 在 scx_enabled() 时直接返回。
  2) walt_lb.c: walt_lb_tick() 与 walt_newidle_balance() 在 scx_enabled() 时直接返回。
  3) walt.c: walt_do_sched_yield() 与 walt_update_task_ravg() 在 scx_enabled() 时直接返回（根治 walt.c:2968 卸载竞态）。
  4) core_ctl.c: sbt_ctl_check() 在 scx_enabled() 时退出 pause。
- --penalty 模式（$P，在 scripts/vendor_fix618.py 之后调用）：
  1) penalty.c: 声明 __scx_enabled（保留原 CRLF/LF 行尾），android_rvh_before_do_sched_yield()
     在 scx_enabled() 时跳过 yield 睡眠惩罚。

所有锚点必须正好命中一处，否则中止构建。
"""
import pathlib
import sys

WALT_FIXES = [
    (
        "input-boost.c",
        "\tif (sched_boost_active) {\n"
        "\t\tsched_set_boost(0);\n"
        "\t\tsched_boost_active = false;\n"
        "\t}\n"
        "\n"
        "\t/* Set the input_boost_min for all CPUs in the system */\n",
        "\tif (sched_boost_active) {\n"
        "\t\tsched_set_boost(0);\n"
        "\t\tsched_boost_active = false;\n"
        "\t}\n"
        "\t/* op13 fork: chaos-gate: input-boost do_input_boost (opt/walt_chaos_gate.py) */\n"
        "\tif (scx_enabled())\n"
        "\t\treturn;\n"
        "\n"
        "\t/* Set the input_boost_min for all CPUs in the system */\n",
        "chaos-gate: input-boost do_input_boost",
    ),
    (
        "input-boost.c",
        "static void inputboost_input_event(struct input_handle *handle,\n"
        "\t\tunsigned int type, unsigned int code, int value)\n"
        "{\n"
        "\tu64 now;\n"
        "\tint cpu;\n"
        "\tint enabled = 0;\n"
        "\n"
        "\tfor_each_possible_cpu(cpu) {\n",
        "static void inputboost_input_event(struct input_handle *handle,\n"
        "\t\tunsigned int type, unsigned int code, int value)\n"
        "{\n"
        "\tu64 now;\n"
        "\tint cpu;\n"
        "\tint enabled = 0;\n"
        "\n"
        "\t/* op13 fork: chaos-gate: input-boost input_event (opt/walt_chaos_gate.py) */\n"
        "\tif (scx_enabled())\n"
        "\t\treturn;\n"
        "\n"
        "\tfor_each_possible_cpu(cpu) {\n",
        "chaos-gate: input-boost input_event",
    ),
    (
        "walt_lb.c",
        "void walt_lb_tick(struct rq *rq)\n"
        "{\n"
        "\tint prev_cpu = rq->cpu, new_cpu, ret, storage_balance = false;\n"
        "\tstruct task_struct *p = rq->curr;\n"
        "\tunsigned long flags;\n"
        "\tstruct walt_rq *prev_wrq = &per_cpu(walt_rq, cpu_of(rq));\n"
        "\tstruct walt_task_struct *wts = (struct walt_task_struct *)android_task_vendor_data(p);\n"
        "\n"
        "#if IS_ENABLED(CONFIG_OPLUS_FEATURE_FRAME_BOOST)\n"
        "\tbool need_up_migrate = false;\n"
        "#endif\n"
        "#if IS_ENABLED(CONFIG_OPLUS_FEATURE_LOADBALANCE)\n",
        "void walt_lb_tick(struct rq *rq)\n"
        "{\n"
        "\tint prev_cpu = rq->cpu, new_cpu, ret, storage_balance = false;\n"
        "\tstruct task_struct *p = rq->curr;\n"
        "\tunsigned long flags;\n"
        "\tstruct walt_rq *prev_wrq = &per_cpu(walt_rq, cpu_of(rq));\n"
        "\tstruct walt_task_struct *wts = (struct walt_task_struct *)android_task_vendor_data(p);\n"
        "\n"
        "#if IS_ENABLED(CONFIG_OPLUS_FEATURE_FRAME_BOOST)\n"
        "\tbool need_up_migrate = false;\n"
        "#endif\n"
        "\t/* op13 fork: chaos-gate: walt_lb tick (opt/walt_chaos_gate.py) */\n"
        "\tif (scx_enabled())\n"
        "\t\treturn;\n"
        "#if IS_ENABLED(CONFIG_OPLUS_FEATURE_LOADBALANCE)\n",
        "chaos-gate: walt_lb tick",
    ),
    (
        "walt.c",
        "static void walt_do_sched_yield(void *unused, struct rq *rq)\n"
        "{\n"
        "\tstruct task_struct *curr = rq->curr;\n"
        "\tstruct walt_task_struct *wts = (struct walt_task_struct *)android_task_vendor_data(curr);\n"
        "\n"
        "\tif (unlikely(walt_disabled))\n"
        "\t\treturn;\n",
        "static void walt_do_sched_yield(void *unused, struct rq *rq)\n"
        "{\n"
        "\tstruct task_struct *curr = rq->curr;\n"
        "\tstruct walt_task_struct *wts = (struct walt_task_struct *)android_task_vendor_data(curr);\n"
        "\n"
        "\tif (unlikely(walt_disabled))\n"
        "\t\treturn;\n"
        "\t/* op13 fork: chaos-gate: walt do_sched_yield (opt/walt_chaos_gate.py) */\n"
        "\tif (scx_enabled())\n"
        "\t\treturn;\n",
        "chaos-gate: walt do_sched_yield",
    ),
    (
        "core_ctl.c",
        "void sbt_ctl_check(u32 wakeup_ctr_sum)\n"
        "{\n"
        "\tstatic int prev_is_sbt_windows;\n"
        "\tnow_is_sbt = core_ctl_is_sbt(prev_is_sbt_windows, wakeup_ctr_sum);\n"
        "\tcpumask_t local_cpus;\n",
        "void sbt_ctl_check(u32 wakeup_ctr_sum)\n"
        "{\n"
        "\tstatic int prev_is_sbt_windows;\n"
        "\tcpumask_t local_cpus;\n"
        "\n"
        "\t/* op13 fork: chaos-gate: core_ctl sbt_pause (opt/walt_chaos_gate.py) */\n"
        "\tif (scx_enabled()) {\n"
        "\t\tif (prev_is_sbt && cpumask_weight(&cpus_for_sbt_pause) != 0) {\n"
        "\t\t\tcpumask_copy(&local_cpus, &cpus_for_sbt_pause);\n"
        "\t\t\twalt_resume_cpus(&local_cpus, PAUSE_SBT);\n"
        "\t\t}\n"
        "\t\tprev_is_sbt = false;\n"
        "\t\tnow_is_sbt = false;\n"
        "\t\tprev_is_sbt_windows = sysctl_sched_sbt_delay_windows;\n"
        "\t\treturn;\n"
        "\t}\n"
        "\n"
        "\tnow_is_sbt = core_ctl_is_sbt(prev_is_sbt_windows, wakeup_ctr_sum);\n",
        "chaos-gate: core_ctl sbt_pause",
    ),
    (
        "walt_lb.c",
        "#if IS_ENABLED(CONFIG_OPLUS_FEATURE_LOADBALANCE)\n"
        "\tif (__oplus_newidle_balance(NULL, this_rq, rf, pulled_task, done))\n"
        "\t\treturn;\n"
        "#endif\n"
        "\tif (unlikely(walt_disabled))\n"
        "\t\treturn;\n",
        "\t/* op13 fork: chaos-gate: walt_lb newidle_balance (opt/walt_chaos_gate.py) */\n"
        "\tif (scx_enabled())\n"
        "\t\treturn;\n"
        "#if IS_ENABLED(CONFIG_OPLUS_FEATURE_LOADBALANCE)\n"
        "\tif (__oplus_newidle_balance(NULL, this_rq, rf, pulled_task, done))\n"
        "\t\treturn;\n"
        "#endif\n"
        "\tif (unlikely(walt_disabled))\n"
        "\t\treturn;\n",
        "chaos-gate: walt_lb newidle_balance",
    ),
    (
        "walt.c",
        "\tif (!wrq->window_start || wts->mark_start == wallclock)\n"
        "\t\treturn;\n"
        "\n"
        "\tif (unlikely(!raw_spin_is_locked(&rq->__lock))) {\n",
        "\tif (!wrq->window_start || wts->mark_start == wallclock)\n"
        "\t\treturn;\n"
        "\n"
        "\t/* op13 fork: chaos-gate: walt ravg scx transition guard (opt/walt_chaos_gate.py) */\n"
        "\tif (scx_enabled())\n"
        "\t\treturn;\n"
        "\n"
        "\tif (unlikely(!raw_spin_is_locked(&rq->__lock))) {\n",
        "chaos-gate: walt ravg scx transition guard",
    ),
]

PENALTY_FIXES = [
    (
        "penalty.c",
        "#include <linux/sched.h>\n",
        "#include <linux/sched.h>\n"
        "#include <linux/static_key.h>\n"
        "\n"
        "/* op13 fork: chaos-gate: penalty header (opt/walt_chaos_gate.py) */\n"
        "extern struct static_key_false __scx_enabled;\n"
        "static __always_inline bool chaos_scx_owns_all(void)\n"
        "{\n"
        "\treturn static_branch_unlikely(&__scx_enabled);\n"
        "}\n",
        "chaos-gate: penalty header",
    ),
    (
        "penalty.c",
        "\tstruct\ttask_struct *p = current;\n"
        "\tframe_time_ns_ = atomic64_read(&frame_time_ns);\n",
        "\tstruct\ttask_struct *p = current;\n"
        "\t/* op13 fork: chaos-gate: penalty yield (opt/walt_chaos_gate.py) */\n"
        "\tif (chaos_scx_owns_all())\n"
        "\t\treturn;\n"
        "\tframe_time_ns_ = atomic64_read(&frame_time_ns);\n",
        "chaos-gate: penalty yield",
    ),
]


def apply_fixes(base: pathlib.Path, fixes) -> int:
    applied = 0
    for rel, old, new, done in fixes:
        p = base / rel
        if not p.is_file():
            sys.exit(f"walt_chaos_gate: missing {p}")
        raw = p.read_bytes().decode("utf-8", errors="surrogateescape")
        crlf = "\r\n" in raw
        text = raw.replace("\r\n", "\n") if crlf else raw
        if done in text:
            continue
        cnt = text.count(old)
        if cnt != 1:
            sys.exit(f"walt_chaos_gate: {rel}: anchor count {cnt} != 1 for {done!r}")
        text = text.replace(old, new, 1)
        out = text.replace("\n", "\r\n") if crlf else text
        p.write_bytes(out.encode("utf-8", errors="surrogateescape"))
        print(f"walt_chaos_gate: {rel}: {done}")
        applied += 1
    return applied


def main() -> None:
    args = sys.argv[1:]
    penalty_mode = False
    if args and args[0] == "--penalty":
        penalty_mode = True
        args = args[1:]
    if len(args) != 1:
        sys.exit("usage: walt_chaos_gate.py [--penalty] <dir>")
    base = pathlib.Path(args[0]).resolve()
    fixes = PENALTY_FIXES if penalty_mode else WALT_FIXES
    n = apply_fixes(base, fixes)
    mode = "penalty" if penalty_mode else "walt"
    print(f"walt_chaos_gate: {mode}: {n} fixes applied to {base}")


if __name__ == "__main__":
    main()
