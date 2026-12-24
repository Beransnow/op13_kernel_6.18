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


MARK = "/* op13 fork: chaos-soc dcvs proactive DDR/LLCC boost (opt/soc_fix.py) */"
MARK_V2 = "/* op13 fork: chaos-soc dcvs v2 (opt/soc_fix.py) */"
DCVS_BODY = f"""
{MARK_V2}
static const char *const chaos_dcvs_voter = "chaos_soc";
static bool chaos_dcvs_reg;
static u32 chaos_ddr_min, chaos_ddr_max;
static u32 chaos_llcc_min, chaos_llcc_max;
static u64 chaos_dcvs_last_ns;
static DEFINE_MUTEX(chaos_dcvs_lock);

static void chaos_dcvs_decay_fn(struct work_struct *work)
{{
\tstruct dcvs_freq votes[NUM_DCVS_HW_TYPES] = {{}};

\tmutex_lock(&chaos_dcvs_lock);
\tif (chaos_dcvs_reg) {{
\t\tvotes[DCVS_DDR].hw_type = DCVS_DDR;
\t\tvotes[DCVS_LLCC].hw_type = DCVS_LLCC;
\t\tqcom_dcvs_update_votes(chaos_dcvs_voter, votes,
\t\t\t\t       BIT(DCVS_DDR) | BIT(DCVS_LLCC), DCVS_SLOW_PATH);
\t}}
\tmutex_unlock(&chaos_dcvs_lock);
}}
static DECLARE_DELAYED_WORK(chaos_dcvs_decay_work, chaos_dcvs_decay_fn);

static void chaos_dcvs_apply_boost(u32 pct)
{{
\tstruct dcvs_freq votes[NUM_DCVS_HW_TYPES] = {{}};
\tu64 now = ktime_get_ns();
\tu32 mask = 0;

\tif (!dcvs_data || !dcvs_data->inited || !pct)
\t\treturn;
\tmutex_lock(&chaos_dcvs_lock);
\tif (now - chaos_dcvs_last_ns < 16000000ULL) {{
\t\tmutex_unlock(&chaos_dcvs_lock);
\t\treturn;
\t}}
\tif (!chaos_dcvs_reg) {{
\t\tif (qcom_dcvs_register_voter(chaos_dcvs_voter, DCVS_DDR, DCVS_SLOW_PATH) == 0)
\t\t\tqcom_dcvs_hw_minmax_get(DCVS_DDR, &chaos_ddr_min, &chaos_ddr_max);
\t\tif (qcom_dcvs_register_voter(chaos_dcvs_voter, DCVS_LLCC, DCVS_SLOW_PATH) == 0)
\t\t\tqcom_dcvs_hw_minmax_get(DCVS_LLCC, &chaos_llcc_min, &chaos_llcc_max);
\t\tchaos_dcvs_reg = true;
\t}}
\tif (pct > 85)
\t\tpct = 85;
\tif (chaos_ddr_max > chaos_ddr_min) {{
\t\tvotes[DCVS_DDR].hw_type = DCVS_DDR;
\t\tvotes[DCVS_DDR].ib = chaos_ddr_min +
\t\t\tdiv_u64((u64)(chaos_ddr_max - chaos_ddr_min) * pct, 100);
\t\tmask |= BIT(DCVS_DDR);
\t}}
\tif (chaos_llcc_max > chaos_llcc_min) {{
\t\tvotes[DCVS_LLCC].hw_type = DCVS_LLCC;
\t\tvotes[DCVS_LLCC].ib = chaos_llcc_min +
\t\t\tdiv_u64((u64)(chaos_llcc_max - chaos_llcc_min) * pct, 100);
\t\tmask |= BIT(DCVS_LLCC);
\t}}
\tif (mask) {{
\t\tqcom_dcvs_update_votes(chaos_dcvs_voter, votes, mask, DCVS_SLOW_PATH);
\t\tchaos_dcvs_last_ns = now;
\t\tatomic64_inc(&chaos_soc_ctrl.dcvs_kicks);
\t\tmod_delayed_work(system_wq, &chaos_dcvs_decay_work, msecs_to_jiffies(45));
\t}}
\tmutex_unlock(&chaos_dcvs_lock);
}}
"""

# Self-heal legacy v1 DCVS injection if src/soc was not reset
_dcvs_p = os.path.join(S, "drivers/soc/qcom/dcvs/dcvs.c")
if os.path.exists(_dcvs_p):
    with open(_dcvs_p, encoding="utf-8", errors="surrogateescape", newline="") as _f:
        _ds = _f.read()
    if MARK in _ds and MARK_V2 not in _ds:
        _i0 = _ds.index(MARK)
        _end = "\t\tmod_delayed_work(system_wq, &chaos_dcvs_decay_work, msecs_to_jiffies(45));\n\t}\n\tmutex_unlock(&chaos_dcvs_lock);\n}\n"
        _ds = _ds[:_i0] + _ds[_ds.index(_end, _i0) + len(_end):]
        with open(_dcvs_p, "w", encoding="utf-8", errors="surrogateescape", newline="") as _f:
            _f.write(_ds)

_PAS_HEAD = '\t\tif (!node) {\n\t\t\tdev_err(adsp->dev, "missing shareable memory-region %d\\n", offset);\n\t\t\treturn -EINVAL;\n\t\t}\n\n'
_PAS_TAIL = "\t\tret = of_address_to_resource(node, 0, &r);\n"
_PAS_FOR = "\tfor (offset = 0; offset < adsp->region_assign_count; ++offset) {\n"
_GDSC = "\tif (sc->flags & ALWAYS_ON)\n\t\tsc->pd.flags |= GENPD_FLAG_ALWAYS_ON;\n"

for _edit in (
    ("drivers/soc/qcom/dcvs/dcvs.c", "#include <soc/qcom/dcvs.h>\n",
     "#include <soc/qcom/dcvs.h>\n#include <linux/workqueue.h>\n#include <linux/jiffies.h>\n#include <linux/chaos_soc.h>\n",
     "#include <linux/chaos_soc.h>"),
    ("drivers/soc/qcom/dcvs/dcvs.c", "static struct qcom_dcvs_data\t*dcvs_data;\n",
     "static struct qcom_dcvs_data\t*dcvs_data;\n" + DCVS_BODY, MARK_V2),
    ("drivers/soc/qcom/dcvs/dcvs.c", "\tdcvs_data->inited = true;\n",
     "\tdcvs_data->inited = true;\n\tWRITE_ONCE(chaos_dcvs_kick_fn, chaos_dcvs_apply_boost);\n",
     "WRITE_ONCE(chaos_dcvs_kick_fn, chaos_dcvs_apply_boost);"),
    ("drivers/clk/qcom/gdsc.c", _GDSC,
     "\tsc->pd.flags |= GENPD_FLAG_NO_STAY_ON;\t/* op13: 6.18 stay_on fix */\n" + _GDSC,
     "GENPD_FLAG_NO_STAY_ON"),
    ("drivers/remoteproc/qcom_q6v5_pas.c", _PAS_HEAD + _PAS_TAIL,
     _PAS_HEAD + "\t\tif (!of_device_is_available(node)) {\n\t\t\tof_node_put(node);\n\t\t\tcontinue;\n\t\t}\n\n" + _PAS_TAIL,
     "of_device_is_available(node)"),
    ("drivers/remoteproc/qcom_q6v5_pas.c", _PAS_FOR + "\t\tperm.vmid = QCOM_SCM_VMID_HLOS;\n",
     _PAS_FOR + "\t\tif (!adsp->region_assign_size[offset])\n\t\t\tcontinue;\n\t\tperm.vmid = QCOM_SCM_VMID_HLOS;\n",
     "if (!adsp->region_assign_size[offset])"),
    ("drivers/input/misc/qcom-hv-haptics.c",
     "#ifdef OPLUS_FEATURE_CHG_BASIC\n#undef dev_dbg\n#define dev_dbg dev_err\n#endif",
     "/* op13: dev_dbg stays debug (opt/soc_fix.py) */", "dev_dbg stays debug"),
    ("drivers/input/misc/qcom-hv-haptics.c",
     '\t\tdev_err(chip->dev, "aac fill time %d\\n", fill);',
     '\t\tdev_dbg(chip->dev, "aac fill time %d\\n", fill);',
     'dev_dbg(chip->dev, "aac fill time %d\\n", fill);'),
):
    edit_file(*_edit)

print(f"soc_fix: {applied} edits applied to {S}")
