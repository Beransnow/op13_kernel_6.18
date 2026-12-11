#!/usr/bin/env python3
"""opt/vendor_fix.py <pass tree> —— fork 自己的 vendor 驱动源码修复（幂等）。

scripts/build_vendor.sh 准备好 op13 树（prepare，含上游 oplus_fix.py 等全部修复）之后、存入
vendor-prep-cache 之前调用（opt/apply_inject.py 注入）；本文件计入缓存键。每条修复的锚点必须正好出现一次，
否则中止；落地与否另由 build_vendor 的 opt 修复检查核对（OP13FIX 列表）。
"""
import os
import pathlib
import sys

T = os.path.abspath(sys.argv[1])

# 每条：(树内文件名，旧文本，新文本，已修标记)。文件名匹配树里所有同名文件：prepare 把目录链接换成了拷贝
# （charger/bazel/v2 -> ../v2 成了真目录），Bazel 定义编的是拷贝里那份，每一份都要修，且每一份锚点都必须正好一处
FIXES = [
    # 一加充电驱动 plc：probe 时直接 proc_mkdir("charger/plc", NULL)，而 /proc/charger 由 oplus_chg_comm.c
    # 创建。6.18 上 plc 先 probe（CPH2653_17.0.1.202 实机），父目录不在：__xlate_proc_name WARN 一次
    # "name 'charger/plc'"，节点照样建不成。先看 /proc/charger 在不在，不在就记一行、不建 proc 节点；plc
    # 本身照常 probe（子协议的 proc 在 plc_entry 为 NULL 时本就跳过）。系统里没有任何程序用 charger/plc。
    (
        "vendor/oplus/kernel/charger/**/oplus_chg_plc.c",
        '\tchip->plc_entry = proc_mkdir("charger/plc", NULL);\n',
        "\t{\t/* op13 fork: /proc/charger first (opt/vendor_fix.py) */\n"
        "\t\tstruct path op13_charger;\n"
        "\n"
        '\t\tif (kern_path("/proc/charger", LOOKUP_DIRECTORY, &op13_charger)) {\n'
        '\t\t\tchg_info("/proc/charger not created yet: no charger/plc proc entries\\n");\n'
        "\t\t\tchip->plc_entry = NULL;\n"
        "\t\t} else {\n"
        "\t\t\tpath_put(&op13_charger);\n"
        '\t\t\tchip->plc_entry = proc_mkdir("charger/plc", NULL);\n'
        "\t\t}\n"
        "\t}\n",
        "op13 fork: /proc/charger first",
    ),
    (
        "vendor/oplus/kernel/charger/**/oplus_chg_plc.c",
        "#include <linux/proc_fs.h>\n",
        "#include <linux/proc_fs.h>\n#include <linux/namei.h>\t/* op13 fork: kern_path (opt/vendor_fix.py) */\n",
        "op13 fork: kern_path",
    ),

    # ---- 日志限频：info 级别、周期性或逐包打印的调用点，每处每分钟最多 3 行，多出的丢弃（不补"suppressed"行）。
    # 偶发的日志（状态变化等）一分钟不到 3 行，不受影响；error 级别不动。CPH2653_17.0.1.202 开机 18 分钟的 dmesg
    # 里排前列的：oplus_btuart_ux 7187 行，一加充电驱动 chg_info 的各类状态 ~5000 行、oplus_charge_info 状态行
    # ~1000 行，eSIM 的 GPIO ioctl ~1600 行。
    # 一加充电驱动 v2 的 chg_info：默认日志级别（INFO）下按调用点限频；调高 oplus_log_level 到 ALL_ERR 调试时照旧全量
    (
        "vendor/oplus/kernel/charger/**/v2/include/oplus_chg.h",
        "extern int oplus_log_level;\n",
        "extern int oplus_log_level;\n"
        "\n"
        "/* op13 fork (opt/vendor_fix.py): true at most 3 times a minute per call site; no \"suppressed\" lines */\n"
        "#include <linux/ratelimit.h>\n"
        "#define OP13_RL() ({ static struct ratelimit_state _op13_rs =\t\t\t\\\n"
        "\tRATELIMIT_STATE_INIT_FLAGS(_op13_rs, 60 * HZ, 3, RATELIMIT_MSG_ON_RELEASE);\t\\\n"
        "\t__ratelimit(&_op13_rs); })\n",
        "op13 fork (opt/vendor_fix.py): true at most 3 times",
    ),
    (
        "vendor/oplus/kernel/charger/**/v2/include/oplus_chg.h",
        "\t\telse if (oplus_log_level >= LOG_LEVEL_INFO)                    \\\n"
        "\t\t\tprintk(KERN_INFO \"[INFO]: OPLUS_CHG\" pr_fmt(fmt),      \\\n",
        "\t\telse if (oplus_log_level >= LOG_LEVEL_INFO && OP13_RL())      \\\n"
        "\t\t\tprintk(KERN_INFO \"[INFO]: OPLUS_CHG\" pr_fmt(fmt),      \\\n",
        "oplus_log_level >= LOG_LEVEL_INFO && OP13_RL()",
    ),
    # 一加充电驱动 v2 的周期状态行（每秒左右一条的 oplus_charge_info）
    (
        "vendor/oplus/kernel/charger/**/v2/monitor/oplus_monitor_core.c",
        '\tprintk(KERN_INFO "OPLUS_CHG[oplus_charge_info]: "\n',
        '\tif (OP13_RL())\t/* op13 fork: rate-limited (opt/vendor_fix.py) */\n'
        '\tprintk(KERN_INFO "OPLUS_CHG[oplus_charge_info]: "\n',
        "op13 fork: rate-limited (opt/vendor_fix.py)",
    ),
    # 蓝牙 UART 调度：kprobe 处理函数里每重定向一次就打一行
    (
        "vendor/oplus/kernel/bluetooth/**/oplus_btuart_ux.c",
        '\t\tpr_info("oplus_btuart_ux: handler: redirecting to oplus_bt_tty workqueue\\n");\n',
        '\t\tif (({ static struct ratelimit_state op13_rs =\t/* op13 fork: rate-limited (opt/vendor_fix.py) */\n'
        '\t\t\tRATELIMIT_STATE_INIT_FLAGS(op13_rs, 60 * HZ, 3, RATELIMIT_MSG_ON_RELEASE);\n'
        '\t\t\t__ratelimit(&op13_rs); }))\n'
        '\t\t\tpr_info("oplus_btuart_ux: handler: redirecting to oplus_bt_tty workqueue\\n");\n',
        "op13 fork: rate-limited (opt/vendor_fix.py)",
    ),
    (
        "vendor/oplus/kernel/bluetooth/**/oplus_btuart_ux.c",
        "#include <linux/kprobes.h>\n",
        "#include <linux/kprobes.h>\n#include <linux/ratelimit.h>\t/* op13 fork (opt/vendor_fix.py) */\n",
        "#include <linux/ratelimit.h>\t/* op13 fork",
    ),
    # eSIM 的 GPIO ioctl 跟踪（每次 ioctl 两行，全是 info）
    (
        "vendor/oplus/kernel/network/**/oplus_network_esim.c",
        "#define OPLUS_GPIO_MSG(a, arg...) \\\n"
        "do { \\\n"
        "\tprintk(KERN_INFO log_fmt(a), __LINE__, GPIO_DEVICE_NAME, __func__, ##arg); \\\n"
        "} while (0)\n",
        "#include <linux/ratelimit.h>\t/* op13 fork: rate-limited per call site (opt/vendor_fix.py) */\n"
        "#define OPLUS_GPIO_MSG(a, arg...) \\\n"
        "do { \\\n"
        "\tstatic struct ratelimit_state op13_rs = \\\n"
        "\t\tRATELIMIT_STATE_INIT_FLAGS(op13_rs, 60 * HZ, 3, RATELIMIT_MSG_ON_RELEASE); \\\n"
        "\tif (__ratelimit(&op13_rs)) \\\n"
        "\t\tprintk(KERN_INFO log_fmt(a), __LINE__, GPIO_DEVICE_NAME, __func__, ##arg); \\\n"
        "} while (0)\n",
        "op13 fork: rate-limited per call site",
    ),
]

n = 0
for pattern, old, new, done in FIXES:
    paths = sorted(p for p in pathlib.Path(T).glob(pattern) if p.is_file() and not p.is_symlink())
    if not paths:
        sys.exit(f"vendor_fix: no {pattern} in {T}")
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
