#!/usr/bin/env python3
"""SoC 驱动构建期注入（qcom-dcvs × chaos 内存墙 DDR/LLCC 主动提频；幂等）。"""
import os
import sys

S = os.path.abspath(sys.argv[1])
p = os.path.join(S, "drivers", "soc", "qcom", "dcvs", "dcvs.c")
if not os.path.exists(p):
    sys.exit(f"soc_fix: missing {p}")

with open(p, encoding="utf-8", errors="surrogateescape", newline="") as f:
    s = f.read()

MARK = "/* op13 fork: chaos-soc dcvs proactive DDR/LLCC boost (opt/soc_fix.py) */"
if MARK in s:
    print("soc_fix: already applied")
    sys.exit(0)

hdr_anchor = "#include <soc/qcom/dcvs.h>\n"
if s.count(hdr_anchor) != 1:
    sys.exit("soc_fix: dcvs.c header anchor not unique")

hdr_add = (
    hdr_anchor
    + "#include <linux/workqueue.h>\n"
    + "#include <linux/jiffies.h>\n"
    + "#include <linux/chaos_soc.h>\n\n"
    + MARK + "\n"
    + "static const char *const chaos_dcvs_voter = \"chaos_soc\";\n"
    + "static bool chaos_dcvs_reg;\n"
    + "static u32 chaos_ddr_min, chaos_ddr_max;\n"
    + "static u32 chaos_llcc_min, chaos_llcc_max;\n"
    + "static u64 chaos_dcvs_last_ns;\n"
    + "static DEFINE_MUTEX(chaos_dcvs_lock);\n\n"
    + "static void chaos_dcvs_decay_fn(struct work_struct *work)\n"
    + "{\n"
    + "\tstruct dcvs_freq votes[NUM_DCVS_HW_TYPES] = {};\n\n"
    + "\tmutex_lock(&chaos_dcvs_lock);\n"
    + "\tif (chaos_dcvs_reg) {\n"
    + "\t\tvotes[DCVS_DDR].hw_type = DCVS_DDR;\n"
    + "\t\tvotes[DCVS_LLCC].hw_type = DCVS_LLCC;\n"
    + "\t\tqcom_dcvs_update_votes(chaos_dcvs_voter, votes,\n"
    + "\t\t\t\t       BIT(DCVS_DDR) | BIT(DCVS_LLCC), DCVS_SLOW_PATH);\n"
    + "\t}\n"
    + "\tmutex_unlock(&chaos_dcvs_lock);\n"
    + "}\n"
    + "static DECLARE_DELAYED_WORK(chaos_dcvs_decay_work, chaos_dcvs_decay_fn);\n\n"
    + "static void chaos_dcvs_apply_boost(u32 pct)\n"
    + "{\n"
    + "\tstruct dcvs_freq votes[NUM_DCVS_HW_TYPES] = {};\n"
    + "\tu64 now = ktime_get_ns();\n"
    + "\tu32 mask = 0;\n\n"
    + "\tif (!dcvs_data || !dcvs_data->inited || !pct)\n"
    + "\t\treturn;\n"
    + "\tmutex_lock(&chaos_dcvs_lock);\n"
    + "\tif (now - chaos_dcvs_last_ns < 16000000ULL) {\n"
    + "\t\tmutex_unlock(&chaos_dcvs_lock);\n"
    + "\t\treturn;\n"
    + "\t}\n"
    + "\tif (!chaos_dcvs_reg) {\n"
    + "\t\tif (qcom_dcvs_register_voter(chaos_dcvs_voter, DCVS_DDR, DCVS_SLOW_PATH) == 0)\n"
    + "\t\t\tqcom_dcvs_hw_minmax_get(DCVS_DDR, &chaos_ddr_min, &chaos_ddr_max);\n"
    + "\t\tif (qcom_dcvs_register_voter(chaos_dcvs_voter, DCVS_LLCC, DCVS_SLOW_PATH) == 0)\n"
    + "\t\t\tqcom_dcvs_hw_minmax_get(DCVS_LLCC, &chaos_llcc_min, &chaos_llcc_max);\n"
    + "\t\tchaos_dcvs_reg = true;\n"
    + "\t}\n"
    + "\tif (pct > 85)\n"
    + "\t\tpct = 85;\n"
    + "\tif (chaos_ddr_max > chaos_ddr_min) {\n"
    + "\t\tvotes[DCVS_DDR].hw_type = DCVS_DDR;\n"
    + "\t\tvotes[DCVS_DDR].ib = chaos_ddr_min +\n"
    + "\t\t\tdiv_u64((u64)(chaos_ddr_max - chaos_ddr_min) * pct, 100);\n"
    + "\t\tmask |= BIT(DCVS_DDR);\n"
    + "\t}\n"
    + "\tif (chaos_llcc_max > chaos_llcc_min) {\n"
    + "\t\tvotes[DCVS_LLCC].hw_type = DCVS_LLCC;\n"
    + "\t\tvotes[DCVS_LLCC].ib = chaos_llcc_min +\n"
    + "\t\t\tdiv_u64((u64)(chaos_llcc_max - chaos_llcc_min) * pct, 100);\n"
    + "\t\tmask |= BIT(DCVS_LLCC);\n"
    + "\t}\n"
    + "\tif (mask) {\n"
    + "\t\tqcom_dcvs_update_votes(chaos_dcvs_voter, votes, mask, DCVS_SLOW_PATH);\n"
    + "\t\tchaos_dcvs_last_ns = now;\n"
    + "\t\tatomic64_inc(&chaos_soc_ctrl.dcvs_kicks);\n"
    + "\t\tmod_delayed_work(system_wq, &chaos_dcvs_decay_work, msecs_to_jiffies(45));\n"
    + "\t}\n"
    + "\tmutex_unlock(&chaos_dcvs_lock);\n"
    + "}\n"
)

init_anchor = "\tdcvs_data->inited = true;\n"
if s.count(init_anchor) != 1:
    sys.exit("soc_fix: dcvs.c inited anchor not unique")

init_add = (
    init_anchor
    + "\tWRITE_ONCE(chaos_dcvs_kick_fn, chaos_dcvs_apply_boost);\n"
)

s = s.replace(hdr_anchor, hdr_add, 1).replace(init_anchor, init_add, 1)
with open(p, "w", encoding="utf-8", errors="surrogateescape", newline="") as f:
    f.write(s)
print("soc_fix: injected chaos-soc proactive DDR/LLCC boost into dcvs.c")
