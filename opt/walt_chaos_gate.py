#!/usr/bin/env python3
"""sched-walt / sched-penalty 原生 scx_enabled() 所有权门控（幂等）。"""
import pathlib
import sys


def _gate(rel, head, tail, tag, fn="scx_enabled()", sep="\n", pre=""):
    mark = f"chaos-gate: {tag}"
    ins = f"{pre}\t/* op13 fork: {mark} (opt/walt_chaos_gate.py) */\n\tif ({fn})\n\t\treturn;\n{sep}"
    return (rel, head + tail, head + ins + tail, mark)


WALT_FIXES = [
    _gate("input-boost.c",
          "\tif (sched_boost_active) {\n\t\tsched_set_boost(0);\n\t\tsched_boost_active = false;\n\t}\n",
          "\n\t/* Set the input_boost_min for all CPUs in the system */\n",
          "input-boost do_input_boost", sep=""),
    _gate("input-boost.c",
          "static void inputboost_input_event(struct input_handle *handle,\n"
          "\t\tunsigned int type, unsigned int code, int value)\n{\n\tu64 now;\n\tint cpu;\n\tint enabled = 0;\n\n",
          "\tfor_each_possible_cpu(cpu) {\n",
          "input-boost input_event"),
    _gate("walt_lb.c",
          "void walt_lb_tick(struct rq *rq)\n{\n"
          "\tint prev_cpu = rq->cpu, new_cpu, ret, storage_balance = false;\n"
          "\tstruct task_struct *p = rq->curr;\n\tunsigned long flags;\n"
          "\tstruct walt_rq *prev_wrq = &per_cpu(walt_rq, cpu_of(rq));\n"
          "\tstruct walt_task_struct *wts = (struct walt_task_struct *)android_task_vendor_data(p);\n\n"
          "#if IS_ENABLED(CONFIG_OPLUS_FEATURE_FRAME_BOOST)\n\tbool need_up_migrate = false;\n#endif\n",
          "#if IS_ENABLED(CONFIG_OPLUS_FEATURE_LOADBALANCE)\n",
          "walt_lb tick", sep=""),
    _gate("walt.c",
          "static void walt_do_sched_yield(void *unused, struct rq *rq)\n{\n"
          "\tstruct task_struct *curr = rq->curr;\n"
          "\tstruct walt_task_struct *wts = (struct walt_task_struct *)android_task_vendor_data(curr);\n\n"
          "\tif (unlikely(walt_disabled))\n\t\treturn;\n",
          "",
          "walt do_sched_yield", sep=""),
    ("core_ctl.c",
     "void sbt_ctl_check(u32 wakeup_ctr_sum)\n{\n\tstatic int prev_is_sbt_windows;\n"
     "\tnow_is_sbt = core_ctl_is_sbt(prev_is_sbt_windows, wakeup_ctr_sum);\n\tcpumask_t local_cpus;\n",
     "void sbt_ctl_check(u32 wakeup_ctr_sum)\n{\n\tstatic int prev_is_sbt_windows;\n\tcpumask_t local_cpus;\n\n"
     "\t/* op13 fork: chaos-gate: core_ctl sbt_pause (opt/walt_chaos_gate.py) */\n"
     "\tif (scx_enabled()) {\n"
     "\t\tif (prev_is_sbt && cpumask_weight(&cpus_for_sbt_pause) != 0) {\n"
     "\t\t\tcpumask_copy(&local_cpus, &cpus_for_sbt_pause);\n"
     "\t\t\twalt_resume_cpus(&local_cpus, PAUSE_SBT);\n\t\t}\n"
     "\t\tprev_is_sbt = false;\n\t\tnow_is_sbt = false;\n"
     "\t\tprev_is_sbt_windows = sysctl_sched_sbt_delay_windows;\n\t\treturn;\n\t}\n\n"
     "\tnow_is_sbt = core_ctl_is_sbt(prev_is_sbt_windows, wakeup_ctr_sum);\n",
     "chaos-gate: core_ctl sbt_pause"),
    _gate("walt_lb.c", "",
          "#if IS_ENABLED(CONFIG_OPLUS_FEATURE_LOADBALANCE)\n"
          "\tif (__oplus_newidle_balance(NULL, this_rq, rf, pulled_task, done))\n\t\treturn;\n#endif\n"
          "\tif (unlikely(walt_disabled))\n\t\treturn;\n",
          "walt_lb newidle_balance", sep=""),
    _gate("walt.c",
          "\tif (!wrq->window_start || wts->mark_start == wallclock)\n\t\treturn;\n\n",
          "\tif (unlikely(!raw_spin_is_locked(&rq->__lock))) {\n",
          "walt ravg scx transition guard"),
    _gate("walt_lb.c",
          "static void walt_nohz_balancer_kick(void *unused, struct rq *rq,\n"
          "\t\t\t\t    unsigned int *flags, int *done)\n{\n"
          "\tif (unlikely(walt_disabled))\n\t\treturn;\n",
          "\t*done = 1;\n",
          "walt_lb nohz_balancer_kick", sep=""),
    _gate("walt.c",
          "\twalt_lb_tick(rq);\n\n",
          "\t/* IPC based smart FMAX */\n",
          "walt tick smart_fmax", sep=""),
]

PENALTY_FIXES = [
    ("penalty.c", "#include <linux/sched.h>\n",
     "#include <linux/sched.h>\n#include <linux/static_key.h>\n\n"
     "/* op13 fork: chaos-gate: penalty header (opt/walt_chaos_gate.py) */\n"
     "extern struct static_key_false __scx_enabled;\n"
     "static __always_inline bool chaos_scx_owns_all(void)\n{\n"
     "\treturn static_branch_unlikely(&__scx_enabled);\n}\n",
     "chaos-gate: penalty header"),
    _gate("penalty.c", "\tstruct\ttask_struct *p = current;\n",
          "\tframe_time_ns_ = atomic64_read(&frame_time_ns);\n",
          "penalty yield", fn="chaos_scx_owns_all()", sep=""),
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
        out = text.replace(old, new, 1)
        p.write_bytes((out.replace("\n", "\r\n") if crlf else out).encode("utf-8", errors="surrogateescape"))
        print(f"walt_chaos_gate: {rel}: {done}")
        applied += 1
    return applied


def main() -> None:
    args = sys.argv[1:]
    penalty = bool(args and args[0] == "--penalty")
    if penalty:
        args = args[1:]
    if len(args) != 1:
        sys.exit("usage: walt_chaos_gate.py [--penalty] <dir>")
    base = pathlib.Path(args[0]).resolve()
    n = apply_fixes(base, PENALTY_FIXES if penalty else WALT_FIXES)
    print(f"walt_chaos_gate: {'penalty' if penalty else 'walt'}: {n} fixes applied to {base}")


if __name__ == "__main__":
    main()
