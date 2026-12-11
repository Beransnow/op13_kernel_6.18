#!/usr/bin/env python3
"""opt/ksu_rc.py <src/KernelSU-LKM> —— 内置 KernelSU 注入 init.rc 的片段里追加 HMBird 管理器关闭（幂等）。

ColorOS 的 /system_ext/etc/init/oplusHmbirdBpfManager.rc：on boot 置 sys.oplus.hmbird.manager.enable=1，
sys.boot_completed=1 且 ro.kernel.version 为 6.12 或 6.18 时启动 oplusHmbirdBpfManager。它要加载
/apex/vendor.oplus.hmbird/lib64/libhmbirdm.so 或 /system_ext/lib64/libhmbirdm.so（一加 15 的 HMBird sched_ext
调度插件），一加 13 的 ROM 两处都没有：进程 exit 1，init 每 5 秒拉起一次，每次 "updatable process crashing"
都触发 flags_health_check 重置服务器下发的功能开关（CPH2653_17.0.1.202 实机：logcat 里
"ServerConfigurableFlagsReset updatable crashing detected, resetting flags" 每 5 秒一条）。原厂 6.6 内核上
ro.kernel.version 不匹配，它从不启动。

KernelSU 读 /system/etc/init/hw/init.rc 时把 KERNEL_SU_RC 接在末尾（kernel/runtime/ksud_integration.c）。这里
在其中加一条：开关被置 1 时，插件两处都不在就把它置回 0——boot_completed 时条件不成立，管理器不再启动。
ROM 将来带上插件，则什么都不做。exec 用 KernelSU 自己的 ksu 域（init -> ksu 在其 SELinux 规则里放行）。
"""
import os
import sys

F = os.path.join(sys.argv[1], "kernel", "runtime", "ksud_integration.c")
MARK = "// op13 fork: HMBird manager off"
ANCHOR = '    "    exec u:r:" KERNEL_SU_DOMAIN ":s0 root -- " KSUD_PATH " boot-completed\\n"\n'
BLOCK = (
    "    " + MARK + " (opt/ksu_rc.py): its plugin libhmbirdm.so is not in the OnePlus 13's ROM\n"
    '    "\\n"\n'
    '    "on property:sys.oplus.hmbird.manager.enable=1 && property:ro.kernel.version=6.18\\n"\n'
    '    "    exec u:r:" KERNEL_SU_DOMAIN ":s0 root -- /system/bin/sh -c '
    '\\"[ -e /apex/vendor.oplus.hmbird/lib64/libhmbirdm.so ] || [ -e /system_ext/lib64/libhmbirdm.so ] '
    '|| setprop sys.oplus.hmbird.manager.enable 0\\"\\n"\n'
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
print("ksu_rc: KERNEL_SU_RC turns the HMBird manager off when its plugin is missing")
