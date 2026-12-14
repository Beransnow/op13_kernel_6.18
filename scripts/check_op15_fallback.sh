#!/bin/bash
# check_op15_fallback.sh [summary.txt]: the OnePlus drivers whose own (OnePlus 13) build failed in
# build_vendor.sh's first pass and that were then built from the OnePlus 15's 6.12 tree instead. That
# fallback does not fail the build, but a OnePlus 15 driver can disagree with the OnePlus 13's
# userspace (rmnet_shs' /proc/shs, test-78) or with the OnePlus 13's other drivers, and MODVERSIONS
# catches only the exported symbols' types, not a structure the two share otherwise. The ones below were
# compared one by one and are accepted; any other is an error. From walunt236/op13_kernel_6.18
# (ccc2731).
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
SUMMARY=${1:-$ROOT/out/vendor-log/summary.txt}
# the OnePlus 15's is the OnePlus 13's, ported to 6.12: kmsg_wb, last_boot_reason, kswapd_opt,
# proactive_compact. memleak_detect: built, but left out of the image (build_bootimg.sh). Not the
# Wi-Fi driver (qca_cld3_*) any more: the OnePlus 13's builds (scripts/vendor_fix618.py), and the
# OnePlus 15's is a newer qcacld than the OnePlus 13's firmware and Wi-Fi configuration were made
# for (suspected in the failed suspends of #5)
ACCEPTED="oplus_bsp_dfr_kmsg_wb oplus_bsp_dfr_last_boot_reason oplus_bsp_kswapd_opt oplus_bsp_proactive_compact
	oplus_bsp_memleak_detect"

[ -f "$SUMMARY" ] || { echo "check_op15_fallback: no $SUMMARY (build_vendor.sh did not run)"; exit 1; }
split=$(grep -n '^build_vendor: pass 1 built' "$SUMMARY" | head -1 | cut -d: -f1 || true)
[ -n "$split" ] || { echo "check_op15_fallback: no end of pass 1 in $SUMMARY"; exit 1; }
# failed in pass 1 (Bazel modules "FAILED (op13, ...", Makefile ones "FAILED (vendor/...")
failed1=$(head -n "$split" "$SUMMARY" | sed -nE 's/^build_vendor: ([^ :]+): FAILED .*/\1/p' | sort -u)
# built from the OnePlus 15's tree after pass 1
built15=$(tail -n +"$split" "$SUMMARY" | sed -nE 's/^build_vendor: ([^ :]+): built \(op15.*/\1/p' | sort -u)
# built again from the OnePlus 13's afterwards (a retry): not a fallback
built13=$(tail -n +"$split" "$SUMMARY" | grep -E '^build_vendor: [^ :]+: built \(' | grep -v ': built (op15' \
	| sed -nE 's/^build_vendor: ([^ :]+): built .*/\1/p' | sort -u)
fallback=$(comm -12 <(echo "$failed1") <(echo "$built15") | comm -23 - <(echo "$built13") || true)
bad=
for m in $fallback; do
	if [[ " $(echo $ACCEPTED) " == *" $m "* ]]; then
		echo "check_op15_fallback: $m: the OnePlus 15's (accepted)"
	else
		echo "::error::$m: the OnePlus 13's failed (out/vendor-log), the OnePlus 15's was built instead"
		bad="$bad $m"
	fi
done
[ -z "$bad" ] || exit 1
echo "check_op15_fallback: no unreviewed OnePlus 15 fallback"
