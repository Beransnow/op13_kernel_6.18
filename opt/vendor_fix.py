#!/usr/bin/env python3
"""opt/vendor_fix.py [--if-present] [--only <text>] <tree> —— fork 自己的 vendor 驱动源码修复（幂等）。

scripts/build_vendor.sh 准备好 op13 树（prepare，含上游 oplus_fix.py 等全部修复）之后、存入
vendor-prep-cache 之前调用；scripts/build_display.sh 从这棵树拷显示驱动，所以显示驱动的修复也在这里生效。
scripts/build_extra.sh（触摸等，直接从 src/mods8750 逐目录拷）对每个目录以 --if-present 调用：只修该目录里
有的文件。注入都在 opt/apply_inject.py；本文件计入 vendor 缓存键。每条修复在每个匹配文件里锚点必须正好一处，
否则中止；不带 --if-present 时一个匹配文件都没有也中止。op13 树里的落地另由 build_vendor 的 opt 修复检查核对。
"""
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

    # Wi-Fi 平台驱动 cnss2（op13 树编）回调 Wi-Fi 驱动 qca_cld3_peach_v2（op15 树编）的 update_status。两棵树的
    # cnss2.h 里这个函数指针第二个参数类型不同：op13 是 uint32_t，op15（qcacld 的 pld_pcie_uevent 照它写）是
    # enum cnss_driver_status。参数宽度一样，但 kCFI 的类型哈希不同（0x88c0ad96 对 0xba009050），cnss2 一调就
    # CFI 失败、整机 panic：每次重启（cnss_reboot_notifier 发 CNSS_FW_DOWN）都以 "kernel crash" 结束、写一份
    # 256MB 的 minidump，Wi-Fi 固件崩溃恢复（CNSS_RECOVERY）也走这条路。照 op15 的写法改 op13 的头文件，
    # cnss2 就按 enum 的哈希检查。op13 树自己的 qcacld 不编（pass 1 跳过 peach，见 opt/apply_inject.py）
    (
        "vendor/qcom/opensource/wlan/platform/inc/cnss2.h",
        "\tvoid (*update_status)(struct pci_dev *pdev, uint32_t status);\n",
        "\tvoid (*update_status)(struct pci_dev *pdev,\t/* op13 fork: the type qcacld (op15 tree) uses, for kCFI (opt/vendor_fix.py) */\n"
        "\t\t\t      enum cnss_driver_status status);\n",
        "op13 fork: the type qcacld (op15 tree) uses",
    ),

    # 显示驱动 sde_crtc：每次点亮 CRTC 都调 drm_crtc_set_max_vblank_count(crtc, INT_MAX)。DRM 要求它在 vblank 关闭
    # 期间（inmodeset）调用，亮屏的一些路径不先关 vblank，于是每次亮屏 drm_WARN_ON(!inmodeset) 一次（带调用栈和
    # 全部模块列表）。写进去的永远是同一个 INT_MAX，别处也不改它：已经是 INT_MAX 就不再调，行为不变
    (
        "vendor/qcom/opensource/display-drivers/msm/sde/sde_crtc.c",
        "\t\t\t\tdrm_crtc_set_max_vblank_count(crtc, INT_MAX);\n",
        "\t\t\t\tif (drm_crtc_vblank_crtc(crtc)->max_vblank_count != INT_MAX)"
        "\t/* op13 fork: set once (opt/vendor_fix.py) */\n"
        "\t\t\t\t\tdrm_crtc_set_max_vblank_count(crtc, INT_MAX);\n",
        "op13 fork: set once (opt/vendor_fix.py)",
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
    # 上游 oplus_fix.py 给 chg_err 的限频（10 秒 3 行）每个周期还补一行 "<func>: N callbacks suppressed"
    # （开机 42 分钟 237 行）：照旧限频，只是不再补这一行
    (
        "vendor/oplus/kernel/charger/**/v2/include/oplus_chg.h",
        "static DEFINE_RATELIMIT_STATE(k618_chg_rs, 10 * HZ, 3);",
        "static struct ratelimit_state k618_chg_rs = "
        "RATELIMIT_STATE_INIT_FLAGS(k618_chg_rs, 10 * HZ, 3, RATELIMIT_MSG_ON_RELEASE);",
        "RATELIMIT_STATE_INIT_FLAGS(k618_chg_rs",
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

# ---- 按调用点限频：把一条日志调用语句包成 { if (每分钟最多 3 次) 原语句; }。只用 printk.h 自带的
# ratelimit_types.h（RATELIMIT_STATE_INIT_FLAGS、__ratelimit），不需要新 include；包上花括号，原来是
# if/else 的单语句分支也不变。每条：(文件 glob，调用开头的原文，说明)。glob 以 **/ 开头，op13 树和
# build_extra 的单目录拷贝都能匹配
RL_MARK = "/* op13 fork: rate-limited (opt/vendor_fix.py) */"
RL_COND = ("({ static struct ratelimit_state op13_rs = RATELIMIT_STATE_INIT_FLAGS(op13_rs, 60 * HZ, 3, "
           "RATELIMIT_MSG_ON_RELEASE); __ratelimit(&op13_rs); })")
RL_WRAP = [
    # 显示：ADFR 每次刷新率决策一行（开机 18 分钟 378 行）
    ("**/display-drivers/oplus/SM8750/oplus_adfr.c",
     'ADFR_INFO("auto_mode:%u[%d],sa_min_fps:%u[%d],sw_fps:%u,handled:0x%02x\\n",'),
    # 显示：屏下指纹 HBM 时每次背光一行（322 行）
    ("**/display-drivers/oplus/SM8750/oplus_onscreenfingerprint.c", 'OFP_INFO("backlight lvl:%u\\n", bl_level);'),
    # 显示：每次局部刷新区域一行（294 行）
    ("**/display-drivers/msm/dsi/dsi_panel.c", 'DSI_INFO("[%s] send roi x %d y %d w %d h %d\\n", panel->name,'),
    # 三段键：每次屏幕事件一行，用的是 pr_err 级别的 TRI_KEY_LOG（436 行）
    ("**/tri_state_key/oplus_tri_key.c", 'TRI_KEY_LOG("Notification type:%d, early_trigger:%d",'),
    # Synaptics 触摸：每次屏幕事件、每次刷新率变化各一行（436 + 340 行；build_extra 编）
    ("**/synaptics_hbp/syna_tcm2.c", 'LOGI("Notification type:%d, early_trigger:%d",'),
    ("**/synaptics_hbp/syna_tcm2.c", 'LOGI("shashank:Received fps change old fps:%d new fps:%d\\n",'),
    # 以下数字是 run #53 开机 42 分钟的 dmesg（80531 行）
    # 显示：参考移植（k618_tp_fix.py）留下的点亮流程跟踪，pr_err 级别，每次亮屏各一行（496）
    ("**/display-drivers/msm/dsi/dsi_display.c", 'pr_err("k618_disp: prepare\\n");'),
    ("**/display-drivers/msm/dsi/dsi_display.c", 'pr_err("k618_disp: display enable\\n");'),
    ("**/display-drivers/msm/dsi/dsi_panel.c", 'pr_err("k618_disp: panel enable\\n");'),
    # 显示：每次设模式的传输参数（496）
    ("**/display-drivers/msm/dsi/dsi_display.c",
     'DSI_INFO("mdp_transfer_time=%d, hactive=%d, vactive=%d, fps=%d, h_skew=%d, clk_rate=%llu, h_sync_width=%d,\\'),
    ("**/display-drivers/msm/dsi/dsi_display.c",
     'DSI_INFO("mdp_transfer_time=%d, hactive=%d, vactive=%d, fps=%d, clk_rate=%llu\\n",'),
    # 显示：ADFR 状态重置（495）、面板命令跟踪（484 + 305）、背光寄存器回读（323）、背光延时计数（222）
    ("**/display-drivers/oplus/SM8750/oplus_adfr.c",
     'ADFR_INFO("sa status reset: auto_mode:%u,sa_min_fps:%u,sa_high_precision_fps:%u\\n",'),
    ("**/display-drivers/oplus/SM8750/oplus_adfr.c", 'ADFR_INFO("sa status reset: auto_mode:%u,sa_min_fps:%u\\n",'),
    ("**/display-drivers/oplus/SM8750/oplus_display_panel_cmd.c", 'OPLUS_DSI_DEBUG_DCS("dsi_cmd: %s\\n", buf);'),
    ("**/display-drivers/oplus/SM8750/oplus_display_panel_cmd.c",
     'ADFR_DEBUG("[%s] dsi_cmd: %s, count=%d\\n", panel->oplus_panel.vendor_name,'),
    # （上面这条只在 oplus_adfr_idle_min_fps_log 置位时走；实际刷屏的是同一函数里的下面两条：run #54 开机
    # 2 分钟 22 + 23 行，ADFR 最低帧率命令和其余面板命令各一条）
    ("**/display-drivers/oplus/SM8750/oplus_display_panel_cmd.c",
     'ADFR_INFO("[%s] dsi_cmd: %s, count=%d\\n", panel->oplus_panel.vendor_name,'),
    ("**/display-drivers/oplus/SM8750/oplus_display_panel_cmd.c",
     'OPLUS_DSI_INFO("[%s] dsi_cmd: %s\\n", panel->oplus_panel.vendor_name,'),
    ("**/display-drivers/oplus/SM8750/oplus_display_bl.c",
     'OPLUS_DSI_INFO("bl_lvl=%u, read panel reg of 52=%u\\n", bl_lvl, bl_52_lvl);'),
    ("**/display-drivers/oplus/SM8750/oplus_display_bl.c", 'DSI_INFO("invalid disable_delay_bl_count\\n");'),
    # 屏下指纹：每次 ioctl 开关唤醒锁各一行（327 + 327）
    ("**/fingerprints/bsp/uff/driver/fp_driver.c", 'pr_info("%s FP_IOC_WAKELOCK_TIMEOUT_ENABLE\\n", __func__);'),
    ("**/fingerprints/bsp/uff/driver/fp_driver.c", 'pr_info("%s FP_IOC_WAKELOCK_TIMEOUT_DISABLE\\n", __func__);'),
    # Wi-Fi（qca_cld3_peach_v2，op15 树编：build_vendor 对 op15 树以 --only qcacld 调用）：每次挂起/唤醒各一行（393 + 384）
    ("**/qcacld-3.0/components/pmo/core/src/wlan_pmo_suspend_resume.c", 'pmo_info("drv wow is enabled");'),
    ("**/qcacld-3.0/components/pmo/core/src/wlan_pmo_suspend_resume.c", 'pmo_info("Host wakeup indication sent to fw");'),
]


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
