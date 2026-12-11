#!/usr/bin/env python3
"""opt/vendor_fix.py <pass tree> —— fork 自己的 vendor 驱动源码修复（幂等）。

scripts/build_vendor.sh 准备好 op13 树（prepare，含上游 oplus_fix.py 等全部修复）之后、存入
vendor-prep-cache 之前调用（opt/apply_inject.py 注入）；本文件计入缓存键。每条修复的锚点必须正好出现一次，
否则中止；落地与否另由 build_vendor 的 opt 修复检查核对（OP13FIX 列表）。
"""
import os
import sys

T = os.path.abspath(sys.argv[1])

FIXES = [
    # 一加充电驱动 plc：probe 时直接 proc_mkdir("charger/plc", NULL)，而 /proc/charger 由 oplus_chg_comm.c
    # 创建。6.18 上 plc 先 probe（CPH2653_17.0.1.202 实机），父目录不在：__xlate_proc_name WARN 一次
    # "name 'charger/plc'"，节点照样建不成。先看 /proc/charger 在不在，不在就记一行、不建 proc 节点；plc
    # 本身照常 probe（子协议的 proc 在 plc_entry 为 NULL 时本就跳过）。系统里没有任何程序用 charger/plc。
    (
        "vendor/oplus/kernel/charger/v2/oplus_chg_plc.c",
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
        "vendor/oplus/kernel/charger/v2/oplus_chg_plc.c",
        "#include <linux/proc_fs.h>\n",
        "#include <linux/proc_fs.h>\n#include <linux/namei.h>\t/* op13 fork: kern_path (opt/vendor_fix.py) */\n",
        "op13 fork: kern_path",
    ),
]

n = 0
for rel, old, new, done in FIXES:
    p = os.path.join(T, rel)
    with open(p, encoding="utf-8", errors="surrogateescape", newline="") as f:
        t = f.read()
    if done in t:
        continue
    if t.count(old) != 1:
        sys.exit(f"vendor_fix: {rel}: anchor found {t.count(old)} times: {old.strip()[:70]!r}")
    with open(p, "w", encoding="utf-8", errors="surrogateescape", newline="") as f:
        f.write(t.replace(old, new, 1))
    n += 1
print(f"vendor_fix: {n} fixes applied to {T}")
