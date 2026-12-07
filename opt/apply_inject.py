#!/usr/bin/env python3
"""opt/apply_inject.py —— Phase 0.5 构建期注入（opt/apply.sh 调用；幂等）。

仅修改 scripts/env.sh / tools/config_gki.sh / scripts/build_bootimg.sh；
CI 的 if: always() 步骤用 git checkout -- scripts/ tools/ 还原。
"""
import pathlib
import sys

root = pathlib.Path(sys.argv[1]).resolve()
daily = (sys.argv[2] if len(sys.argv) > 2 else "true").lower() == "true"

CMDLINE = "console=ttynull stack_depot_disable=on cgroup_disable=pressure kasan=off kasan.stacktrace=off hardened_usercopy=off kvm-arm.mode=protected bootconfig op13_modload_tolerate=1 driver_async_probe=synaptics_tcm_spi,synaptics_tcm_hbp oplus_bsp_synaptics_tcm2.async_probe=1 msm_drm.k618_bl_level=1433 printk.devkmsg=on log_buf_len=16M sysctl.kernel.panic_on_oops=0 panic=5 initcall_blacklist=qcom_geni_serial_init android_arch_task_struct_size=1024 sched_proxy_exec=0 erofs.reserved_pages=64 restrict_cma_redirect=false sysctl.kernel.sched_util_clamp_min_rt_default=0 op13_ramoops=0x240000@0x880000000 ramoops.mem_address=0x880000000 ramoops.mem_size=0x240000 ramoops.console_size=0x40000 ramoops.pmsg_size=0x200000 ramoops.record_size=0 ramoops.ftrace_size=0 ramoops.mem_type=0 ramoops.ecc=0 ramoops.console_pin=98304"

CONFIG_HEAD = '''# ---- Phase 0.5 (opt/apply.sh 注入) ----
OP13_ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
OP13_BUILTIN_CMDLINE="__CMDLINE__"
OP13_GKI_SWITCHES=$(grep -vE '^[[:space:]]*(#|$)' "$OP13_ROOT/opt/gki.conf" | tr '\\n' ' ')

'''
CONFIG_HEAD = CONFIG_HEAD.replace("__CMDLINE__", CMDLINE)

CONFIG_EXTRA = '''# opt/gki.conf 开关 + 内置 CONFIG_CMDLINE（Phase 0.5）
"$C/scripts/config" --file "$O/.config" $OP13_GKI_SWITCHES -e CMDLINE_EXTEND --set-str CMDLINE "$OP13_BUILTIN_CMDLINE"
'''

CONFIG_TAIL = r'''
# ---- Phase 0.5: opt 开关与内置 CMDLINE 生效断言（opt/apply.sh 注入）----
grep -q "^CONFIG_CMDLINE_EXTEND=y" "$O/.config" || { echo "config_gki: CONFIG_CMDLINE_EXTEND did not take"; exit 1; }
while read -r _op _name _val; do
    [ -z "${_op:-}" ] && continue
    case "$_op" in
        -e) grep -q "^CONFIG_${_name}=y" "$O/.config" || { echo "config_gki: CONFIG_${_name} (opt/gki.conf) did not take"; exit 1; } ;;
        -d) ! grep -qE "^CONFIG_${_name}=[ym]" "$O/.config" || { echo "config_gki: CONFIG_${_name} (opt/gki.conf) not disabled"; exit 1; } ;;
        --set-val) grep -q "^CONFIG_${_name}=${_val}$" "$O/.config" || { echo "config_gki: CONFIG_${_name}=${_val} (opt/gki.conf) did not take"; exit 1; } ;;
        --set-str) grep -q "^CONFIG_${_name}=\"${_val}\"$" "$O/.config" || { echo "config_gki: CONFIG_${_name}=\"${_val}\" (opt/gki.conf) did not take"; exit 1; } ;;
    esac
done < <(grep -vE '^[[:space:]]*(#|$)' "$OP13_ROOT/opt/gki.conf")
'''


NOMOUNT_BLOCK = r'''# ---- NoMount built-in VFS 路径重定向（opt/apply.sh 注入）----
NM_SRC=$ROOT/src/nomount/kernel/src
[ -f "$NM_SRC/Kconfig" ] || { echo "NoMount: $NM_SRC missing"; exit 1; }
ln -sfn ../../nomount/kernel/src "$C/fs/nomount"
[ -f "$C/fs/nomount/Kconfig" ] || { echo "NoMount: fs/nomount link broken"; exit 1; }
grep -q 'CONFIG_NOMOUNT' "$C/fs/Makefile" || printf '\nobj-$(CONFIG_NOMOUNT) += nomount/\n' >> "$C/fs/Makefile"
if ! grep -q 'source "fs/nomount/Kconfig"' "$C/fs/Kconfig"; then
	awk '
		/^endmenu/ { last_match = NR }
		{ lines[NR] = $0 }
		END {
			for (i = 1; i <= NR; i++) {
				if (i == last_match) print "source \"fs/nomount/Kconfig\""
				print lines[i]
			}
		}
	' "$C/fs/Kconfig" > "$C/fs/Kconfig.tmp" && mv "$C/fs/Kconfig.tmp" "$C/fs/Kconfig"
fi
echo "NoMount: built-in VFS redirection wired at fs/nomount"
'''


AVC_BLOCK = r'''# ---- Phase 1A: SELinux AVC 缓存扩容 512 -> 16384（opt/apply.sh 注入）----
AVC_C=$C/security/selinux/avc.c
if [ -f "$AVC_C" ] && ! grep -q 'AVC_CACHE_SLOTS.*16384' "$AVC_C"; then
	python3 -I - "$AVC_C" <<'PY3'
import re
import sys
p = sys.argv[1]
t = open(p).read()
n = 0
for name in ("AVC_CACHE_SLOTS", "AVC_DEF_CACHE_THRESHOLD"):
    new, k = re.subn(r"(#define\s+%s\s+)512\b" % name, r"\g<1>16384", t)
    if k != 1:
        raise SystemExit("AVC: %s not found exactly once (%d)" % (name, k))
    t = new
    n += k
open(p, "w").write(t)
print("AVC: cache slots/threshold 512 -> 16384 (%d edits)" % n)
PY3
	grep -q 'AVC_CACHE_SLOTS.*16384' "$AVC_C" || { echo "AVC: edit failed"; exit 1; }
	echo "SELinux AVC: cache slots and threshold scaled to 16384"
fi

'''


MTUNE_BLOCK = r'''# ---- Phase 2: 统一注入 arm64 KBUILD_CFLAGS（build_gki 与 relink 使用同一套编译标志）----
MK=$C/arch/arm64/Makefile
WANT_CFLAGS='KBUILD_CFLAGS += -mtune=oryon-1 -fno-semantic-interposition -mllvm -enable-ext-tsp-block-placement=1 -mllvm -inline-threshold=300 -mllvm -inlinehint-threshold=500 -mllvm -unroll-threshold=300 -mllvm -enable-load-pre -mllvm -enable-constraint-elimination -mllvm -align-all-nofallthru-blocks=5'
if ! grep -qxF "$WANT_CFLAGS" "$MK"; then
	python3 -I - "$MK" "$WANT_CFLAGS" <<'PY5'
import sys
p, want = sys.argv[1], sys.argv[2]
lines = [ln for ln in open(p).read().split("\n") if not ln.startswith("KBUILD_CFLAGS += -mtune=oryon-1")]
out = []
done = False
for ln in lines:
    out.append(ln)
    if not done and ln.startswith("CC_FLAGS_NO_FPU") and "-mgeneral-regs-only" in ln:
        out.append(want)
        done = True
if not done:
    raise SystemExit("arch/arm64/Makefile: CC_FLAGS_NO_FPU anchor not found")
open(p, "w").write("\n".join(out))
print("arch/arm64/Makefile: %s" % want)
PY5
	grep -qxF "$WANT_CFLAGS" "$MK" || { echo "arch/arm64/Makefile: cflags inject failed"; exit 1; }
	[ "$(grep -cF 'KBUILD_CFLAGS += -mtune=oryon-1' "$MK")" = 1 ] || { echo "arch/arm64/Makefile: duplicate mtune line"; exit 1; }
	echo "arch/arm64/Makefile: 已统一注入 $WANT_CFLAGS"
fi

'''

PHASE25_BLOCK = r'''# ---- Phase 2.5: 局部 -O3 与源码微调（opt/apply.sh 注入）----
python3 -I - "$C" <<'PY6'
import os
import sys

C = sys.argv[1]
MARK = "# op13: phase2.5 selective -O3"
changed = []


def read(p):
    with open(p, encoding="utf-8") as f:
        return f.read()


def write(p, t):
    with open(p, "w", encoding="utf-8", newline="\n") as f:
        f.write(t)
    changed.append(p)


def need(p):
    full = os.path.join(C, p)
    if not os.path.exists(full):
        raise SystemExit("phase2.5: missing %s" % p)
    return full


# 注意：LLVM 22 AArch64 在 -O3 下会启用 GlobalMerge，导致 static DEFINE_PER_CPU 发出 DW_OP_plus_uconst，pahole v1.31 丢弃偏移造成 .BTF DATASEC 重叠（BPF: Invalid offset -> bpfloader-failed），必须配 -mno-global-merge
O3 = [
    ("block/Makefile", ["CFLAGS_adios.o += -O3 -mno-global-merge"], ["block/adios.c"]),
    ("drivers/android/Makefile", ["CFLAGS_binder.o += -O3 -mno-global-merge", "CFLAGS_binder_alloc.o += -O3 -mno-global-merge"],
     ["drivers/android/binder.c", "drivers/android/binder_alloc.c"]),
    ("kernel/sched/Makefile", ["CFLAGS_fair.o += -O3 -mno-global-merge", "CFLAGS_core.o += -O3 -mno-global-merge"],
     ["kernel/sched/fair.c", "kernel/sched/core.c"]),
    ("mm/Makefile", ["CFLAGS_slub.o += -O3 -mno-global-merge", "CFLAGS_page_alloc.o += -O3 -mno-global-merge", "CFLAGS_memory.o += -O3 -mno-global-merge", "CFLAGS_filemap.o += -O3 -mno-global-merge"],
     ["mm/slub.c", "mm/page_alloc.c", "mm/memory.c", "mm/filemap.c"]),
    ("fs/f2fs/Makefile", ["CFLAGS_data.o += -O3 -mno-global-merge", "CFLAGS_node.o += -O3 -mno-global-merge", "CFLAGS_file.o += -O3 -mno-global-merge", "CFLAGS_compress.o += -O3 -mno-global-merge"],
     ["fs/f2fs/data.c", "fs/f2fs/node.c", "fs/f2fs/file.c", "fs/f2fs/compress.c"]),
    ("fs/Makefile", ["CFLAGS_dcache.o += -O3 -mno-global-merge", "CFLAGS_namei.o += -O3 -mno-global-merge"],
     ["fs/dcache.c", "fs/namei.c"]),
    ("net/core/Makefile", ["CFLAGS_dev.o += -O3 -mno-global-merge", "CFLAGS_skbuff.o += -O3 -mno-global-merge"],
     ["net/core/dev.c", "net/core/skbuff.c"]),
    ("net/ipv4/Makefile", ["CFLAGS_tcp.o += -O3 -mno-global-merge", "CFLAGS_tcp_input.o += -O3 -mno-global-merge", "CFLAGS_tcp_output.o += -O3 -mno-global-merge", "CFLAGS_tcp_bbr.o += -O3 -mno-global-merge", "CFLAGS_tcp_rate.o += -O3 -mno-global-merge"],
     ["net/ipv4/tcp.c", "net/ipv4/tcp_input.c", "net/ipv4/tcp_output.c", "net/ipv4/tcp_bbr.c", "net/ipv4/tcp_rate.c"]),
    ("security/selinux/Makefile", ["CFLAGS_avc.o += -O3 -mno-global-merge"],
     ["security/selinux/avc.c"]),
    ("lib/zstd/Makefile", ["ccflags-y += -O3 -mno-global-merge"], []),
]

for mk, flags, srcs in O3:
    need(mk)
    for c in srcs:
        need(c)
    p = need(mk)
    t = read(p)
    if MARK not in t:
        add = [MARK] + flags
        if not t.endswith("\n"):
            t += "\n"
        t += "\n".join(add) + "\n"
        write(p, t)
        print("phase2.5: -O3 -> %s (%d flags)" % (mk, len(flags)))

p = need("arch/arm64/lib/clear_page.S")
t = read(p)
if ".p2align 4" not in t:
    a = "SYM_FUNC_START(__pi_clear_page)"
    if t.count(a) != 1:
        raise SystemExit("phase2.5: clear_page.S anchor count != 1")
    t = t.replace(a, "\t.p2align 4\n" + a, 1)
    write(p, t)
    print("phase2.5: clear_page.S .p2align 4")

p = need("fs/dcache.c")
t = read(p)
if "sysctl_vfs_cache_pressure __read_mostly = 50;" not in t:
    old = "static int sysctl_vfs_cache_pressure __read_mostly = 100;"
    if t.count(old) != 1:
        raise SystemExit("phase2.5: dcache vfs_cache_pressure anchor count != 1")
    t = t.replace(old, "static int sysctl_vfs_cache_pressure __read_mostly = 50;", 1)
    write(p, t)
    print("phase2.5: dcache vfs_cache_pressure 100 -> 50")

p = need("fs/f2fs/gc.h")
t = read(p)
if "DEF_GC_THREAD_URGENT_SLEEP_TIME\t50\t" not in t:
    old = "#define DEF_GC_THREAD_URGENT_SLEEP_TIME\t500\t/* 500 ms */"
    if t.count(old) != 1:
        raise SystemExit("phase2.5: f2fs gc.h anchor count != 1")
    t = t.replace(old, "#define DEF_GC_THREAD_URGENT_SLEEP_TIME\t50\t/* 50 ms */", 1)
    write(p, t)
    print("phase2.5: f2fs gc.h urgent sleep 500 -> 50 ms")

p = need("fs/f2fs/super.c")
t = read(p)
if "op13: default gc_merge" not in t:
    a = "\tif (f2fs_sb_has_readonly(sbi))\n\t\tF2FS_OPTION(sbi).active_logs = NR_CURSEG_RO_TYPE;"
    if t.count(a) != 1:
        raise SystemExit("phase2.5: f2fs super.c anchor count != 1")
    t = t.replace(a, "\tset_opt(sbi, GC_MERGE);\t/* op13: default gc_merge */\n" + a, 1)
    write(p, t)
    print("phase2.5: f2fs default gc_merge")

p = need("kernel/irq/cpuhotplug.c")
t = read(p)
if 'pr_debug_ratelimited("IRQ%u: set affinity failed' not in t:
    old = 'pr_warn_ratelimited("IRQ%u: set affinity failed(%d).\\n",'
    if t.count(old) != 1:
        raise SystemExit("phase2.5: cpuhotplug pr_warn anchor count != 1")
    t = t.replace(old, 'pr_debug_ratelimited("IRQ%u: set affinity failed(%d).\\n",', 1)
    write(p, t)
    print("phase2.5: irq cpuhotplug warn -> debug")

print("phase2.5: %d files changed" % len(changed))
PY6

'''

COMMON_PATCHES_BLOCK = r'''# ---- Phase 2.5: opt/common-patches 离线补丁注入（ADIOS / BBRv3；opt/apply.sh 注入）----
shopt -s nullglob
for _cp in "$ROOT/opt/common-patches"/*.patch; do
    if git -C "$C" apply --reverse --check "$_cp" >/dev/null 2>&1; then
        echo "common-patch: 已在源码树中，跳过 $(basename "$_cp")"
    elif git -C "$C" apply --check "$_cp" >/dev/null 2>&1; then
        git -C "$C" apply "$_cp"
        echo "common-patch: 已应用 $(basename "$_cp")"
    else
        echo "::error::common-patch 冲突: $(basename "$_cp")"
        git -C "$C" apply --check -v "$_cp" 2>&1 | tail -n 10
        exit 1
    fi
done
shopt -u nullglob

'''
VENDOR_BLOCK = r'''# ---- Phase 0.5: 提前标记 opt/mods-drop.txt 死模块为已存在，避免白编（opt/apply.sh 注入）----
for d in __DROP__; do
    : > "$HAVE/$d.ko"
    echo "build_vendor: opt 跳过死模块编译 $d.ko"
done

'''
DROPPED_BLOCK = '''# ---- Phase 0.5: opt 死模块裁剪（opt/apply.sh 注入）----
OP13_MODS_DROP="__DROP__ "
_op13_saved=0
for d in $OP13_MODS_DROP; do
    [ -e "$K/$d.ko" ] || continue
    _op13_sz=$(stat -c %s "$K/$d.ko")
    _op13_saved=$((_op13_saved + _op13_sz))
    echo "build_bootimg: opt 裁剪死模块 $d.ko ($_op13_sz B)"
done
echo "build_bootimg: opt 死模块合计 ${_op13_saved} B"
for d in $OP13_MODS_DROP; do rm -f "$K/$d.ko"; done
'''

FLASH_BLOCK = '''
# ---- Phase 0.5: 直刷裸包（header cmdline 为空，靠内置 CONFIG_CMDLINE）----
python3 "$ROOT/src/mkbootimg/mkbootimg.py" --header_version 4 --kernel "$O/arch/arm64/boot/Image" --cmdline "" -o "$B/boot-full-flash.img"
'''

def read(rel):
    with open(root / rel, "r", encoding="utf-8", newline="") as f:
        return f.read()

def write(rel, text):
    with open(root / rel, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)

def patch_env_sh():
    rel = "scripts/env.sh"
    s = read(rel)
    old = 'export KBUILD_BUILD_TIMESTAMP="Sat Nov 21 00:00:00 UTC 2026"'
    new = 'export KBUILD_BUILD_TIMESTAMP="$(LC_ALL=C date -u)"'
    if old in s:
        write(rel, s.replace(old, new))
        print("[opt] env.sh: KBUILD_BUILD_TIMESTAMP -> 真实时间")
    elif new in s:
        print("[opt] env.sh: 已是真实时间，跳过")
    else:
        raise SystemExit("[opt] env.sh: 未找到 KBUILD_BUILD_TIMESTAMP")

def patch_config_gki():
    rel = "tools/config_gki.sh"
    s = read(rel)
    if "-e KSU_TRACEPOINT_HOOK" in s:
        s = s.replace("-e KSU -e KSU_TRACEPOINT_HOOK", "-e KSU")
        s = s.replace(" KSU KSU_TRACEPOINT_HOOK; do", " KSU; do")
        print("[opt] config_gki.sh: 移除 KSU_TRACEPOINT_HOOK")
    gki_lines = [ln.strip() for ln in (root / "opt" / "gki.conf").read_text(encoding="utf-8").split("\n")]
    gki_lines = [ln for ln in gki_lines if ln and not ln.startswith("#")]
    if any(ln == "-d DEBUG_INFO_BTF_MODULES" for ln in gki_lines):
        if " -e MODULE_ALLOW_BTF_MISMATCH" in s:
            s = s.replace(" -e MODULE_ALLOW_BTF_MISMATCH", "")
            print("[opt] config_gki.sh: 已关模块 BTF，移除 -e MODULE_ALLOW_BTF_MISMATCH")
        if " MODULE_ALLOW_BTF_MISMATCH" in s:
            s = s.replace(" MODULE_ALLOW_BTF_MISMATCH", "")
            print("[opt] config_gki.sh: 已关模块 BTF，移除 MODULE_ALLOW_BTF_MISMATCH 断言")
    if "OP13_BUILTIN_CMDLINE" not in s:
        anchor = '$C/scripts/config --file "$O/.config" $args'
        if anchor not in s:
            raise SystemExit("[opt] config_gki.sh: 未找到 scripts/config 行")
        s = s.replace(anchor, CONFIG_HEAD + anchor, 1)
        s = s.replace("$M olddefconfig", CONFIG_EXTRA + "$M olddefconfig", 1)
        s = s.rstrip("\n") + "\n" + CONFIG_TAIL
        print("[opt] config_gki.sh: 注入内置 CMDLINE + opt/gki.conf 开关 + 断言")
    write(rel, s)

def patch_prep_common():
    rel = "tools/prep_common.sh"
    s = read(rel)
    anchor = "# built-in initramfs (our module layer) unpacked after the bootloader's ramdisks, so it wins"
    if "NoMount: built-in VFS redirection wired" in s:
        print("[opt] prep_common.sh: NoMount 块已存在，跳过")
        return
    if anchor not in s:
        raise SystemExit("[opt] prep_common.sh: 未找到 built-in initramfs 注释锚点")
    s = s.replace(anchor, NOMOUNT_BLOCK + anchor, 1)
    print("[opt] prep_common.sh: 注入 NoMount 内置 VFS 重定向")
    write(rel, s)

def patch_prep_common_avc():
    rel = "tools/prep_common.sh"
    s = read(rel)
    if "SELinux AVC: cache slots and threshold scaled to 16384" in s:
        print("[opt] prep_common.sh: AVC 扩容块已存在，跳过")
        return
    anchor = "# ---- NoMount built-in VFS 路径重定向（opt/apply.sh 注入）----"
    if anchor not in s:
        raise SystemExit("[opt] prep_common.sh: 未找到 NoMount 锚点（先跑 patch_prep_common）")
    s = s.replace(anchor, AVC_BLOCK + anchor, 1)
    print("[opt] prep_common.sh: 注入 SELinux AVC 512 -> 16384")
    write(rel, s)

def patch_phase2_mtune():
    rel = "tools/prep_common.sh"
    s = read(rel)
    if "# ---- Phase 2: 统一注入 arm64 KBUILD_CFLAGS" in s:
        print("[opt] prep_common.sh: Phase 2 mtune 块已存在，跳过")
        return
    anchor = "# built-in initramfs (our module layer) unpacked after the bootloader's ramdisks, so it wins"
    if anchor not in s:
        raise SystemExit("[opt] prep_common.sh: 未找到 built-in initramfs 锚点")
    s = s.replace(anchor, MTUNE_BLOCK + anchor, 1)
    print("[opt] prep_common.sh: 注入 Phase 2 -mtune=oryon-1 + ext-TSP")
    write(rel, s)

def patch_common_patches():
    rel = "tools/prep_common.sh"
    s = read(rel)
    if "# ---- Phase 2.5: opt/common-patches" in s:
        print("[opt] prep_common.sh: common-patches 块已存在，跳过")
        return
    anchor = "# built-in initramfs (our module layer) unpacked after the bootloader's ramdisks, so it wins"
    if anchor not in s:
        raise SystemExit("[opt] prep_common.sh: 未找到 built-in initramfs 锚点")
    s = s.replace(anchor, COMMON_PATCHES_BLOCK + anchor, 1)
    print("[opt] prep_common.sh: 注入 opt/common-patches 离线补丁")
    write(rel, s)

def patch_phase25_tweaks():
    rel = "tools/prep_common.sh"
    s = read(rel)
    if "# ---- Phase 2.5: 局部 -O3 与源码微调" in s:
        print("[opt] prep_common.sh: Phase 2.5 块已存在，跳过")
        return
    anchor = "# built-in initramfs (our module layer) unpacked after the bootloader's ramdisks, so it wins"
    if anchor not in s:
        raise SystemExit("[opt] prep_common.sh: 未找到 built-in initramfs 锚点")
    s = s.replace(anchor, PHASE25_BLOCK + anchor, 1)
    print("[opt] prep_common.sh: 注入 Phase 2.5 局部 -O3 与源码微调")
    write(rel, s)

def patch_build_vendor():
    rel = "scripts/build_vendor.sh"
    s = read(rel)
    if "opt 跳过死模块编译" in s:
        print("[opt] build_vendor.sh: 死模块跳过块已存在，跳过")
        return
    drop = [ln.strip() for ln in (root / "opt" / "mods-drop.txt").read_text(encoding="utf-8").split("\n")
            if ln.strip() and not ln.strip().startswith("#")]
    if not drop:
        print("[opt] build_vendor.sh: opt/mods-drop.txt 为空，跳过")
        return
    anchor = 'SYMS="$S/Module.symvers'
    if anchor not in s:
        raise SystemExit("[opt] build_vendor.sh: 未找到 SYMS 锚点")
    # oplus_lock_torture 会二次编译成功（CI 曾因此假红叉）；build_vendor 只提前跳过两份死 WiFi，
    # build_bootimg.sh 仍按完整 opt/mods-drop.txt 兜底剔除全部 3 个模块。
    drop = [d for d in drop if d != "oplus_lock_torture"]
    s = s.replace(anchor, VENDOR_BLOCK.replace("__DROP__", " ".join(drop)) + anchor, 1)
    print("[opt] build_vendor.sh: 注入死模块提前跳过 " + " ".join(drop))
    write(rel, s)

def patch_build_bootimg():
    rel = "scripts/build_bootimg.sh"
    s = read(rel)
    if daily:
        lines = s.split("\n")
        for i, ln in enumerate(lines):
            if ln.startswith("CMDLINE=${CMDLINE:-"):
                ln = ln.replace(" op13_hold_reboot=1", "").replace(" op13_deadline=60", "")
                ln = ln.replace(" panic=0}", "}")
                lines[i] = ln
                print("[opt] build_bootimg.sh: daily_mode 清理 CMDLINE")
                break
        s = "\n".join(lines)
    drop = [ln.strip() for ln in (root / "opt" / "mods-drop.txt").read_text(encoding="utf-8").split("\n")
            if ln.strip() and not ln.strip().startswith("#")]
    if "OP13_MODS_DROP" not in s and drop:
        anchor = "for d in qcom-dload-mode"
        if anchor not in s:
            raise SystemExit("[opt] build_bootimg.sh: 未找到 rm -f 死模块行")
        s = s.replace(anchor, DROPPED_BLOCK.replace("__DROP__", " ".join(drop)) + anchor, 1)
        print("[opt] build_bootimg.sh: 注入死模块裁剪 " + " ".join(drop))
    if "RD_ZSTD" not in s:
        old = "-d INITRAMFS_FORCE"
        new = old + " -d INITRAMFS_COMPRESSION_NONE -d INITRAMFS_COMPRESSION_GZIP -e RD_ZSTD -e INITRAMFS_COMPRESSION_ZSTD"
        if old not in s:
            raise SystemExit("[opt] build_bootimg.sh: 未找到 relink INITRAMFS_FORCE")
        s = s.replace(old, new, 1)
        print("[opt] build_bootimg.sh: relink 注入 ZSTD 压缩")
    # ---- Phase 1A: 跳过无用 boot.img 二次 relink（每次省 ~55 s）----
    old_relink = 'relink "$B/initramfs.cpio" "$B/boot.img"'
    if old_relink in s:
        s = s.replace(old_relink, "# [opt] skipped unused boot.img relink (~55s saved)", 1)
        print("[opt] build_bootimg.sh: 跳过 boot.img 的二次 relink（省 ~55 s）")

    if "boot-full-flash.img" not in s:
        anchor = 'relink "$B/initramfs-full.cpio" "$B/boot-full.img"'
        if anchor not in s:
            raise SystemExit("[opt] build_bootimg.sh: 未找到 relink full 调用")
        s = s.replace(anchor, anchor + FLASH_BLOCK, 1)
        print("[opt] build_bootimg.sh: 追加 boot-full-flash.img 产出")
    write(rel, s)

if __name__ == "__main__":
    patch_env_sh()
    patch_config_gki()
    patch_prep_common()
    patch_prep_common_avc()
    patch_phase2_mtune()
    patch_common_patches()
    patch_phase25_tweaks()
    patch_build_vendor()
    patch_build_bootimg()
    print("[opt] apply_inject 完成")
