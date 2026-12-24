#!/usr/bin/env python3
"""Fork 构建期注入（opt/apply.sh 调用，幂等；--fetch-only 仅注入 fetch.sh）。"""
import os
import pathlib
import subprocess
import sys

if len(sys.argv) == 3 and sys.argv[1] == "--fetch-only":
    root = pathlib.Path(sys.argv[2]).resolve()
else:
    root = pathlib.Path(sys.argv[1]).resolve()

PARALLEL_STRIP_BLOCK = r'''# op13: parallel strip+sign（xargs -P，任一失败整体非零）
{
	declare -A _op13_seen=()
	while IFS= read -r -d '' f; do
		_op13_seen["${f##*/}"]="$f"
	done < <(find "$S" -name '*.ko' -print0
		for f in "$ROOT"/out/tpmods/*.ko "$ROOT"/out/oplusmods/*.ko "$ROOT"/out/extramods/*.ko "$ROOT"/out/vendormods/*.ko "$ROOT"/out/waltmods/*.ko "$B"/helpers/*.ko; do
			[ -f "$f" ] && printf '%s\0' "$f"
		done)
	printf '%s\0' "${_op13_seen[@]}"
} | K="$K" O="$O" xargs -0 -r -n1 -P "${J:-$(nproc)}" bash -c '
	f=$1
	[ -f "$f" ] || exit 0
	llvm-strip --strip-debug -o "$K/$(basename "$f")" "$f" || exit 1
	"$O/scripts/sign-file" sha256 "$O/certs/signing_key.pem" "$O/certs/signing_key.x509" "$K/$(basename "$f")" || exit 1
' _

'''

KSU_BLOCK = r'''# ---- op13 fork: KernelSU 内置 ----
KSU_SRC=$ROOT/src/KernelSU-LKM/kernel
[ -f "$KSU_SRC/Kbuild" ] || { echo "KernelSU: $KSU_SRC missing (scripts/fetch.sh)"; exit 1; }
ln -sfn ../../KernelSU-LKM/kernel "$C/drivers/kernelsu"
[ -f "$C/drivers/kernelsu/Kbuild" ] || { echo "KernelSU: drivers/kernelsu link broken"; exit 1; }
grep -q 'kernelsu/' "$C/drivers/Makefile" || printf '\nobj-$(CONFIG_KSU) += kernelsu/\n' >> "$C/drivers/Makefile"
grep -q 'source "drivers/kernelsu/Kconfig"' "$C/drivers/Kconfig" \
	|| sed -i '/^endmenu/i source "drivers/kernelsu/Kconfig"' "$C/drivers/Kconfig"
[ "$(grep -c 'source "drivers/kernelsu/Kconfig"' "$C/drivers/Kconfig")" = 1 ] \
	|| { echo "KernelSU: Kconfig edit failed"; exit 1; }
git -C "$ROOT/src/KernelSU-LKM" checkout -q -- kernel/runtime/ksud_integration.c
python3 -I "$ROOT/opt/ksu_rc.py" "$ROOT/src/KernelSU-LKM"
echo "KernelSU: tiann $(git -C "$ROOT/src/KernelSU-LKM" rev-parse --short HEAD) built in as drivers/kernelsu"

'''

FGETPRIORITY_URL = "https://github.com/aerath-stuff/fgetpriority.git"
FGETPRIORITY_SHA = "a02e9b38495a9e6fddc6452e6ea7fc273e871c67"

FGETPRIORITY_BLOCK = r'''# ---- op13 fork: fgetpriority 内置 ----
FGP_URL=https://github.com/aerath-stuff/fgetpriority.git
FGP_SRC=$ROOT/src/fgetpriority/kernel
if [ ! -f "$FGP_SRC/Kconfig" ]; then
	if [ -d "$ROOT/src/fgetpriority/.git" ]; then
		git -C "$ROOT/src/fgetpriority" fetch -q --depth 1 --no-tags --negotiation-tip=HEAD origin master \
			|| git -C "$ROOT/src/fgetpriority" fetch -q --depth 1 --no-tags origin master
		git -C "$ROOT/src/fgetpriority" -c advice.detachedHead=false checkout -q FETCH_HEAD
	else
		mkdir -p "$ROOT/src"
		git clone -q --depth 1 --no-tags --branch master "$FGP_URL" "$ROOT/src/fgetpriority"
	fi
fi
[ -f "$FGP_SRC/Kconfig" ] || { echo "fgetpriority: $FGP_SRC missing (scripts/fetch.sh / fallback clone)"; exit 1; }
ln -sfn ../../fgetpriority/kernel "$C/drivers/fgetpriority"
[ -f "$C/drivers/fgetpriority/Kconfig" ] || { echo "fgetpriority: drivers/fgetpriority link broken"; exit 1; }
grep -q 'obj-$(CONFIG_FGETPRIORITY) += fgetpriority/' "$C/drivers/Makefile" \
	|| printf '\nobj-$(CONFIG_FGETPRIORITY) += fgetpriority/\n' >> "$C/drivers/Makefile"
if ! grep -q 'source "drivers/fgetpriority/Kconfig"' "$C/drivers/Kconfig"; then
	n=$(grep -n '^endmenu' "$C/drivers/Kconfig" | tail -1 | cut -d: -f1)
	[ -n "$n" ] || { echo "fgetpriority: drivers/Kconfig endmenu missing"; exit 1; }
	sed -i "${n}i source \"drivers/fgetpriority/Kconfig\"" "$C/drivers/Kconfig"
fi
[ "$(grep -c 'source "drivers/fgetpriority/Kconfig"' "$C/drivers/Kconfig")" = 1 ] || { echo "fgetpriority: Kconfig edit failed"; exit 1; }
echo "fgetpriority: $(git -C "$ROOT/src/fgetpriority" rev-parse --short HEAD) as drivers/fgetpriority"

'''

CONFIG_FORK = r'''# ---- op13 fork: opt/gki.conf 开关 ----
OP13_ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
OP13_FORK_CONF=("$OP13_ROOT/opt/gki.conf")
[ "${OP13_MEMCOMP:-0}" = 1 ] && OP13_FORK_CONF+=("$OP13_ROOT/opt/memcomp/gki.conf")
_OP13_FW=3072
[ "${OP13_PGO:-off}" = csgen ] && _OP13_FW=4096
case "${OP13_LTO:-thin}" in
thin) printf -- '-d LTO_NONE\n-d LTO_CLANG_FULL\n-e LTO_CLANG_THIN\n' > "$O/../lto-gki.conf"; OP13_FORK_CONF+=("$O/../lto-gki.conf") ;;
full) printf -- "-d LTO_NONE\n-d LTO_CLANG_THIN\n-e LTO_CLANG_FULL\n--set-val FRAME_WARN ${_OP13_FW}\n" > "$O/../lto-gki.conf"; OP13_FORK_CONF+=("$O/../lto-gki.conf") ;;
none) printf -- '-e LTO_NONE\n-d LTO_CLANG_THIN\n-d LTO_CLANG_FULL\n' > "$O/../lto-gki.conf"; OP13_FORK_CONF+=("$O/../lto-gki.conf") ;;
*) echo "config_gki: invalid OP13_LTO=${OP13_LTO}"; exit 1 ;;
esac
case "${OP13_PGO:-off}" in
gen|csgen) printf -- '-e PGO_CLANG\n-d AUTOFDO_CLANG\n' > "$O/../pgo-gki.conf"; OP13_FORK_CONF+=("$O/../pgo-gki.conf") ;;
use) printf -- '-d PGO_CLANG\n-d AUTOFDO_CLANG\n' > "$O/../pgo-gki.conf"; OP13_FORK_CONF+=("$O/../pgo-gki.conf") ;;
esac
OP13_FORK_SW=$(cat "${OP13_FORK_CONF[@]}" | grep -vE '^[[:space:]]*(#|$)' | tr '\n' ' ')
[ -n "$OP13_FORK_SW" ] && $C/scripts/config --file "$O/.config" $OP13_FORK_SW
'''

PERF_MEMCOMP = r'''# ---- op13 fork: 过滤与 fork 互斥的 perf/gki.conf 开关 ----
OP13_PERF_CONF=$ROOT/perf/gki.conf
OP13_DAMON_OFF=0
OP13_KFENCE_OFF=0
OP13_RUST_BINDER=0
grep -qx -- '-d DAMON' "$ROOT/opt/gki.conf" 2>/dev/null && OP13_DAMON_OFF=1
grep -qx -- '-d KFENCE' "$ROOT/opt/gki.conf" 2>/dev/null && OP13_KFENCE_OFF=1
grep -qx -- '-e ANDROID_BINDER_IPC_RUST' "$ROOT/opt/gki.conf" 2>/dev/null && OP13_RUST_BINDER=1
if [ "${OP13_MEMCOMP:-0}" = 1 ] || [ "${OP13_PGO:-off}" != off ] || [ "$OP13_DAMON_OFF" = 1 ] || [ "$OP13_KFENCE_OFF" = 1 ] || [ "$OP13_RUST_BINDER" = 1 ]; then
	OP13_PERF_CONF=$O/../perf-gki.filtered.conf
	cp "$ROOT/perf/gki.conf" "$OP13_PERF_CONF"
	if [ "${OP13_MEMCOMP:-0}" = 1 ]; then
		grep -vE '^[[:space:]]*-[-a-z]+[[:space:]]+ZRAM_' "$OP13_PERF_CONF" > "$OP13_PERF_CONF.tmp"
		mv "$OP13_PERF_CONF.tmp" "$OP13_PERF_CONF"
		echo "config_gki: memcomp: perf/gki.conf without its zram switches"
	fi
	if [ "${OP13_PGO:-off}" != off ]; then
		grep -vE '^[[:space:]]*-[-a-z]+[[:space:]]+AUTOFDO_CLANG([[:space:]]|$)' "$OP13_PERF_CONF" > "$OP13_PERF_CONF.tmp"
		mv "$OP13_PERF_CONF.tmp" "$OP13_PERF_CONF"
		echo "config_gki: PGO ($OP13_PGO): perf/gki.conf without AUTOFDO_CLANG"
	fi
	if [ "$OP13_DAMON_OFF" = 1 ]; then
		grep -vE '^[[:space:]]*-[-a-z]+[[:space:]]+DAMON(_RECLAIM|_LRU_SORT)?([[:space:]]|$)' "$OP13_PERF_CONF" > "$OP13_PERF_CONF.tmp"
		mv "$OP13_PERF_CONF.tmp" "$OP13_PERF_CONF"
		echo "config_gki: DAMON off in opt/gki.conf: perf/gki.conf without its DAMON_* switches"
	fi
	if [ "$OP13_KFENCE_OFF" = 1 ]; then
		grep -vE '^[[:space:]]*-[-a-z]+[[:space:]]+KFENCE_' "$OP13_PERF_CONF" > "$OP13_PERF_CONF.tmp"
		mv "$OP13_PERF_CONF.tmp" "$OP13_PERF_CONF"
		echo "config_gki: KFENCE off in opt/gki.conf: perf/gki.conf without its KFENCE_* switches"
	fi
	if [ "$OP13_RUST_BINDER" = 1 ]; then
		grep -vE '^[[:space:]]*-[-a-z]+[[:space:]]+ANDROID_BINDER_IPC_RUST([[:space:]]|$)' "$OP13_PERF_CONF" > "$OP13_PERF_CONF.tmp"
		mv "$OP13_PERF_CONF.tmp" "$OP13_PERF_CONF"
		echo "config_gki: Rust Binder on in opt/gki.conf: perf/gki.conf without -d ANDROID_BINDER_IPC_RUST"
	fi
fi
'''

CONFIG_FORK_CHECK = r'''# ---- op13 fork: opt/gki.conf 关掉了 GENDWARFKSYMS（ThinLTO），上游的必开检查里去掉它（opt/apply.sh 注入）----
grep -qx -- '-d GENDWARFKSYMS' "$OP13_ROOT/opt/gki.conf" && CHECK=$(echo " $CHECK " | sed -e 's/ GENDWARFKSYMS / /')
'''

THINLTO_BLOCK = r'''# ---- op13 fork: LTO 链接参数 ----
if [ "${OP13_LTO:-thin}" != none ]; then
	python3 -I "$ROOT/opt/thinlto.py" "$C"
fi
if [ "${OP13_MEMCOMP:-0}" = 1 ]; then
	for p in "$ROOT"/opt/memcomp/*.patch; do
		git -C "$C" apply "$p" || { echo "memcomp: $(basename "$p") does not apply"; exit 1; }
	done
	grep -q '^config MEMCOMP$' "$C/mm/Kconfig" || { echo "memcomp: mm/Kconfig has no MEMCOMP"; exit 1; }
	echo "memcomp: $(ls "$ROOT"/opt/memcomp/*.patch | wc -l) patches applied to src/common"
fi
if [ "${PERF:-1}" = 1 ] && ls "$ROOT"/opt/patches/*.patch >/dev/null 2>&1; then
	for p in "$ROOT"/opt/patches/*.patch; do
		git -C "$C" apply "$p" || { echo "patches: $(basename "$p") does not apply"; exit 1; }
	done
	echo "patches: $(ls "$ROOT"/opt/patches/*.patch | wc -l) patches applied to src/common"
fi
if [ "${OP13_PGO:-off}" = use ] || [ "${OP13_PGO:-off}" = csgen ]; then
	python3 -I "$ROOT/opt/pgo.py" "$C" || exit 1
fi
python3 -I "$ROOT/opt/common_fix.py" "$C"

'''

CONFIG_FORK_TAIL = r'''
# ---- op13 fork: opt/gki.conf 开关生效断言（opt/apply.sh 注入）----
while read -r _op _name _val; do
    [ -z "${_op:-}" ] && continue
    case "$_op" in
        -e) grep -q "^CONFIG_${_name}=y" "$O/.config" || { echo "config_gki: CONFIG_${_name} (opt/gki.conf) did not take"; exit 1; } ;;
        -m) grep -q "^CONFIG_${_name}=m" "$O/.config" || { echo "config_gki: CONFIG_${_name}=m (opt/gki.conf) did not take"; exit 1; } ;;
        -d) ! grep -qE "^CONFIG_${_name}=[ym]" "$O/.config" || { echo "config_gki: CONFIG_${_name} (opt/gki.conf) not disabled"; exit 1; } ;;
        --set-val) grep -q "^CONFIG_${_name}=${_val}$" "$O/.config" || { echo "config_gki: CONFIG_${_name}=${_val} (opt/gki.conf) did not take"; exit 1; } ;;
        --set-str) grep -q "^CONFIG_${_name}=\"${_val}\"$" "$O/.config" || { echo "config_gki: CONFIG_${_name}=\"${_val}\" (opt/gki.conf) did not take"; exit 1; } ;;
    esac
done < <(cat "${OP13_FORK_CONF[@]}" | grep -vE '^[[:space:]]*(#|$)')
echo "config_gki: ${OP13_FORK_CONF[*]##*/opt/}: $(cat "${OP13_FORK_CONF[@]}" | grep -cvE '^[[:space:]]*(#|$)') fork switches ok"
'''

VENDOR_BLOCK = r'''# ---- Phase 0.5: 提前标记 opt/mods-drop.txt 死模块为已存在，避免白编（opt/apply.sh 注入）----
OP13_VENDOR_DROP="__DROP__"
for d in $OP13_VENDOR_DROP; do
    : > "$HAVE/$d.ko"
    echo "build_vendor: opt 跳过死模块编译 $d.ko"
done

'''

SG_DROP_BLOCK = r'''for d in $OP13_VENDOR_DROP; do
	sed -i "/^$d\$/d" "$W/sg-held.txt"
done
'''

VENDOR_CACHE_HEAD = r'''# ---- op13: vendor-prep-cache ----
VPCACHE=/home/dev/k618/vendor-prep-cache
if [ "${OP13_NO_VENDOR_CACHE:-0}" = "1" ]; then
	echo "[opt] vendor-prep-cache 已禁用（OP13_NO_VENDOR_CACHE=1）"
else
	mkdir -p "$VPCACHE"
fi
vp_key() {
	local h="v3" r rev f
	for r in "$ROOT/src/mods8750" "$ROOT/src/mods8850" "$ROOT/src/touch-drivers" "$ROOT/src/msm8750" "$ROOT/src/soc"; do
		rev=$(git -C "$r" rev-parse HEAD 2>/dev/null) || return 1
		h="$h$rev"
	done
	for f in "$ROOT/scripts/build_vendor.sh" "$ROOT/scripts/bzl_eval.py" "$ROOT/scripts/vendor_fix618.py" \
		"$ROOT/scripts/par_fix618.py" "$ROOT/scripts/oplus_fix.py" "$ROOT/scripts/tp_fix.py" \
		"$ROOT/scripts/env.sh" "$REF/k618_fix618.py" "$REF/k618_tp_fix.py" \
		"$ROOT/device/op13/oplus-features.config" "$ROOT/out/soc-kconfig/.config" "$ROOT/opt/vendor_fix.py" \
		"$ROOT/scripts/vendor_fix.py"; do
		[ -f "$f" ] || continue
		h="$h$(sha256sum "$f" | cut -d' ' -f1)"
	done
	printf '%s' "$h$ROOT" | sha256sum | cut -c1-16
}
vp_restore() {
	local P=$1 name=$2 c="$VPCACHE/$2"
	[ "${OP13_NO_VENDOR_CACHE:-0}" = "1" ] && return 1
	[ -f "$c/.ready" ] || return 1
	rm -rf "$P"
	cp -al "$c" "$P" || return 1
	rm -f "$P/.ready"
	vp_unlink_kbuild "$P"
	echo "[opt] vendor-prep-cache HIT $name ($(du -sh "$c" 2>/dev/null | cut -f1))"
}
vp_unlink_kbuild() {
	find "$1/tree" -type f -name 'Kbuild' -links +1 -exec sh -c 'for kf; do cp -p "$kf" "$kf.op13tmp" && mv -f "$kf.op13tmp" "$kf"; done' _ {} +
}
vp_save() {
	local P=$1 name=$2 c="$VPCACHE/$2" old
	[ "${OP13_NO_VENDOR_CACHE:-0}" = "1" ] && return 0
	rm -rf "$c.tmp.$$"
	cp -al "$P" "$c.tmp.$$" || { rm -rf "$c.tmp.$$"; echo "[opt] vendor-prep-cache: 保存失败，忽略"; return 0; }
	touch "$c.tmp.$$/.ready"
	rm -rf "$c"
	mv "$c.tmp.$$" "$c"
	vp_unlink_kbuild "$P"
	for old in "$VPCACHE"/"${name%%-*}"-*; do
		if [ -d "$old" ] && [ "$old" != "$c" ]; then
			rm -rf "$old"
		fi
	done
	echo "[opt] vendor-prep-cache SAVE $name ($(du -sh "$c" | cut -f1))"
}
VK1=$(vp_key 2>/dev/null || true)
if [ -n "$VK1" ] && vp_restore "$P1" "op13-$VK1"; then
	:
else
	rm -rf "$P1"
'''

VENDOR_CACHE_TAIL = r'''	python3 -I "$ROOT/opt/vendor_fix.py" "$P1/tree"
	if [ -n "$VK1" ]; then
		vp_save "$P1" "op13-$VK1"
	fi
fi
op13_fix_ok=1
while IFS='|' read -r _rel _want; do
	[ -n "$_rel" ] || continue
	_f=$P1/tree/$_rel
	if [ ! -f "$_f" ]; then
		echo "build_vendor: opt 修复检查：op13 树里没有 $_rel"; op13_fix_ok=; continue
	fi
	case $_want in
	!*) ! grep -qF -- "${_want#!}" "$_f" || { echo "build_vendor: opt 修复未生效：$_rel 仍含 '${_want#!}'"; op13_fix_ok=; } ;;
	*) grep -qF -- "$_want" "$_f" || { echo "build_vendor: opt 修复未生效：$_rel 缺 '$_want'"; op13_fix_ok=; } ;;
	esac
done <<'OP13FIX'
vendor/qcom/opensource/dataipa/drivers/platform/msm/gsi/gsi.c|if (ch->props.err_cb)
vendor/qcom/opensource/dataipa/drivers/platform/msm/gsi/gsi.c|if (ev->props.err_cb)
vendor/qcom/opensource/display-drivers/oplus/SM8750/oplus_display_panel_cmd.c|op13: rate-limited
vendor/oplus/kernel/mm/mm_osvelte/lowmem-dbg.c|op13 fork: 6.18 Rust ashmem private_data
vendor/oplus/kernel/mm/mm_osvelte/proc-memstat.c|op13 fork: 6.18 Rust ashmem private_data
vendor/oplus/kernel/cpu/cpufreq_bouncing/cpufreq_bouncing.c|chaos-gate: cpufreq_bouncing header
vendor/oplus/kernel/cpu/cpufreq_bouncing/cpufreq_bouncing.c|chaos-gate: cpufreq_bouncing cb_update
vendor/oplus/kernel/cpu/cpufreq_bouncing/cpufreq_bouncing.c|chaos-gate: cpufreq_bouncing qos_work
vendor/oplus/kernel/cpu/cpufreq_bouncing/cpufreq_bouncing.c|chaos-gate: cpufreq_bouncing scx hook
vendor/oplus/kernel/cpu/sched/frame_boost/frame_group.c|chaos-gate: frame_group policy_util
vendor/oplus/kernel/cpu/sched/frame_boost/frame_group.c|chaos-gate: frame_group def_update
vendor/oplus/kernel/cpu/sched/frame_boost/frame_group.c|chaos-gate: frame_group sf_update
vendor/oplus/kernel/cpu/sched/frame_boost/frame_group.c|chaos-gate: frame_group input_update
vendor/oplus/kernel/cpu/sched/frame_boost/frame_group.c|chaos-gate: frame_group ed_hook
vendor/oplus/kernel/cpu/sched/frame_boost/cfbt_boost.c|chaos-gate: cfbt notify_update_freq
vendor/oplus/kernel/cpu/sched/frame_boost/cfbt_boost.c|chaos-gate: cfbt select_task_rq
vendor/oplus/kernel/cpu/sched/sched_assist/sa_balance.c|chaos-gate: sa_balance tick
vendor/oplus/kernel/cpu/sched/sched_assist/sa_balance.c|chaos-gate: sa_balance newidle
vendor/oplus/kernel/cpu/sched/sched_assist/sa_fair.c|chaos-gate: sa_fair replace_next
vendor/oplus/kernel/cpu/sched/sched_assist/sa_fair.c|chaos-gate: sa_fair check_preempt
vendor/oplus/kernel/cpu/sched/sched_assist/sa_fair.c|chaos-gate: sa_fair can_migrate
vendor/oplus/kernel/cpu/sched/sched_assist/sched_assist.c|chaos-sensor: sched_assist task hint
vendor/oplus/kernel/cpu/sched/sched_assist/sched_assist.c|chaos-sensor: sched_assist register
vendor/oplus/kernel/cpu/sched/frame_boost/frame_group.c|chaos-sensor: frame_group hint
vendor/oplus/kernel/cpu/sched/frame_boost/frame_group.c|chaos-sensor: frame_group register
vendor/oplus/kernel/synchronize/sched_assist_locking.c|chaos-gate: sched_assist_locking header
vendor/oplus/kernel/synchronize/sched_assist_locking.c|chaos-gate: sched_assist_locking time
vendor/qcom/opensource/graphics-kernel/governor_msm_adreno_tz.c|chaos-soc kgsl lookahead
vendor/qcom/opensource/wlan/qcacld-3.0/core/hdd/inc/wlan_hdd_main.h|wdev->wiphy fallback
vendor/qcom/opensource/dataipa/drivers/platform/msm/gsi/gsi.c|error instead of BUG
vendor/oplus/kernel/charger/v2/charger_ic/oplus_hal_adsp.c|op13_fw_usb_type(resp_msg->value) : resp_msg->value;
vendor/qcom/opensource/securemsm-kernel/smcinvoke/compat/smcinvoke.c|pr_debug("%s: invalid scenario\n", __func__);
OP13FIX
[ -n "$op13_fix_ok" ] || { echo "build_vendor: opt 修复检查失败（见上），中止"; exit 1; }
echo "build_vendor: opt 修复检查通过（op13 树）"
if ! grep -qx "qca_cld3_peach_v2" "$ROOT/opt/mods-drop.txt" 2>/dev/null; then
	: > "$HAVE/qca_cld3_peach_v2.ko"
	OP13_PEACH_SKIP=1
fi
__BUILD__
if [ -n "${OP13_PEACH_SKIP:-}" ]; then
	rm -f "$HAVE/qca_cld3_peach_v2.ko"
fi'''

VENDOR_CACHE_P2 = r'''VK2=$(vp_key 2>/dev/null || true)
if [ -n "$VK2" ] && vp_restore "$P2" "op15-$VK2"; then
	:
else
	rm -rf "$P2"
	prepare "$P2" "$ROOT/src/mods8850" 6.12
	python3 -I "$ROOT/scripts/vendor_fix.py" --only qcacld "$P2/tree"
	if [ -n "$VK2" ]; then
		vp_save "$P2" "op15-$VK2"
	fi
fi
'''

DROPPED_BLOCK = '''# ---- op13 fork: opt/mods-drop.txt 模块裁剪（opt/apply.sh 注入；并入上游的 DROP 列表）----
OP13_MODS_DROP="__DROP__"
_op13_saved=0
for d in $OP13_MODS_DROP; do
    [ -e "$K/$d.ko" ] || continue
    _op13_sz=$(stat -c %s "$K/$d.ko")
    _op13_saved=$((_op13_saved + _op13_sz))
    echo "build_bootimg: opt 裁剪 $d.ko ($_op13_sz B)"
done
echo "build_bootimg: opt 裁剪合计 ${_op13_saved} B"
DROP="$DROP $OP13_MODS_DROP"
'''

TS_ENV_BLOCK = r'''# op13 fork: freeze KBUILD_BUILD_TIMESTAMP
if [ -z "${KBUILD_BUILD_TIMESTAMP:-}" ]; then
	_OP13_TS_FILE="$O/../.build_timestamp"
	if [ -s "$_OP13_TS_FILE" ]; then
		KBUILD_BUILD_TIMESTAMP=$(cat "$_OP13_TS_FILE")
	else
		KBUILD_BUILD_TIMESTAMP=$(LC_ALL=C date -u)
		mkdir -p "$O/.."
		printf '%s\n' "$KBUILD_BUILD_TIMESTAMP" > "$_OP13_TS_FILE"
	fi
fi
export KBUILD_BUILD_TIMESTAMP'''

BUILD_GKI_TS_AFTER = r'''# op13 fork: refresh one KBUILD_BUILD_TIMESTAMP for this GKI build (opt/apply_inject.py)
if [ -n "$_OP13_TS_OVERRIDE" ]; then
	KBUILD_BUILD_TIMESTAMP=$_OP13_TS_OVERRIDE
else
	KBUILD_BUILD_TIMESTAMP=$(LC_ALL=C date -u)
fi
export KBUILD_BUILD_TIMESTAMP
if [ -z "${OP13_SYM_ORDER:-}" ] && [ -f "$ROOT/opt/pgo/hot_syms.order" ]; then
	export OP13_SYM_ORDER="$ROOT/opt/pgo/hot_syms.order"
fi
mkdir -p "$O/.."
printf '%s\n' "$KBUILD_BUILD_TIMESTAMP" > "$O/../.build_timestamp"
'''

CONFIG_CMDLINE_FREEZE = r'''
# ---- op13 fork: final CMDLINE and RD_ZSTD frozen ----
_OP13_RAMOOPS="op13_ramoops=0x240000@0x880000000 ramoops.mem_address=0x880000000 ramoops.mem_size=0x240000 ramoops.console_size=0x40000 ramoops.pmsg_size=0x200000 ramoops.record_size=0 ramoops.ftrace_size=0 ramoops.mem_type=0 ramoops.ecc=0"
_OP13_RAMOOPS="$_OP13_RAMOOPS loglevel=7"
_OP13_RAMOOPS="$_OP13_RAMOOPS ramoops.console_pin=98304"
_OP13_CMDLINE_BASE="printk.devkmsg=on log_buf_len=16M sysctl.kernel.panic_on_oops=0 panic=5 initcall_blacklist=qcom_geni_serial_init android_arch_task_struct_size=1024 sched_proxy_exec=0 erofs.reserved_pages=64 restrict_cma_redirect=false sysctl.kernel.sched_util_clamp_min_rt_default=0 fw_devlink=on"
if [ "${OP13_PERF:-1}" = 1 ]; then _OP13_CMDLINE_BASE="$_OP13_CMDLINE_BASE kasan=off hardened_usercopy=off"; fi
if [ "${OP13_LOGGER:-0}" = 1 ]; then _OP13_CMDLINE_BASE="$_OP13_CMDLINE_BASE $_OP13_RAMOOPS"; fi
_OP13_CMDLINE_FULL="op13_modload_tolerate=1 driver_async_probe=synaptics_tcm_spi,synaptics_tcm_hbp oplus_bsp_synaptics_tcm2.async_probe=1 msm_drm.k618_bl_level=1433 $_OP13_CMDLINE_BASE"
if [ "${OP13_LOGGER:-0}" = 1 ]; then _OP13_CMDLINE_FULL="op13_deadline=60 op13_hold_reboot=1 $_OP13_CMDLINE_FULL panic=0"; fi
_OP13_CMDLINE_FULL=${CMDLINE:-$_OP13_CMDLINE_FULL}
_OP13_GKI_CMDLINE=$(sed -n 's/^CONFIG_CMDLINE="\(.*\)"$/\1/p' "$O/.config")
_OP13_CMDLINE_FINAL="$_OP13_GKI_CMDLINE $_OP13_CMDLINE_FULL"
$C/scripts/config --file "$O/.config" -e RD_ZSTD --set-str CMDLINE "$_OP13_CMDLINE_FINAL"
$M olddefconfig >> "$O/../gki-config.log" 2>&1
grep -qxF "CONFIG_CMDLINE=\"$_OP13_CMDLINE_FINAL\"" "$O/.config" \
    || { echo "config_gki: final CONFIG_CMDLINE did not take"; exit 1; }
grep -q '^CONFIG_RD_ZSTD=y' "$O/.config" \
    || { echo "config_gki: CONFIG_RD_ZSTD did not take"; exit 1; }
grep -q '^CONFIG_INITRAMFS_SOURCE=""$' "$O/.config" \
    || { echo "config_gki: CONFIG_INITRAMFS_SOURCE is not empty"; exit 1; }
echo "config_gki: final CMDLINE (OP13_LOGGER=${OP13_LOGGER:-0}) and RD_ZSTD frozen"
'''


def read(rel):
    with open(root / rel, "r", encoding="utf-8", newline="") as f:
        return f.read()


def write(rel, text):
    with open(root / rel, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)


def mods_drop():
    files = [root / "opt" / "mods-drop.txt"]
    if os.environ.get("OP13_MEMCOMP", "0") == "1":
        files.append(root / "opt" / "memcomp" / "mods-drop.txt")
    if os.environ.get("OP13_PGO", "off") != "off":
        files.append(root / "opt" / "pgo" / "mods-drop.txt")
    return [ln.strip() for f in files for ln in f.read_text(encoding="utf-8").split("\n")
            if ln.strip() and not ln.strip().startswith("#")]


def patch_fetch_sh():
    rel = "scripts/fetch.sh"
    s = read(rel)
    if "# op13 fork: fgetpriority" in s:
        return
    anchor = ")\n\nfetch() {\n"
    if s.count(anchor) != 1:
        raise SystemExit("[opt] fetch.sh: INPUTS end anchor count != 1")
    block = (
        "\t# op13 fork: fgetpriority（aerath-stuff/fgetpriority，GPL-2.0）内置 drivers/fgetpriority；\n"
        "\t# opt/apply_inject.py 注入；opt/pins.conf 可跟 master，此处必须是 40 位 SHA 供 pins.py/check_pins 解析\n"
        f"\t\"src/fgetpriority|{FGETPRIORITY_URL}|{FGETPRIORITY_SHA}\"\n"
    )
    s = s.replace(anchor, block + anchor, 1)
    if s.count("src/fgetpriority|") != 1:
        raise SystemExit("[opt] fetch.sh: fgetpriority input anchor count != 1")
    write(rel, s)
    print("[opt] fetch.sh: 注入 src/fgetpriority（40 位 SHA / pins.py 可解析）")


def patch_env_sh():
    rel = "scripts/env.sh"
    s = read(rel)
    changed = False
    old = 'export KBUILD_BUILD_TIMESTAMP="Sat Nov 21 00:00:00 UTC 2026"'
    prev = 'export KBUILD_BUILD_TIMESTAMP="$(LC_ALL=C date -u)"'
    if "op13 fork: freeze KBUILD_BUILD_TIMESTAMP" not in s:
        if old in s or prev in s:
            s = s.replace(old if old in s else prev, TS_ENV_BLOCK, 1)
            changed = True
            print("[opt] env.sh: KBUILD_BUILD_TIMESTAMP -> per-build frozen timestamp")
        else:
            raise SystemExit("[opt] env.sh: 未找到 KBUILD_BUILD_TIMESTAMP")
    old_id = 'export KBUILD_BUILD_HOST=build-host KBUILD_BUILD_USER=build-user KBUILD_BUILD_VERSION=1'
    new_id = 'export KBUILD_BUILD_HOST="ubuntu-build" KBUILD_BUILD_USER="OnePlus" KBUILD_BUILD_VERSION=1'
    if old_id in s:
        s = s.replace(old_id, new_id, 1)
        changed = True
        print("[opt] env.sh: KBUILD_BUILD_HOST/USER -> ubuntu-build/OnePlus")
    elif new_id not in s:
        raise SystemExit("[opt] env.sh: 未找到 KBUILD_BUILD_HOST/USER 行")
    afdo = 'if [ "${OP13_PERF:-1}" = 1 ]; then AFDO=(CLANG_AUTOFDO_PROFILE="$ROOT/perf/kernel.afdo"); fi'
    pgo = ('# op13 fork: 插桩 PGO（workflow 的 pgo 输入）：gen/use 都不用 AutoFDO 的 kernel.afdo\n'
           'if [ "${OP13_PGO:-off}" != off ]; then AFDO=(); fi\n')
    if "op13 fork: 插桩 PGO" not in s:
        if afdo not in s:
            raise SystemExit("[opt] env.sh: 未找到 AFDO 行")
        s = s.replace(afdo, afdo + "\n" + pgo, 1)
        changed = True
        print("[opt] env.sh: PGO 模式清空 AutoFDO 的 AFDO")
    if changed:
        write(rel, s)


def patch_config_gki():
    rel = "tools/config_gki.sh"
    s = read(rel)
    old_kn = "KNAME=-palaziks.ShiftPorts"
    new_kn = 'KNAME="-${KERNEL_SUFFIX:-oneplus13-4k-aosp17}"'
    if old_kn in s:
        s = s.replace(old_kn, new_kn, 1)
        print("[opt] config_gki.sh: KNAME 动态化（kernel_suffix）")
    elif new_kn not in s:
        raise SystemExit("[opt] config_gki.sh: 未找到 KNAME 行")
    if "op13 fork: opt/gki.conf 开关" not in s:
        anchor = '$M olddefconfig >> "$O/../gki-config.log" 2>&1\n'
        if s.count(anchor) != 1:
            raise SystemExit("[opt] config_gki.sh: olddefconfig 锚点 count != 1")
        s = s.replace(anchor, CONFIG_FORK + anchor, 1)
        s = s.rstrip("\n") + "\n" + CONFIG_FORK_TAIL
        print("[opt] config_gki.sh: 注入 opt/gki.conf 开关与断言")
    if "OP13_PERF_CONF" not in s:
        anchor = "PERF=${OP13_PERF:-1}\n"
        if s.count(anchor) != 1 or s.count('"$ROOT/perf/gki.conf"') < 2:
            raise SystemExit("[opt] config_gki.sh: perf/gki.conf 锚点不符")
        s = s.replace('"$ROOT/perf/gki.conf"', '"$OP13_PERF_CONF"').replace(anchor, PERF_MEMCOMP + anchor, 1)
        print("[opt] config_gki.sh: memcomp 时 perf/gki.conf 去掉 zram 开关")
    if "opt/gki.conf 关掉了 GENDWARFKSYMS" not in s:
        anchor = "for c in $CHECK; do\n"
        if s.count(anchor) != 1:
            raise SystemExit("[opt] config_gki.sh: CHECK 循环锚点 count != 1")
        s = s.replace(anchor, CONFIG_FORK_CHECK + anchor, 1)
        print("[opt] config_gki.sh: 必开检查随 opt/gki.conf 去掉 GENDWARFKSYMS（ThinLTO）")
    if "op13 fork: final CMDLINE and RD_ZSTD frozen" not in s:
        s = s.rstrip("\n") + "\n" + CONFIG_CMDLINE_FREEZE
        print("[opt] config_gki.sh: 提前冻结最终 CONFIG_CMDLINE 与 CONFIG_RD_ZSTD")
    write(rel, s)


def patch_build_gki():
    rel = "scripts/build_gki.sh"
    s = read(rel)
    if "op13 fork: refresh one KBUILD_BUILD_TIMESTAMP" not in s:
        anchor = '. "$(dirname "$0")/env.sh"\n'
        if s.count(anchor) != 1:
            raise SystemExit("[opt] build_gki.sh: env.sh source anchor count != 1")
        s = s.replace(
            anchor,
            '_OP13_TS_OVERRIDE=${KBUILD_BUILD_TIMESTAMP:-}\n' + anchor + BUILD_GKI_TS_AFTER,
            1,
        )
        print("[opt] build_gki.sh: 每次 GKI 构建刷新 out/.build_timestamp")
    if "_OP13_WANT_SFX" not in s:
        lines = s.split("\n")
        i = None
        for k, ln in enumerate(lines):
            if "ShiftPorts$" in ln and "grep -qE" in ln:
                i = k
                break
        if i is None:
            raise SystemExit("[opt] build_gki.sh: 未找到 kernel release 断言")
        if "build_gki: kernel release is" not in lines[i + 1]:
            raise SystemExit("[opt] build_gki.sh: 未找到 kernel release 断言续行")
        lines[i:i + 2] = [
            '_OP13_KREL=$(cat "$O/include/config/kernel.release")',
            '_OP13_WANT_SFX="${KERNEL_SUFFIX:-oneplus13-4k-aosp17}"',
            'case "$_OP13_KREL" in',
            '\t6.18.*-"$_OP13_WANT_SFX") ;;',
            '\t*) echo "build_gki: kernel release is $_OP13_KREL (want 6.18.*-$_OP13_WANT_SFX)"; exit 1 ;;',
            'esac',
        ]
        s = "\n".join(lines)
        print("[opt] build_gki.sh: kernel release 校验改为 kernel_suffix 动态匹配")
    write(rel, s)


def patch_prep_common():
    rel = "tools/prep_common.sh"
    s = read(rel)
    anchor = "# built-in initramfs (our module layer) unpacked after the bootloader's ramdisks, so it wins"
    if s.count(anchor) != 1:
        raise SystemExit("[opt] prep_common.sh: built-in initramfs 注释锚点 count != 1")
    ins = ""
    if "op13 fork: LTO 链接参数" not in s:
        # 必须在上游 perf_tune.py 之后：两者都改 src/common 的 Makefile，各自的锚点互不重叠
        if s.find("tools/perf_tune.py\" \"$C\"") > s.find(anchor):
            raise SystemExit("[opt] prep_common.sh: perf_tune.py 调用不在 built-in initramfs 锚点之前")
        ins += THINLTO_BLOCK
        print("[opt] prep_common.sh: 注入 LTO 链接参数（opt/thinlto.py）")
    if "op13 fork: KernelSU 内置" not in s:
        ins += KSU_BLOCK
        print("[opt] prep_common.sh: 注入内置 KernelSU（src/KernelSU-LKM）")
    if "op13 fork: fgetpriority 内置" not in s:
        ins += FGETPRIORITY_BLOCK
        print("[opt] prep_common.sh: 注入内置 fgetpriority（drivers/fgetpriority + gki_only 自动拉源码）")
    if ins:
        write(rel, s.replace(anchor, ins + anchor, 1))


def patch_build_vendor():
    rel = "scripts/build_vendor.sh"
    s = read(rel)
    drop = mods_drop()
    if "opt 跳过死模块编译" not in s and drop:
        anchor = 'SYMS="$S/Module.symvers'
        if anchor not in s:
            raise SystemExit("[opt] build_vendor.sh: 未找到 SYMS 锚点")
        # oplus_lock_torture 会二次编译成功（CI 曾因此假红叉）；build_vendor 只提前跳过两份死 WiFi，
        # build_bootimg.sh 仍按完整 opt/mods-drop.txt 兜底剔除全部 3 个模块。
        drop_v = [d for d in drop if d != "oplus_lock_torture"]
        s = s.replace(anchor, VENDOR_BLOCK.replace("__DROP__", " ".join(drop_v)) + anchor, 1)
        print("[opt] build_vendor.sh: 注入死模块提前跳过 " + " ".join(drop_v))
        held = "# the scheduler group's members held out of pass 2 and still not built\n"
        if s.count(held) != 1:
            raise SystemExit("[opt] build_vendor.sh: 调度组 held 检查锚点 count != 1")
        s = s.replace(held, SG_DROP_BLOCK + held, 1)
    if "op13: vendor-prep-cache" not in s:
        a1 = 'P1=$W/op13\n'
        if s.count(a1) != 1:
            raise SystemExit("[opt] build_vendor.sh: 未找到 P1 锚点")
        s = s.replace(a1, a1 + VENDOR_CACHE_HEAD, 1)
        import re as _re
        pat_p1 = r'^build "\$P1" (?:.*\\\n)*.*$'
        if len(_re.findall(pat_p1, s, _re.M)) != 1:
            raise SystemExit("[opt] build_vendor.sh: build P1 命令匹配数 != 1")
        m = _re.search(pat_p1, s, _re.M)
        blk_p1 = m.group(0)
        if "msm8750" not in blk_p1 or blk_p1.rstrip().endswith("\\"):
            raise SystemExit("[opt] build_vendor.sh: build P1 命令解析异常")
        s = s[:m.start()] + VENDOR_CACHE_TAIL.replace("__BUILD__", blk_p1) + s[m.end():]
        m2 = _re.search(
            r'^[ \t]*P2=\$W/op15\n'
            r'([ \t]*prepare "\$P2" "\$ROOT/src/mods8850" 6\.12\n'
            r'[ \t]*# Wi-Fi comes from this tree[^\n]*\n'
            r'[ \t]*python3 -I "\$ROOT/scripts/vendor_fix\.py" --only qcacld "\$P2/tree"\n)', s, _re.M)
        if not m2:
            raise SystemExit("[opt] build_vendor.sh: 未找到 P2 prepare 锚点")
        s = s[:m2.start()] + m2.group(0).split('prepare')[0] + VENDOR_CACHE_P2 + s[m2.end():]
        print("[opt] build_vendor.sh: 注入 vendor-prep-cache（op13/op15 预处理缓存 + pass1 peach 跳过）")
    write(rel, s)


def patch_build_tp():
    """Inject KGSL lookahead & smcinvoke log noise fixes into scripts/build_tp.sh."""
    rel = "scripts/build_tp.sh"
    s = read(rel)
    line = (
        'python3 -I "$ROOT/opt/vendor_fix.py" --if-present --only governor_msm_adreno_tz "$TP"\n'
        'python3 -I "$ROOT/opt/vendor_fix.py" --if-present --only smcinvoke "$TP"\n'
    )
    if "governor_msm_adreno_tz" in s:
        return
    anchor = 'python3 -I "$ROOT/scripts/tp_op13_fix.py" "$TP"\n'
    if s.count(anchor) != 1:
        raise SystemExit("[opt] build_tp.sh: tp_op13_fix.py anchor count != 1")
    write(rel, s.replace(anchor, anchor + line, 1))
    print("[opt] build_tp.sh: 注入 KGSL 前瞻提频 + smcinvoke 日志降噪")


def patch_build_soc():
    """Inject opt/soc_fix.py into scripts/build_soc.sh (qcom-dcvs x chaos proactive boost)."""
    rel = "scripts/build_soc.sh"
    s = read(rel)
    line = 'python3 -I "$ROOT/opt/soc_fix.py" "$S"\n'
    if line in s:
        return
    anchor = 'python3 -I "$ROOT/scripts/soc_fix.py" "$S" "$C"\n'
    if s.count(anchor) != 1:
        raise SystemExit("[opt] build_soc.sh: soc_fix.py anchor count != 1")
    write(rel, s.replace(anchor, anchor + line, 1))
    print("[opt] build_soc.sh: 注入 opt/soc_fix.py（qcom-dcvs × chaos 主动提频）")


def patch_build_walt():
    """Inject native scx_switched_all() ownership gating into sched-walt and sched-penalty."""
    rel = "scripts/build_walt.sh"
    s = read(rel)
    changed = False
    w_anchor = 'python3 -I "$ROOT/scripts/walt_fix.py" "$W/walt"\n'
    w_line = 'python3 -I "$ROOT/opt/walt_chaos_gate.py" "$W/walt"\n'
    if w_line not in s:
        if s.count(w_anchor) != 1:
            raise SystemExit("[opt] build_walt.sh: walt_fix.py anchor count != 1")
        s = s.replace(w_anchor, w_anchor + w_line, 1)
        changed = True
        print("[opt] build_walt.sh: 注入 opt/walt_chaos_gate.py（sched-walt 原生门控）")
    p_anchor = 'python3 -I "$ROOT/scripts/vendor_fix618.py" "$P"\n'
    p_line = 'python3 -I "$ROOT/opt/walt_chaos_gate.py" --penalty "$P"\n'
    if p_line not in s:
        if s.count(p_anchor) != 1:
            raise SystemExit("[opt] build_walt.sh: penalty vendor_fix618.py anchor count != 1")
        s = s.replace(p_anchor, p_anchor + p_line, 1)
        changed = True
        print("[opt] build_walt.sh: 注入 opt/walt_chaos_gate.py --penalty（sched-penalty 原生门控）")
    if changed:
        write(rel, s)


def patch_build_bootimg():
    rel = "scripts/build_bootimg.sh"
    s = read(rel)
    if "fw_devlink=on" not in s:
        b_anchor = 'BASE="printk.devkmsg=on log_buf_len=16M sysctl.kernel.panic_on_oops=0 panic=5 initcall_blacklist=qcom_geni_serial_init android_arch_task_struct_size=1024 sched_proxy_exec=0 erofs.reserved_pages=64 restrict_cma_redirect=false sysctl.kernel.sched_util_clamp_min_rt_default=0"\n'
        if s.count(b_anchor) != 1:
            raise SystemExit("[opt] build_bootimg.sh: BASE cmdline anchor count != 1")
        s = s.replace(b_anchor, b_anchor + 'BASE="$BASE fw_devlink=on"\n', 1)
        print("[opt] build_bootimg.sh: 注入 fw_devlink=on（待机功耗修复）")
    drop = mods_drop()
    if "OP13_MODS_DROP" not in s and drop:
        anchor = 'for d in $DROP; do rm -f "$K/$d.ko"; done\n'
        if s.count(anchor) != 1:
            raise SystemExit("[opt] build_bootimg.sh: DROP 循环锚点 count != 1")
        s = s.replace(anchor, DROPPED_BLOCK.replace("__DROP__", " ".join(drop)) + anchor, 1)
        print("[opt] build_bootimg.sh: 注入模块裁剪 " + " ".join(drop))
    # boot.img（不加载新驱动的那份）本 fork 不用：不再二次 relink（每次省约 1 分钟），末尾报告改报 boot-full.img
    old_relink = 'relink "$B/initramfs.cpio" "$B/boot.img"'
    if old_relink in s:
        s = s.replace(old_relink, "# [opt] skipped unused boot.img relink", 1)
        print("[opt] build_bootimg.sh: 跳过 boot.img 的二次 relink")
    # 跳过上游静态 AVB 封装（本 fork 仅走 AK3 线路）
    avb_prefix = "# [opt] skipped: AK3-only pipeline (opt/pack_ak3.sh): "
    avb_skipped = 0
    for line in (
        'avb_get avbtool.py e5a664a38db623da00f080219bc0ee60a640a9dc4a872803616fae4938ac749b "$AVB/avbtool.py"',
        'avb_get test/data/testkey_rsa4096.pem 6a224754880a57ab9cbd308267cd157d94cf05a1c8cb851aec4090e045d24121 '
        '"$AVB/testkey_rsa4096.pem"',
        'avb_footer "$B/boot-full.img"',
        'avb_footer "$B/boot.img"',
    ):
        if s.count("\n" + avb_prefix + line) == 1 and s.count("\n" + line) == 0:
            continue
        if s.count("\n" + line) != 1:
            raise SystemExit(f"[opt] build_bootimg.sh: AVB 行锚点 count != 1: {line.split()[0]} {line.split()[1]}")
        s = s.replace("\n" + line, "\n" + avb_prefix + line, 1)
        avb_skipped += 1
    # 改完之后不能再有未注释的 avb_get / avb_footer 调用（函数定义行是 "名字() {"，不以此为前缀）
    for ln in s.split("\n"):
        if ln.startswith(("avb_get ", "avb_footer ")):
            raise SystemExit(f"[opt] build_bootimg.sh: 仍有未注释的 AVB 调用: {ln}")
    if avb_skipped:
        print(f"[opt] build_bootimg.sh: 跳过上游的 AVB 调用 {avb_skipped} 行（avb_get ×2、avb_footer ×2；仅走 AK3 线路）")
    old_report = ('ls -la "$B/boot.img" | awk \'{print "build_bootimg: boot.img", $5, "bytes"}\'\n'
                  'sha256sum "$B/boot.img" | cut -c1-16\n')
    if old_report in s:
        s = s.replace(old_report,
                      'ls -la "$B/boot-full.img" | awk \'{print "build_bootimg: boot-full.img", $5, "bytes"}\'\n'
                      'sha256sum "$B/boot-full.img" | cut -c1-16\n', 1)
        print("[opt] build_bootimg.sh: 末尾报告改为 boot-full.img")
    if "op13: parallel strip+sign" not in s:
        i0 = s.find('for f in $(find "$S" -name ')
        i1 = s.find("\ndone\n", i0)
        if i0 < 0 or i1 < 0:
            raise SystemExit("[opt] build_bootimg.sh: 未找到 strip 循环")
        nl = s.find("\n", i1 + 1) + 1
        s = s[:i0] + PARALLEL_STRIP_BLOCK + s[nl:]
        print("[opt] build_bootimg.sh: strip+sign 改为并发（xargs -P）")
    write(rel, s)


def patch_perf_tune():
    """Allow perf/patches/*.patch -C1 fallback on minor LTS context drift."""
    rel = "tools/perf_tune.py"
    s = read(rel)
    if "op13 fork: -C1 fallback" in s:
        return
    old = (
        '        r = subprocess.run(git + ["--check", pp], capture_output=True, text=True)\n'
        '        if r.returncode:\n'
        '            sys.exit(f"perf_tune: {p} does not apply:\\n{r.stderr[-1500:]}")\n'
        '        subprocess.run(git + [pp], check=True)\n'
    )
    new = (
        '        r = subprocess.run(git + ["--check", pp], capture_output=True, text=True)\n'
        '        if r.returncode:\n'
        '            # op13 fork: -C1 fallback for minor LTS trailing-context drift (opt/apply_inject.py)\n'
        '            r1 = subprocess.run(git + ["-C1", "--check", pp], capture_output=True, text=True)\n'
        '            if r1.returncode == 0:\n'
        '                subprocess.run(git + ["-C1", pp], check=True)\n'
        '                changed.append(p)\n'
        '                continue\n'
        '            sys.exit(f"perf_tune: {p} does not apply:\\n{r.stderr[-1500:]}")\n'
        '        subprocess.run(git + [pp], check=True)\n'
    )
    if s.count(old) != 1:
        raise SystemExit("[opt] perf_tune.py: patches() anchor count != 1")
    write(rel, s.replace(old, new, 1))
    print("[opt] perf_tune.py: 注入补丁 -C1 上下文回退（适配 6.18.68）")


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "--fetch-only":
        patch_fetch_sh()
        sys.exit(0)
    patch_fetch_sh()
    patch_env_sh()
    patch_config_gki()
    patch_build_gki()
    patch_prep_common()
    patch_perf_tune()
    patch_build_tp()
    patch_build_soc()
    patch_build_vendor()
    patch_build_walt()
    patch_build_bootimg()
    subprocess.run([sys.executable, "-I", str(root / "opt" / "fast_relink.py"), str(root)], check=True)
    print("[opt] apply_inject 完成")
