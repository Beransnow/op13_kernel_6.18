#!/usr/bin/env python3
"""soc_fix.py <soc> <kernel>: the SoC repo's 6.12 -> 6.18 fixes the reference port did not need
(it built canoe's module set for kalama; these are modules the OnePlus 13 loads). Run after the
reference's k618_fix618.py, on a fresh checkout each build. Idempotent."""

import os
import shutil
import subprocess
import sys

# files the SoC repo carries in a 6.12 copy where the kernel's own 6.18 one is the right source
FROM_KERNEL = [
    # the 6.12 copy's match callbacks take a non-const pointer (6.18's device_match_t: const void *)
    "drivers/hwmon/hwmon.c",
]

# (file, old, new)
EDITS = [
    # the OnePlus 13's alert slider (oplus_bsp_tri_key) registers as TRI_STATE_KEY_FOR_SEC too, a
    # client the OnePlus 13's own 6.6 header has after POGOPIN and the SM8850 one does not. Every user
    # of the enum (SoC, techpacks, OnePlus modules) is built from this header, so it is added here
    ("include/linux/soc/qcom/panel_event_notifier.h",
     "\tPANEL_EVENT_NOTIFIER_CLIENT_POGOPIN,\n",
     "\tPANEL_EVENT_NOTIFIER_CLIENT_POGOPIN,\n\tPANEL_EVENT_NOTIFIER_CLIENT_TRI_STATE_KEY_FOR_SEC,\n"),
    # nr_irqs is no longer exported in 6.18; irq_get_nr_irqs() is
    ("drivers/soc/qcom/gic_intr_routing.c", "i < nr_irqs;", "i < irq_get_nr_irqs();"),
    # the reference's key-manager step before the first wrapped key (ice.c, k618_ice_hwkm_setup) is
    # its 5.15 kalama driver's: the OnePlus 13's own qcom_ice and tmecom-intf have no such step
    # (tmecom-intf exports only tmecom_process_request / tmelog_process_request). On sun it blocked
    # every key (test-25, without tmecom-intf) and hung vold's first one (test-26, with it). Off,
    # with qcom_ice.k618_tpkey=1 to bring it back
    ("drivers/soc/qcom/ice.c",
     "static int k618_ice_hwkm_setup(struct qcom_ice *ice)\n{\n",
     "static bool k618_tpkey;\nmodule_param(k618_tpkey, bool, 0444);\n\n"
     "static int k618_ice_hwkm_setup(struct qcom_ice *ice)\n{\n\tif (!k618_tpkey)\n\t\treturn 0;\t/* op13: scripts/soc_fix.py */\n"),
    # sdhci-msm (stock first stage): the kernel's sdhci-cqhci.h, included first, pulls in the
    # kernel's cqhci.h, whose guard then hides the SoC's own (its cqhci_host_ops has
    # enhanced_strobe_mask, the kernel's does not) -- the SoC's first
    ("drivers/mmc/host/sdhci-msm.c",
     "#include \"drivers/mmc/host/sdhci-cqhci.h\"\n#include \"drivers/mmc/host/sdhci-pltfm.h\"\n#include \"cqhci.h\"\n",
     "#include \"cqhci.h\"\t/* op13: the SoC's, ahead of the kernel's (scripts/soc_fix.py) */\n"
     "#include \"drivers/mmc/host/sdhci-cqhci.h\"\n#include \"drivers/mmc/host/sdhci-pltfm.h\"\n"),
    # sdhci-msm: the host is device-managed since 6.16 (devm_mmc_alloc_host); sdhci_pltfm_free() is
    # gone and nothing is left to free (SoC build: "call to undeclared function 'sdhci_pltfm_free'")
    ("drivers/mmc/host/sdhci-msm.c",
     "\tsdhci_pltfm_free(pdev);\n",
     "\t/* op13: devm host (6.16+), nothing to free (scripts/soc_fix.py) */\n"),
    # the reference's Xiaomi UFS sysfs nodes (ufs-qcom-mi.c: ufs_monitor, ufscld, which Xiaomi's ROM
    # reads) do not belong on the OnePlus 13: out of the probe and remove of its storage driver
    ("drivers/ufs/host/ufs-qcom.c",
     "/* k618: the Xiaomi sysfs nodes (ufs_monitor, ufscld) the ROM reads; see that file */\n#include \"ufs-qcom-mi.c\"\n",
     "/* op13: no Xiaomi UFS nodes (scripts/soc_fix.py) */\n"),
    ("drivers/ufs/host/ufs-qcom.c",
     "\t/* k618: ufs_monitor now, ufscld once the async scan has found the device */\n"
     "\tk618_ufs_mi_probe(platform_get_drvdata(pdev));\n",
     "\t/* op13: no Xiaomi UFS nodes (scripts/soc_fix.py) */\n"),
    ("drivers/ufs/host/ufs-qcom.c", "\n\tk618_ufs_mi_remove(hba);\n\tufshcd_remove(hba);",
     "\n\tufshcd_remove(hba);\t/* op13: no Xiaomi UFS nodes */"),
    # a failed SPMI transaction: Qualcomm's copy adds a WARN_ON(1) backtrace to the error line. The
    # stock DT describes a PMIC at SID 0xd the OnePlus 13 does not have: its probe fails reading the
    # revision (-EIO, as on the stock kernel) and the backtrace came with it every boot (test-70).
    # The error line stays
    ("drivers/spmi/spmi-pmic-arb.c",
     "\t\t\t\t\t__func__, sid, addr, status, offset);\n\t\t\t\tWARN_ON(1);\n\t\t\t\treturn -EIO;\n",
     "\t\t\t\t\t__func__, sid, addr, status, offset);\n"
     "\t\t\t\t/* op13: the error line is enough (scripts/soc_fix.py) */\n\t\t\t\treturn -EIO;\n"),
    # an SMC that TrustZone parks on a wait queue: the thread waits until TrustZone wakes it, which
    # for si_core's ADCI thread (a thread lent to TrustZone) is whenever TrustZone has work for it --
    # possibly never. Uninterruptible, it was reported as hung every 2 minutes and kept the load
    # average 1 higher (test-70); TASK_IDLE is the same wait without either
    ("drivers/firmware/qcom/qcom_scm-smc.c",
     "\t\t\t\twait_for_completion(wq);\n\t\t\t\tfill_wq_resume_args(smc, smc_call_ctx);\n",
     "\t\t\t\twait_for_completion_state(wq, TASK_IDLE);\t/* op13 (scripts/soc_fix.py) */\n"
     "\t\t\t\tfill_wq_resume_args(smc, smc_call_ctx);\n"),
    # DMOF's per-CPU threads (cpudmof/N) wait for a request from its sysfs file, which may never
    # come, in TASK_KILLABLE: uninterruptible, so all eight sat in D, looked hung in every task dump
    # and kept the load average 8 higher (test-71). A kernel thread gets no SIGKILL, so TASK_IDLE
    # is the same wait without either
    ("drivers/soc/qcom/qti_dmof_scmi.c",
     "\t\twait_event_killable(fds->waitq[cpu], per_cpu(need_ack, cpu));\n",
     "\t\twait_event_idle(fds->waitq[cpu], per_cpu(need_ack, cpu));\t/* op13 (scripts/soc_fix.py) */\n"),
    # 6.18 LTS moved the Michael MIC (TKIP) from mac80211 into cfg80211: net/mac80211/michael.[ch]
    # are gone, net/wireless/michael-mic.c exports michael_mic() (include/linux/ieee80211.h), as the
    # kernel's own Makefiles build it. The SoC repo's lists of the two modules' sources follow (its
    # copies of the kernel files, and the modules' sources): "No rule to make target
    # 'net/mac80211/michael.o'" stopped every SoC module (test-72's first build)
    ("common_sources.bzl", '    "net/mac80211/michael.c",\n    "net/mac80211/michael.h",\n', ""),
    ("common_sources.bzl", '    "net/wireless/pmsr.c",\n',
     '    "net/wireless/michael-mic.c",\n    "net/wireless/pmsr.c",\n'),
    ("net/mac80211/modules.bzl",
     '            "net/mac80211/michael.c",\n            "net/mac80211/michael.h",\n', ""),
    ("net/wireless/modules.bzl", '            "net/wireless/pmsr.c",\n',
     '            "net/wireless/michael-mic.c",\n            "net/wireless/pmsr.c",\n'),
    # 6.18 LTS calls a domain's iotlb_sync only when the unmap's gather holds a range
    # (iommu_iotlb_sync(): iotlb_gather->start < end). Qualcomm's SMMU never adds one -- its page
    # tables clear the PTEs and leave the whole TLB flush to iotlb_sync -- so after 6.18.65 no unmap
    # was flushed: a reused IOVA still translated to its old page. IPA's mobile-data ring was read
    # through such a stale entry, its first TRE invalid, the channel in error as it started (test-72,
    # test-73: panic 12.6 s into boot). The unmapped range goes into the gather, and the flush runs
    # after every unmap again, as before 6.18.65
    ("drivers/iommu/arm/arm-smmu/arm-smmu.c",
     "\tret = ops->unmap_pages(ops, iova, pgsize, pgcount, gather);\n\tif (ret)\n",
     "\tret = ops->unmap_pages(ops, iova, pgsize, pgcount, gather);\n"
     "\tif (ret && gather)\t/* op13: so iommu_iotlb_sync() flushes (scripts/soc_fix.py) */\n"
     "\t\tiommu_iotlb_gather_add_range(gather, iova, ret);\n\tif (ret)\n"),
    # 6.18's blk-crypto calls the standard key type RAW
    ("drivers/mmc/host/cqhci-crypto.c", "profile->key_types_supported = BLK_CRYPTO_KEY_TYPE_STANDARD;",
     "profile->key_types_supported = BLK_CRYPTO_KEY_TYPE_RAW;"),
]

# files the generic 6.18 API rules (scripts/vendor_fix618.py) are run on: SoC modules the stock
# lists load that only those changes keep from building (const bin_attribute, devm_gpio_request)
VENDOR_FIX = ["drivers/soc/qcom/qfprom-sys.c", "drivers/spi/q2spi-msm-geni.c"]


def main(argv):
    soc, kernel = argv[1], argv[2]
    n = 0
    for rel in FROM_KERNEL:
        src, dst = os.path.join(kernel, rel), os.path.join(soc, rel)
        if open(src, "rb").read() != open(dst, "rb").read():
            shutil.copyfile(src, dst)
            n += 1
    for rel, old, new in EDITS:
        path = os.path.join(soc, rel)
        text = open(path, encoding="utf-8", errors="surrogateescape").read()
        # (made already: the new text is there; for a removal, the old text is gone)
        if new and new in text:
            continue
        if old in text:
            open(path, "w", encoding="utf-8", errors="surrogateescape", newline="").write(text.replace(old, new))
            n += 1
        elif new:
            print(f"soc_fix: {rel}: text to change not found", file=sys.stderr)
            return 1
    # the generic 6.18 API rules, on the files that need them only
    vf = [os.path.join(soc, rel) for rel in VENDOR_FIX if os.path.exists(os.path.join(soc, rel))]
    if vf:
        subprocess.run([sys.executable, "-I", os.path.join(os.path.dirname(os.path.abspath(__file__)),
                        "vendor_fix618.py")] + vf, check=True)
    print(f"soc_fix: {n} changes")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
