#!/usr/bin/env python3
"""SoC 驱动构建期注入（chaos DCVS + 6.18 功耗/Modem/马达上游修复；幂等）。"""
import os
import sys

S = os.path.abspath(sys.argv[1])
applied = 0


def edit_file(rel, old, new, done):
    global applied
    p = os.path.join(S, rel)
    if not os.path.exists(p):
        sys.exit(f"soc_fix: missing {p}")
    with open(p, encoding="utf-8", errors="surrogateescape", newline="") as f:
        s = f.read()
    if done in s:
        return
    if s.count(old) != 1:
        sys.exit(f"soc_fix: {rel}: anchor found {s.count(old)} times: {old.strip()[:70]!r}")
    with open(p, "w", encoding="utf-8", errors="surrogateescape", newline="") as f:
        f.write(s.replace(old, new, 1))
    applied += 1


# 1) qcom-dcvs × chaos 主动 DDR/LLCC 提频
MARK = "/* op13 fork: chaos-soc dcvs proactive DDR/LLCC boost (opt/soc_fix.py) */"
MARK_V2 = "/* op13 fork: chaos-soc dcvs v2 (opt/soc_fix.py) */"
hdr_anchor = "#include <soc/qcom/dcvs.h>\n"
hdr_inc = (
    hdr_anchor
    + "#include <linux/workqueue.h>\n"
    + "#include <linux/jiffies.h>\n"
    + "#include <linux/chaos_soc.h>\n"
)
body_anchor = "static struct qcom_dcvs_data\t*dcvs_data;\n"
body_add = (
    body_anchor + "\n"
    + MARK_V2 + "\n"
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
# 自愈清理旧版 v1 注入块（若 src/soc 未 reset）
_dcvs_p = os.path.join(S, "drivers/soc/qcom/dcvs/dcvs.c")
if os.path.exists(_dcvs_p):
    with open(_dcvs_p, encoding="utf-8", errors="surrogateescape", newline="") as _f:
        _ds = _f.read()
    if MARK in _ds and MARK_V2 not in _ds:
        _i0 = _ds.index(MARK)
        _end_tok = "\t\tmod_delayed_work(system_wq, &chaos_dcvs_decay_work, msecs_to_jiffies(45));\n\t}\n\tmutex_unlock(&chaos_dcvs_lock);\n}\n"
        _i1 = _ds.index(_end_tok, _i0) + len(_end_tok)
        _ds = _ds[:_i0] + _ds[_i1:]
        with open(_dcvs_p, "w", encoding="utf-8", errors="surrogateescape", newline="") as _f:
            _f.write(_ds)
edit_file("drivers/soc/qcom/dcvs/dcvs.c", hdr_anchor, hdr_inc, "#include <linux/chaos_soc.h>")
edit_file("drivers/soc/qcom/dcvs/dcvs.c", body_anchor, body_add, MARK_V2)
edit_file("drivers/soc/qcom/dcvs/dcvs.c",
          "\tdcvs_data->inited = true;\n",
          "\tdcvs_data->inited = true;\n\tWRITE_ONCE(chaos_dcvs_kick_fn, chaos_dcvs_apply_boost);\n",
          "WRITE_ONCE(chaos_dcvs_kick_fn, chaos_dcvs_apply_boost);")

# 2) GDSC 禁用 6.18 stay_on，恢复熄屏深度休眠 (upstream 70e74d7)
edit_file("drivers/clk/qcom/gdsc.c",
          "\tif (sc->flags & ALWAYS_ON)\n\t\tsc->pd.flags |= GENPD_FLAG_ALWAYS_ON;\n",
          "\tsc->pd.flags |= GENPD_FLAG_NO_STAY_ON;\t/* op13: 6.18 stay_on fix */\n"
          "\tif (sc->flags & ALWAYS_ON)\n\t\tsc->pd.flags |= GENPD_FLAG_ALWAYS_ON;\n",
          "GENPD_FLAG_NO_STAY_ON")

# 3) Modem 跳过 disabled reserved-memory（ColorOS 17.0.2.300 开机修复，upstream e4456c2）
edit_file("drivers/remoteproc/qcom_q6v5_pas.c",
          "\t\tif (!node) {\n"
          "\t\t\tdev_err(adsp->dev, \"missing shareable memory-region %d\\n\", offset);\n"
          "\t\t\treturn -EINVAL;\n"
          "\t\t}\n\n"
          "\t\tret = of_address_to_resource(node, 0, &r);\n",
          "\t\tif (!node) {\n"
          "\t\t\tdev_err(adsp->dev, \"missing shareable memory-region %d\\n\", offset);\n"
          "\t\t\treturn -EINVAL;\n"
          "\t\t}\n\n"
          "\t\tif (!of_device_is_available(node)) {\n"
          "\t\t\tof_node_put(node);\n"
          "\t\t\tcontinue;\n"
          "\t\t}\n\n"
          "\t\tret = of_address_to_resource(node, 0, &r);\n",
          "of_device_is_available(node)")
edit_file("drivers/remoteproc/qcom_q6v5_pas.c",
          "\tfor (offset = 0; offset < adsp->region_assign_count; ++offset) {\n"
          "\t\tperm.vmid = QCOM_SCM_VMID_HLOS;\n",
          "\tfor (offset = 0; offset < adsp->region_assign_count; ++offset) {\n"
          "\t\tif (!adsp->region_assign_size[offset])\n"
          "\t\t\tcontinue;\n"
          "\t\tperm.vmid = QCOM_SCM_VMID_HLOS;\n",
          "if (!adsp->region_assign_size[offset])")

# 4) 马达驱动日志降噪 (upstream f536d17)
edit_file("drivers/input/misc/qcom-hv-haptics.c",
          "#ifdef OPLUS_FEATURE_CHG_BASIC\n#undef dev_dbg\n#define dev_dbg dev_err\n#endif",
          "/* op13: dev_dbg stays debug (opt/soc_fix.py) */",
          "dev_dbg stays debug")
edit_file("drivers/input/misc/qcom-hv-haptics.c",
          "\t\tdev_err(chip->dev, \"aac fill time %d\\n\", fill);",
          "\t\tdev_dbg(chip->dev, \"aac fill time %d\\n\", fill);",
          "dev_dbg(chip->dev, \"aac fill time %d\\n\", fill);")

print(f"soc_fix: {applied} edits applied to {S}")
