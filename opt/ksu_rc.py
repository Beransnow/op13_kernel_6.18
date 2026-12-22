#!/usr/bin/env python3
"""在 KernelSU init.rc 中关闭一加 13 无插件的 HMBird 管理器（幂等）。"""
import os
import sys

F = os.path.join(sys.argv[1], "kernel", "runtime", "ksud_integration.c")
MARK = "// op13 fork: HMBird manager off"
ANCHOR = '    "    exec u:r:" KERNEL_SU_DOMAIN ":s0 root -- " KSUD_PATH " boot-completed\\n"\n'
BLOCK = (
    "    " + MARK + " (opt/ksu_rc.py): no HMBird on the OnePlus 13 (no plugin, kernel side dropped)\n"
    '    "\\n"\n'
    '    "on property:sys.oplus.hmbird.manager.enable=1\\n"\n'
    '    "    setprop sys.oplus.hmbird.manager.enable 0\\n"\n'
)

with open(F, encoding="utf-8", newline="") as f:
    t = f.read()
if MARK in t:
    print("ksu_rc: HMBird manager off already in KERNEL_SU_RC")
    sys.exit(0)
if t.count(ANCHOR) != 1:
    sys.exit(f"ksu_rc: {F}: boot-completed anchor found {t.count(ANCHOR)} times")
with open(F, "w", encoding="utf-8", newline="") as f:
    f.write(t.replace(ANCHOR, ANCHOR + BLOCK, 1))
print("ksu_rc: KERNEL_SU_RC keeps the HMBird manager off (sys.oplus.hmbird.manager.enable back to 0)")
