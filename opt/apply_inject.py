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


AVC_BLOCK = r'''# ---- Phase 1A: SELinux AVC 缓存扩容 512 -> 32768（opt/apply.sh 注入）----
AVC_C=$C/security/selinux/avc.c
if [ -f "$AVC_C" ] && ! grep -q 'AVC_CACHE_SLOTS.*32768' "$AVC_C"; then
	python3 -I - "$AVC_C" <<'PY3'
import re
import sys
p = sys.argv[1]
t = open(p).read()
n = 0
for name in ("AVC_CACHE_SLOTS", "AVC_DEF_CACHE_THRESHOLD"):
    new, k = re.subn(r"(#define\s+%s\s+)(?:512|16384)\b" % name, r"\g<1>32768", t)
    if k != 1:
        raise SystemExit("AVC: %s not found exactly once (%d)" % (name, k))
    t = new
    n += k
open(p, "w").write(t)
print("AVC: cache slots/threshold 512/16384 -> 32768 (%d edits)" % n)
PY3
	grep -q 'AVC_CACHE_SLOTS.*32768' "$AVC_C" || { echo "AVC: edit failed"; exit 1; }
	echo "SELinux AVC: cache slots and threshold scaled to 32768"
fi

'''


MTUNE_BLOCK = r'''# ---- Phase 2: 统一注入 arm64 KBUILD_CFLAGS（build_gki 与 relink 使用同一套编译标志）----
MK=$C/arch/arm64/Makefile
WANT_CFLAGS='KBUILD_CFLAGS += -mtune=oryon-1 -march=armv8.6-a+crc+lse+rcpc+rng+ssbs -fno-semantic-interposition -fno-math-errno -falign-loops=32 -mllvm -enable-ext-tsp-block-placement=1 -mllvm -inline-threshold=300 -mllvm -inlinehint-threshold=500 -mllvm -unroll-threshold=300 -mllvm -partial-unrolling-threshold=16 -mllvm -enable-load-pre -mllvm -enable-constraint-elimination -mllvm -align-all-nofallthru-blocks=5 -mllvm -enable-misched=true -mllvm -misched-postra=true -mllvm -enable-aarch64-lsr-cost-opt -mllvm -enable-aarch64-or-like-select -mllvm -enable-loop-distribute -mllvm -vectorizer-min-trip-count=2'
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
    ("block/Makefile", ["CFLAGS_adios.o += -O3 -mno-global-merge", "CFLAGS_blk-cgroup.o += -O3 -mno-global-merge"],
     ["block/adios.c", "block/blk-cgroup.c"]),
    ("drivers/android/Makefile", ["CFLAGS_binder.o += -O3 -mno-global-merge", "CFLAGS_binder_alloc.o += -O3 -mno-global-merge"],
     ["drivers/android/binder.c", "drivers/android/binder_alloc.c"]),
    ("kernel/sched/Makefile", ["CFLAGS_fair.o += -O3 -mno-global-merge", "CFLAGS_core.o += -O3 -mno-global-merge"],
     ["kernel/sched/fair.c", "kernel/sched/core.c"]),
    ("mm/Makefile", ["CFLAGS_slub.o += -O3 -mno-global-merge", "CFLAGS_page_alloc.o += -O3 -mno-global-merge", "CFLAGS_memory.o += -O3 -mno-global-merge", "CFLAGS_filemap.o += -O3 -mno-global-merge", "CFLAGS_memcontrol.o += -O3 -mno-global-merge", "CFLAGS_memcontrol-v1.o += -O3 -mno-global-merge", "CFLAGS_rmap.o += -O3 -mno-global-merge", "CFLAGS_pgtable-generic.o += -O3 -mno-global-merge", "CFLAGS_vmscan.o += -O3 -mno-global-merge", "CFLAGS_vmstat.o += -O3 -mno-global-merge", "CFLAGS_mmap_lock.o += -O3 -mno-global-merge", "CFLAGS_swap.o += -O3 -mno-global-merge", "CFLAGS_vmalloc.o += -O3 -mno-global-merge", "CFLAGS_mprotect.o += -O3 -mno-global-merge"],
     ["mm/slub.c", "mm/page_alloc.c", "mm/memory.c", "mm/filemap.c", "mm/memcontrol.c", "mm/memcontrol-v1.c", "mm/rmap.c", "mm/pgtable-generic.c", "mm/vmscan.c", "mm/vmstat.c", "mm/mmap_lock.c", "mm/swap.c", "mm/vmalloc.c", "mm/mprotect.c"]),
    ("fs/f2fs/Makefile", ["CFLAGS_data.o += -O3 -mno-global-merge", "CFLAGS_node.o += -O3 -mno-global-merge", "CFLAGS_file.o += -O3 -mno-global-merge", "CFLAGS_compress.o += -O3 -mno-global-merge"],
     ["fs/f2fs/data.c", "fs/f2fs/node.c", "fs/f2fs/file.c", "fs/f2fs/compress.c"]),
    ("fs/Makefile", ["CFLAGS_dcache.o += -O3 -mno-global-merge", "CFLAGS_namei.o += -O3 -mno-global-merge", "CFLAGS_file.o += -O3 -mno-global-merge", "CFLAGS_seq_file.o += -O3 -mno-global-merge", "CFLAGS_file_table.o += -O3 -mno-global-merge", "CFLAGS_read_write.o += -O3 -mno-global-merge"],
     ["fs/dcache.c", "fs/namei.c", "fs/file.c", "fs/seq_file.c", "fs/file_table.c", "fs/read_write.c"]),
    ("net/core/Makefile", ["CFLAGS_dev.o += -O3 -mno-global-merge", "CFLAGS_skbuff.o += -O3 -mno-global-merge"],
     ["net/core/dev.c", "net/core/skbuff.c"]),
    ("net/ipv4/Makefile", ["CFLAGS_tcp.o += -O3 -mno-global-merge", "CFLAGS_tcp_input.o += -O3 -mno-global-merge", "CFLAGS_tcp_output.o += -O3 -mno-global-merge", "CFLAGS_tcp_bbr.o += -O3 -mno-global-merge", "CFLAGS_tcp_rate.o += -O3 -mno-global-merge"],
     ["net/ipv4/tcp.c", "net/ipv4/tcp_input.c", "net/ipv4/tcp_output.c", "net/ipv4/tcp_bbr.c", "net/ipv4/tcp_rate.c"]),
    ("security/selinux/Makefile", ["CFLAGS_avc.o += -O3 -mno-global-merge", "CFLAGS_hooks.o += -O3 -mno-global-merge"],
     ["security/selinux/avc.c", "security/selinux/hooks.c"]),
    ("lib/zstd/Makefile", ["ccflags-y += -O3 -mno-global-merge -mllvm -polly -mllvm -polly-vectorizer=stripmine"], []),
    ("lib/Makefile", ["ccflags-y += -O3 -mno-global-merge"], []),
    ("lib/crc/Makefile", ["ccflags-y += -O3 -mno-global-merge -mllvm -polly -mllvm -polly-vectorizer=stripmine"], []),
    ("lib/crypto/Makefile", ["ccflags-y += -O3 -mno-global-merge -mllvm -polly -mllvm -polly-vectorizer=stripmine"], []),
    ("crypto/Makefile", ["ccflags-y += -O3 -mno-global-merge"], []),
    ("kernel/locking/Makefile", ["CFLAGS_spinlock.o += -O3 -mno-global-merge", "CFLAGS_qspinlock.o += -O3 -mno-global-merge", "CFLAGS_rwsem.o += -O3 -mno-global-merge", "CFLAGS_mutex.o += -O3 -mno-global-merge"],
     ["kernel/locking/spinlock.c", "kernel/locking/qspinlock.c", "kernel/locking/rwsem.c", "kernel/locking/mutex.c"]),
    ("kernel/time/Makefile", ["CFLAGS_sched_clock.o += -O3 -mno-global-merge", "CFLAGS_tick-sched.o += -O3 -mno-global-merge"],
     ["kernel/time/sched_clock.c", "kernel/time/tick-sched.c"]),
    ("fs/proc/Makefile", ["CFLAGS_task_mmu.o += -O3 -mno-global-merge"],
     ["fs/proc/task_mmu.c"]),
    ("kernel/Makefile", ["CFLAGS_softirq.o += -O3 -mno-global-merge", "CFLAGS_workqueue.o += -O3 -mno-global-merge", "CFLAGS_seccomp.o += -O3 -mno-global-merge"],
     ["kernel/softirq.c", "kernel/workqueue.c", "kernel/seccomp.c"]),
    ("kernel/futex/Makefile", ["CFLAGS_core.o += -O3 -mno-global-merge", "CFLAGS_waitwake.o += -O3 -mno-global-merge"],
     ["kernel/futex/core.c", "kernel/futex/waitwake.c"]),
    ("arch/arm64/kernel/Makefile", ["CFLAGS_syscall.o += -O3 -mno-global-merge", "CFLAGS_ptrace.o += -O3 -mno-global-merge"],
     ["arch/arm64/kernel/syscall.c", "arch/arm64/kernel/ptrace.c"]),
    ("arch/arm64/mm/Makefile", ["CFLAGS_fault.o += -O3 -mno-global-merge"],
     ["arch/arm64/mm/fault.c"]),
    ("net/ipv4/netfilter/Makefile", ["CFLAGS_ip_tables.o += -O3 -mno-global-merge"],
     ["net/ipv4/netfilter/ip_tables.c"]),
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
if "op13: default atgc" not in t:
    a_atgc = ("\tif (f2fs_sb_has_blkzoned(sbi))\n"
              "\t\tF2FS_OPTION(sbi).fs_mode = FS_MODE_LFS;\n"
              "\telse\n"
              "\t\tF2FS_OPTION(sbi).fs_mode = FS_MODE_ADAPTIVE;\n")
    if t.count(a_atgc) != 1:
        raise SystemExit("phase2.5: f2fs super.c atgc anchor count != 1")
    r_atgc = ("\tif (f2fs_sb_has_blkzoned(sbi)) {\n"
              "\t\tF2FS_OPTION(sbi).fs_mode = FS_MODE_LFS;\n"
              "\t} else {\n"
              "\t\tF2FS_OPTION(sbi).fs_mode = FS_MODE_ADAPTIVE;\n"
              "\t\tif (!remount && !f2fs_sb_has_readonly(sbi) && !f2fs_is_readonly(sbi))\n"
              "\t\t\tset_opt(sbi, ATGC);\t/* op13: default atgc */\n"
              "\t}\n")
    t = t.replace(a_atgc, r_atgc, 1)
    write(p, t)
    print("phase2.5: f2fs default atgc")


p = need("kernel/irq/cpuhotplug.c")
t = read(p)
if 'pr_debug_ratelimited("IRQ%u: set affinity failed' not in t:
    old = 'pr_warn_ratelimited("IRQ%u: set affinity failed(%d).\\n",'
    if t.count(old) != 1:
        raise SystemExit("phase2.5: cpuhotplug pr_warn anchor count != 1")
    t = t.replace(old, 'pr_debug_ratelimited("IRQ%u: set affinity failed(%d).\\n",', 1)
    write(p, t)
    print("phase2.5: irq cpuhotplug warn -> debug")

p = need("init/Kconfig.gki")
t = read(p)
orig_kg = t
if "select HMM_MIRROR if (DRM && MMU_NOTIFIER)" not in t:
    old_hmm = "\tselect HMM_MIRROR if (DRM)\n"
    if t.count(old_hmm) != 1:
        raise SystemExit("phase2.5: init/Kconfig.gki HMM_MIRROR anchor count != 1")
    t = t.replace(old_hmm, "\tselect HMM_MIRROR if (DRM && MMU_NOTIFIER)\n", 1)
    print("phase2.5: init/Kconfig.gki HMM_MIRROR guarded with MMU_NOTIFIER")
if "select CAN_RX_OFFLOAD if (CAN_DEV && CAN_NETLINK)" not in t:
    old_can = "        select CAN_RX_OFFLOAD\n"
    if t.count(old_can) != 1:
        raise SystemExit("phase2.5: init/Kconfig.gki CAN_RX_OFFLOAD anchor count != 1")
    t = t.replace(old_can, "        select CAN_RX_OFFLOAD if (CAN_DEV && CAN_NETLINK)\n", 1)
    print("phase2.5: init/Kconfig.gki CAN_RX_OFFLOAD guarded with CAN_DEV && CAN_NETLINK")
if t != orig_kg:
    write(p, t)

# 6) 外置模块跳过 DWARF5 调试段（仅当 KBUILD_EXTMOD 非空且 MODVERSIONS/BTF_MODULES 都关：strip 后无意义）
p = need("scripts/Makefile.debug")
t = read(p)
if "op13: skip DWARF on external .ko" not in t:
    a_dbg = "KBUILD_CFLAGS\t+= $(DEBUG_CFLAGS)\n"
    if t.count(a_dbg) != 1:
        raise SystemExit("phase2.5: Makefile.debug KBUILD_CFLAGS anchor count != 1")
    wrap_dbg = ("# op13: skip DWARF on external .ko when MODVERSIONS/BTF_MODULES are off (stripped in build_bootimg.sh)\n"
                "ifneq ($(if $(KBUILD_EXTMOD),,1)$(CONFIG_MODVERSIONS)$(CONFIG_DEBUG_INFO_BTF_MODULES),)\n"
                "KBUILD_CFLAGS += $(DEBUG_CFLAGS)\n"
                "endif\n")
    t = t.replace(a_dbg, wrap_dbg, 1)
    write(p, t)
    print("phase2.5: Makefile.debug extmod DWARF skipped")

# 7) initramfs zstd 多线程（-T0 -16）
p = need("scripts/Makefile.lib")
t = read(p)
if "op13: parallel zstd -T0 -16" not in t:
    a_zstd = "      cmd_zstd = cat $(real-prereqs) | $(ZSTD) -19 > $@"
    if t.count(a_zstd) != 1:
        raise SystemExit("phase2.5: Makefile.lib cmd_zstd anchor count != 1")
    ins_zstd = ("      # op13: parallel zstd -T0 -16\n"
                "      cmd_zstd = cat $(real-prereqs) | $(ZSTD) -T0 -16 > $@")
    t = t.replace(a_zstd, ins_zstd, 1)
    write(p, t)
    print("phase2.5: Makefile.lib zstd -T0 -16")
# 8) arm64 Kconfig：原生 16B 函数对齐（覆盖汇编 SYM_FUNC_START 与全部 .ko）
p = need("arch/arm64/Kconfig")
t = read(p)
if "op13: function alignment 16B" not in t:
    a_fa = "\tselect FUNCTION_ALIGNMENT_4B\n"
    if t.count(a_fa) != 1:
        raise SystemExit("phase2.5: arm64 Kconfig FUNCTION_ALIGNMENT_4B anchor count != 1")
    t = t.replace(a_fa, a_fa + "\t# op13: function alignment 16B\n\tselect FUNCTION_ALIGNMENT_16B\n", 1)
    write(p, t)
    print("phase2.5: arm64 Kconfig select FUNCTION_ALIGNMENT_16B")

# 9) f2fs fill_super：显式 mode=lfs 时清除默认 ATGC（防 ATGC+LFS 共存）
p = need("fs/f2fs/super.c")
t = read(p)
if "op13: clear atgc on explicit lfs" not in t:
    a_atgc2 = ("\tf2fs_apply_options(fc, sb);\n"
               "\n"
               "\terr = f2fs_sanity_check_options(sbi, false);\n")
    if t.count(a_atgc2) != 1:
        raise SystemExit("phase2.5: f2fs fill_super apply_options anchor count != 1")
    r_atgc2 = ("\tf2fs_apply_options(fc, sb);\n"
               "\n"
               "\tif (F2FS_OPTION(sbi).fs_mode == FS_MODE_LFS)\n"
               "\t\tclear_opt(sbi, ATGC);\t/* op13: clear atgc on explicit lfs */\n"
               "\n"
               "\terr = f2fs_sanity_check_options(sbi, false);\n")
    t = t.replace(a_atgc2, r_atgc2, 1)
    write(p, t)
    print("phase2.5: f2fs fill_super clear atgc on explicit lfs")
p = need("kernel/Makefile")
t = read(p)
if "op13: .incbin config_data.gz bypasses ThinLTO cache" not in t:
    a_cfg = "obj-$(CONFIG_IKCONFIG) += configs.o\n"
    if t.count(a_cfg) != 1:
        raise SystemExit("phase2.5: kernel/Makefile configs.o anchor count != 1")
    ins_cfg = "CFLAGS_REMOVE_configs.o += $(CC_FLAGS_LTO)\t# op13: .incbin config_data.gz bypasses ThinLTO cache\n"
    t = t.replace(a_cfg, a_cfg + ins_cfg, 1)
    write(p, t)
    print("phase2.5: kernel/Makefile configs.o LTO removed")
# 10) 外部厂商模块统一放宽 -Wframe-larger-than 到 3072（ARM64 16KiB 栈安全，根治 ThinLTO/-O3 下 camera_extension/peach_v2/msm_drm 2080B > 2048 假报错；主线 vmlinux 维持 2048）
p = need("scripts/Makefile.extrawarn")
t = read(p)
if "op13: extmod frame-larger-than" not in t:
    a_fw = "KBUILD_CFLAGS += -Wframe-larger-than=$(CONFIG_FRAME_WARN)\n"
    if t.count(a_fw) != 1:
        raise SystemExit("phase2.5: Makefile.extrawarn frame-larger-than anchor count != 1")
    ins_fw = ("# op13: extmod frame-larger-than (ARM64 16KiB stack; prevents ThinLTO/-O3 2080B false fails in vendor .ko)\n"
              "ifneq ($(KBUILD_EXTMOD),)\n"
              "KBUILD_CFLAGS += -Wframe-larger-than=3072\n"
              "endif\n")
    t = t.replace(a_fw, a_fw + ins_fw, 1)
    write(p, t)
    print("phase2.5: extmod frame-larger-than 3072")
# 11) 17 个热点厂商 .ko 定向 -O3 -mno-global-merge（Batch 4A+5A）
p = need("scripts/Makefile.lib")
t = read(p)
if "op13: hot vendor .ko -O3" not in t:
    a_cf = "\t\t $(basename_flags) $(modname_flags)\n"
    if t.count(a_cf) != 1:
        raise SystemExit("phase2.5: Makefile.lib basename_flags anchor count != 1")
    ins_cf = ("# op13: hot vendor .ko -O3 -mno-global-merge (Batch 4A+5A)\n"
              "OP13_HOT_MODS := sched_walt msm_kgsl msm_drm ipam oplus_bsp_hybridswap_zram qca_cld3_peach_v2 rmnet_core rmnet_perf rmnet_shs rmnet_offload gsim ipanetm oplus_bsp_synaptics_tcm2 oplus_locking_strategy oplus_binder_strategy sched_penalty qrtr\n"
              "c_flags += $(if $(and $(part-of-module),$(filter $(OP13_HOT_MODS),$(call name-fix-token,$(modname)))),-O3 -mno-global-merge)\n")
    t = t.replace(a_cf, a_cf + ins_cf, 1)
    write(p, t)
    print("phase2.5: Makefile.lib hot vendor .ko -O3 (17 modules)")
# 12) AutoFDO: 禁用 split-machine-functions（LLVM 22 AArch64 冷段 br x0 在 ARM64_BTI_KERNEL 下缺 bti j）
p = need("scripts/Makefile.autofdo")
t = read(p)
if "op13: disable split-machine-functions" not in t:
    for old, new in (
        ("  CFLAGS_AUTOFDO_CLANG += -fsplit-machine-functions\n",
         "  # op13: disable split-machine-functions (LLVM 22 AArch64 br x0 from .cold lacks bti j under ARM64_BTI_KERNEL)\n"),
        ("  RUSTFLAGS_AUTOFDO_CLANG += -Cllvm-args=-split-machine-functions\n",
         "  # op13: disable rust split-machine-functions under ARM64_BTI_KERNEL\n"),
        ("  KBUILD_LDFLAGS += -plugin-opt=-split-machine-functions\n",
         "  # op13: disable lto split-machine-functions under ARM64_BTI_KERNEL\n"),
    ):
        if t.count(old) != 1:
            raise SystemExit("phase2.5: Makefile.autofdo split anchor count != 1")
        t = t.replace(old, new, 1)
    write(p, t)
    print("phase2.5: Makefile.autofdo split-machine-functions disabled (ARM64 BTI safe)")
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

THINLTO_BLOCK = r'''# ---- Phase 2.6: C-ThinLTO（opt/apply.sh 注入）----
if grep -qE '^[[:space:]]*-e LTO_CLANG_THIN$' "$ROOT/opt/gki.conf"; then
	mkdir -p /home/dev/k618/thinlto-cache
	python3 -I - "$C" <<'PY7'
import sys

C = sys.argv[1]


def read(p):
    with open(p, encoding="utf-8") as f:
        return f.read()


def write(p, t):
    with open(p, "w", encoding="utf-8", newline="\n") as f:
        f.write(t)
        f.flush()


# 1) init/Kconfig：放宽 RUST + DEBUG_INFO_BTF + LTO 守卫
p = C + "/init/Kconfig"
t = read(p)
OLD = "depends on !DEBUG_INFO_BTF || (PAHOLE_HAS_LANG_EXCLUDE && !LTO)"
NEW = "depends on !DEBUG_INFO_BTF || PAHOLE_HAS_LANG_EXCLUDE"
if NEW not in t:
    n = t.count(OLD)
    if n != 1:
        raise SystemExit("init/Kconfig guard: expected exactly 1 hit, got %d" % n)
    write(p, t.replace(OLD, NEW, 1))
    print("thinlto: init/Kconfig guard relaxed")

# 2) Makefile：ThinLTO KBUILD_LDFLAGS 升级（缓存目录 + 16g 策略 + 12 jobs + Oryon 后端参数）
p = C + "/Makefile"
t = read(p)
OLD2 = "KBUILD_LDFLAGS += -mllvm -import-instr-limit=5"
NEW2 = ("KBUILD_LDFLAGS += --thinlto-cache-dir=/home/dev/k618/thinlto-cache "
        "--thinlto-cache-policy=cache_size_bytes=16g --thinlto-jobs=12 "
        "$(if $(KBUILD_EXTMOD),,--lto-CGO3) "
        "-mllvm -import-instr-limit=300 -mllvm -inline-threshold=300 "
        "-mllvm -inlinehint-threshold=500 -mllvm -unroll-threshold=300 "
        "-mllvm -partial-unrolling-threshold=16 "
        "-mllvm -enable-ext-tsp-block-placement=1 -mllvm -align-all-nofallthru-blocks=5 "
        "-mllvm -enable-misched=true -mllvm -misched-postra=true "
        "-mllvm -enable-aarch64-lsr-cost-opt -mllvm -enable-aarch64-or-like-select "
        "-mllvm -enable-loop-distribute -mllvm -vectorizer-min-trip-count=2 "
        "-mllvm -enable-global-merge=false -mllvm -aarch64-enable-global-merge=false")
if NEW2 not in t:
    import re as _re2
    pat2 = r'^KBUILD_LDFLAGS \+= (?:-mllvm -import-instr-limit=5|--thinlto-cache-dir=.*)$'
    hits2 = _re2.findall(pat2, t, _re2.M)
    if len(hits2) != 1:
        raise SystemExit("Makefile thinlto anchor: expected exactly 1 hit, got %d" % len(hits2))
    t = _re2.sub(pat2, NEW2, t, count=1, flags=_re2.M)
    write(p, t)
    print("thinlto: Makefile KBUILD_LDFLAGS upgraded")
PY7
	echo "Phase 2.6: C-ThinLTO 注入完成"
fi

'''

PHASE26_BLOCK = r'''# ---- Phase 2.6: LZ4 NEON 与 3 项小甜点（opt/apply.sh 注入）----
python3 -I - "$C" "$ROOT" <<'PY8'
import os
import sys

C, ROOT = sys.argv[1], sys.argv[2]
changed = []


def read(p):
    with open(p, encoding="utf-8") as f:
        return f.read()


def write(p, t):
    with open(p, "w", encoding="utf-8", newline="\n") as f:
        f.write(t)
    changed.append(p)


def need(p):
    if not os.path.exists(p):
        raise SystemExit("phase2.6: missing %s" % p)
    return p


# 1) LZ4 ARMv8 NEON 解压加速
src = need(os.path.join(ROOT, "opt", "lz4armv8", "lz4armv8.S"))
dst = os.path.join(C, "lib", "lz4", "lz4armv8", "lz4armv8.S")
os.makedirs(os.path.dirname(dst), exist_ok=True)
body = read(src)
if (not os.path.exists(dst)) or read(dst) != body:
    with open(dst, "w", encoding="utf-8", newline="\n") as f:
        f.write(body)
    changed.append(dst)
    print("phase2.6: lz4armv8.S -> lib/lz4/lz4armv8/")

mk = need(os.path.join(C, "lib", "lz4", "Makefile"))
t = read(mk)
if ("ccflags-y += -O3\n" in t) and ("ccflags-y += -O3 -mno-global-merge" not in t):
    if t.count("ccflags-y += -O3\n") != 1:
        raise SystemExit("lib/lz4/Makefile: ccflags-y -O3 count != 1")
    write(mk, t.replace("ccflags-y += -O3\n", "ccflags-y += -O3 -mno-global-merge\n", 1))
    print("phase2.6: lib/lz4/Makefile ccflags -O3 -> -O3 -mno-global-merge")
t = read(mk)
if "lz4armv8/lz4armv8.o" not in t:
    if not t.endswith("\n"):
        t += "\n"
    t += ("\n# op13: phase2.6 lz4armv8 NEON\n"
          "ifeq ($(CONFIG_ARM64)$(CONFIG_KERNEL_MODE_NEON),yy)\n"
          "obj-$(CONFIG_LZ4_DECOMPRESS) += lz4armv8/lz4armv8.o\n"
          "endif\n")
    write(mk, t)
    print("phase2.6: lib/lz4/Makefile + lz4armv8.o")

dc = need(os.path.join(C, "lib", "lz4", "lz4_decompress.c"))
t = read(dc)
if "_lz4_decompress_asm" not in t:
    inc = "#include <linux/unaligned.h>\n"
    if t.count(inc) != 1:
        raise SystemExit("lz4_decompress.c: unaligned.h anchor count != 1")
    decl = ("#if defined(CONFIG_ARM64) && defined(CONFIG_KERNEL_MODE_NEON) && !defined(STATIC)\n"
            "#include <asm/simd.h>\n"
            "asmlinkage int _lz4_decompress_asm(u8 **dst_ptr, u8 *dst_begin,\n"
            "\t\t\t\t   u8 *dst_end, const u8 **src_ptr,\n"
            "\t\t\t\t   const u8 *src_end, bool dip);\n"
            "#endif\n")
    t = t.replace(inc, inc + decl, 1)
    anchor = ("\tif ((endOnInput) && unlikely(srcSize == 0))\n"
              "\t\treturn -1;\n")
    if t.count(anchor) != 1:
        raise SystemExit("lz4_decompress.c: srcSize==0 anchor count != 1")
    call = ("\n#if defined(CONFIG_ARM64) && defined(CONFIG_KERNEL_MODE_NEON) && !defined(STATIC)\n"
            "\t/* Skip overlapping buffers (e.g. EROFS in-place maptype=3): dip=false rollback + 63B NEON wildcopy > 48B margin */\n"
            "\tif (endOnInput == endOnInputSize && dict == noDict &&\n"
            "\t    outputSize > 128 && srcSize > 128 &&\n"
            "\t    lowPrefix == (const BYTE *)dst &&\n"
            "\t    ((uintptr_t)ip >= (uintptr_t)oend || (uintptr_t)op >= (uintptr_t)iend) &&\n"
            "\t    may_use_simd()) {\n"
            "\t\tu8 *dst_ptr = op;\n"
            "\t\tconst u8 *src_ptr = ip;\n"
            "\t\tint asm_ret;\n"
            "\n"
            "\t\tscoped_ksimd()\n"
            "\t\t\tasm_ret = _lz4_decompress_asm(&dst_ptr, op,\n"
            "\t\t\t\t\t\t      oend - 128, &src_ptr,\n"
            "\t\t\t\t\t\t      iend - 128, false);\n"
            "\t\tif (unlikely(asm_ret))\n"
            "\t\t\treturn -1;\n"
            "\t\tip = src_ptr;\n"
            "\t\top = dst_ptr;\n"
            "\t\tif (unlikely(ip == iend))\n"
            "\t\t\treturn (int)(((char *)op) - dst);\n"
            "\t\tif (unlikely(ip > iend || op > oend))\n"
            "\t\t\treturn -1;\n"
            "\t}\n"
            "#endif\n")
    t = t.replace(anchor, anchor + call, 1)
    write(dc, t)
    print("phase2.6: lz4_decompress.c NEON fast path")

# 2) F2FS DEF_MIN_FSYNC_BLOCKS 8 -> 20
pth = need(os.path.join(C, "fs", "f2fs", "segment.h"))
t = read(pth)
if "DEF_MIN_FSYNC_BLOCKS\t20" not in t:
    old2 = "#define DEF_MIN_FSYNC_BLOCKS\t8"
    if t.count(old2) != 1:
        raise SystemExit("f2fs segment.h anchor count != 1")
    write(pth, t.replace(old2, "#define DEF_MIN_FSYNC_BLOCKS\t20", 1))
    print("phase2.6: f2fs DEF_MIN_FSYNC_BLOCKS 8 -> 20")

# 3) DAMON min_age 120s -> 30s
pth = need(os.path.join(C, "mm", "damon", "reclaim.c"))
t = read(pth)
if "min_age __read_mostly = 30000000;" not in t:
    old3 = "static unsigned long min_age __read_mostly = 120000000;"
    if t.count(old3) != 1:
        raise SystemExit("damon reclaim min_age anchor count != 1")
    write(pth, t.replace(old3, "static unsigned long min_age __read_mostly = 30000000;", 1))
    print("phase2.6: damon reclaim min_age 120s -> 30s")

# 4) 调度器微调 NEXT_BUDDY / LB_MIN（6.18 EEVDF + CONFIG_SCHED_HRTICK=y 下 HRTICK 保持 false 避免高频 hrtimer/IPI 耗电）
pth = need(os.path.join(C, "kernel", "sched", "features.h"))
t = read(pth)
orig = t
for feat in ("NEXT_BUDDY", "LB_MIN"):
    if "SCHED_FEAT(%s, true)" % feat in t:
        continue
    old4 = "SCHED_FEAT(%s, false)" % feat
    if t.count(old4) != 1:
        raise SystemExit("sched features.h %s anchor count != 1" % feat)
    t = t.replace(old4, "SCHED_FEAT(%s, true)" % feat, 1)
    print("phase2.6: SCHED_FEAT(%s) false -> true" % feat)
if t != orig:
    write(pth, t)

print("phase2.6: %d files changed" % len(changed))
PY8

'''
VENDOR_BLOCK = r'''# ---- Phase 0.5: 提前标记 opt/mods-drop.txt 死模块为已存在，避免白编（opt/apply.sh 注入）----
for d in __DROP__; do
    : > "$HAVE/$d.ko"
    echo "build_vendor: opt 跳过死模块编译 $d.ko"
done

'''

VENDOR_CACHE_HEAD = r'''# ---- op13: vendor-prep-cache（opt/apply.sh 注入）----
VPCACHE=/home/dev/k618/vendor-prep-cache
if [ "${OP13_NO_VENDOR_CACHE:-0}" = "1" ]; then
	echo "[opt] vendor-prep-cache 已禁用（OP13_NO_VENDOR_CACHE=1）"
else
	mkdir -p "$VPCACHE"
fi
vp_key() {
	# v2: 键版本号——v1 缓存保存时 Kbuild 与工作树共享 inode，已被 vendor_kbuild.py 原地改写，换键作废
	local h="v2" r rev f
	for r in "$ROOT/src/mods8750" "$ROOT/src/mods8850" "$ROOT/src/touch-drivers" "$ROOT/src/msm8750"; do
		rev=$(git -C "$r" rev-parse HEAD 2>/dev/null) || return 1
		h="$h$rev"
	done
	for f in "$ROOT/scripts/build_vendor.sh" "$ROOT/scripts/bzl_eval.py" "$ROOT/scripts/vendor_fix618.py" \
		"$ROOT/scripts/par_fix618.py" "$ROOT/scripts/oplus_fix.py" "$ROOT/scripts/tp_fix.py" \
		"$ROOT/scripts/env.sh" "$REF/k618_fix618.py" "$REF/k618_tp_fix.py" \
		"$ROOT/device/op13/oplus-features.config" "$ROOT/out/soc-kconfig/.config"; do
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
# 硬链接解链：vendor_kbuild.py 会 open("Kbuild","w") 原地改写（同一 inode），
# 与缓存共享的 Kbuild 必须先换成独立副本，否则缓存被一起改写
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
	# 保存后紧接着 build 会原地改写工作树的 Kbuild：这次 MISS 运行同样要先解链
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

VENDOR_CACHE_TAIL = r'''	if [ -n "$VK1" ]; then
		vp_save "$P1" "op13-$VK1"
	fi
fi
# ---- op13: opt 修复检查（opt/apply.sh 注入）----
# opt/apply_inject.py 往 scripts/oplus_fix.py 注入的修复，oplus_fix.py 找不到原文时会静默跳过：
# 模块要么悄悄回退成 op15 版，要么（GSI）照样编过但少了修复。prepare（或缓存恢复）之后逐条核对，
# 没落到 op13 树里就中止。每行：<树内路径>|<必须包含的文本>，文本以 ! 开头表示必须不包含。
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
vendor/qcom/opensource/datarmnet-ext/shs/rmnet_shs_main.c|numa_drop_add(&DATARMNETe95ad852b4->
vendor/qcom/opensource/datarmnet-ext/perf/rmnet_perf_tcp.c|!tcp_hashinfo
vendor/oplus/kernel/mm/mm_osvelte/lowmem-dbg.c|kill_pid(task_tgid(bad_process), SIGABRT, 1);
vendor/oplus/kernel/dfr/common/shutdown_detect/shutdown_detect.c|!bdev->bd_inode
vendor/qcom/opensource/dataipa/drivers/platform/msm/gsi/gsi.c|if (ch->props.err_cb)
vendor/qcom/opensource/dataipa/drivers/platform/msm/gsi/gsi.c|if (ev->props.err_cb)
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
	if [ -n "$VK2" ]; then
		vp_save "$P2" "op15-$VK2"
	fi
fi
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
    changed = False
    old = 'export KBUILD_BUILD_TIMESTAMP="Sat Nov 21 00:00:00 UTC 2026"'
    new = 'export KBUILD_BUILD_TIMESTAMP="$(LC_ALL=C date -u)"'
    if old in s:
        s = s.replace(old, new, 1)
        changed = True
        print("[opt] env.sh: KBUILD_BUILD_TIMESTAMP -> 真实时间")
    elif new not in s:
        raise SystemExit("[opt] env.sh: 未找到 KBUILD_BUILD_TIMESTAMP")
    old_id = 'export KBUILD_BUILD_HOST=build-host KBUILD_BUILD_USER=build-user KBUILD_BUILD_VERSION=1'
    new_id = 'export KBUILD_BUILD_HOST="ubuntu-build" KBUILD_BUILD_USER="OnePlus" KBUILD_BUILD_VERSION=1'
    if old_id in s:
        s = s.replace(old_id, new_id, 1)
        changed = True
        print("[opt] env.sh: KBUILD_BUILD_HOST/USER -> ubuntu-build/OnePlus")
    elif new_id not in s:
        raise SystemExit("[opt] env.sh: 未找到 KBUILD_BUILD_HOST/USER 行")
    if changed:
        write(rel, s)

def patch_config_gki():
    rel = "tools/config_gki.sh"
    s = read(rel)
    if "-e KSU_TRACEPOINT_HOOK" in s:
        s = s.replace("-e KSU -e KSU_TRACEPOINT_HOOK", "-e KSU")
        s = s.replace(" KSU KSU_TRACEPOINT_HOOK; do", " KSU; do")
        print("[opt] config_gki.sh: 移除 KSU_TRACEPOINT_HOOK")
    old_kn = "KNAME=-palaziks.ShiftPorts"
    new_kn = 'KNAME="-${KERNEL_SUFFIX:-oneplus13-4k-aosp17}"'
    if old_kn in s:
        s = s.replace(old_kn, new_kn, 1)
        print("[opt] config_gki.sh: KNAME 动态化")
    elif new_kn not in s:
        raise SystemExit("[opt] config_gki.sh: 未找到 KNAME 行")
    gki_lines = [ln.strip() for ln in (root / "opt" / "gki.conf").read_text(encoding="utf-8").split("\n")]
    gki_lines = [ln for ln in gki_lines if ln and not ln.startswith("#")]
    if any(ln == "-d DEBUG_INFO_BTF_MODULES" for ln in gki_lines):
        if " -e MODULE_ALLOW_BTF_MISMATCH" in s:
            s = s.replace(" -e MODULE_ALLOW_BTF_MISMATCH", "")
            print("[opt] config_gki.sh: 已关模块 BTF，移除 -e MODULE_ALLOW_BTF_MISMATCH")
        if " MODULE_ALLOW_BTF_MISMATCH" in s:
            s = s.replace(" MODULE_ALLOW_BTF_MISMATCH", "")
            print("[opt] config_gki.sh: 已关模块 BTF，移除 MODULE_ALLOW_BTF_MISMATCH 断言")
    if any(ln == "-d MODVERSIONS" for ln in gki_lines):
        if " -e GENDWARFKSYMS" in s:
            s = s.replace(" -e GENDWARFKSYMS", "")
            print("[opt] config_gki.sh: 已关 MODVERSIONS，移除 -e GENDWARFKSYMS")
        if " GENDWARFKSYMS" in s:
            s = s.replace(" GENDWARFKSYMS", "")
            print("[opt] config_gki.sh: 已关 MODVERSIONS，移除 GENDWARFKSYMS 断言")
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
    if "SELinux AVC: cache slots and threshold scaled to 32768" in s:
        print("[opt] prep_common.sh: AVC 扩容块已存在，跳过")
        return
    anchor = "# ---- NoMount built-in VFS 路径重定向（opt/apply.sh 注入）----"
    if anchor not in s:
        raise SystemExit("[opt] prep_common.sh: 未找到 NoMount 锚点（先跑 patch_prep_common）")
    s = s.replace(anchor, AVC_BLOCK + anchor, 1)
    print("[opt] prep_common.sh: 注入 SELinux AVC 512 -> 32768")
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

def patch_phase26_thinlto():
    rel = "tools/prep_common.sh"
    s = read(rel)
    if "# ---- Phase 2.6: C-ThinLTO" in s:
        print("[opt] prep_common.sh: Phase 2.6 ThinLTO 块已存在，跳过")
        return
    anchor = "# built-in initramfs (our module layer) unpacked after the bootloader's ramdisks, so it wins"
    if anchor not in s:
        raise SystemExit("[opt] prep_common.sh: 未找到 built-in initramfs 锚点")
    s = s.replace(anchor, THINLTO_BLOCK + anchor, 1)
    print("[opt] prep_common.sh: 注入 Phase 2.6 C-ThinLTO")
    write(rel, s)

def patch_phase26_tweaks():
    rel = "tools/prep_common.sh"
    s = read(rel)
    if "# ---- Phase 2.6: LZ4 NEON 与 3 项小甜点" in s:
        print("[opt] prep_common.sh: Phase 2.6 tweaks 块已存在，跳过")
        return
    anchor = "# built-in initramfs (our module layer) unpacked after the bootloader's ramdisks, so it wins"
    if anchor not in s:
        raise SystemExit("[opt] prep_common.sh: 未找到 built-in initramfs 锚点")
    s = s.replace(anchor, PHASE26_BLOCK + anchor, 1)
    print("[opt] prep_common.sh: 注入 Phase 2.6 LZ4 NEON 与 3 项小甜点")
    write(rel, s)

def patch_oplus_fix():
    rel = "scripts/oplus_fix.py"
    s = read(rel)
    if "msm/gsi/gsi.c" in s:
        print("[opt] oplus_fix.py: GSI err_cb 空指针保护已存在，跳过")
        return
    anchor = (
        '    ("nfc/i2c_drv.c",\n'
        '     "#if 0\\nstatic int nxp_nfc_get_gpio_value(struct device_node *np, int *gpio_value)\\n",\n'
        '     "#if 1\\t/* op13: OnePlus\' ID-GPIO readers, used again (scripts/oplus_fix.py) */\\n"\n'
        '     "static int nxp_nfc_get_gpio_value(struct device_node *np, int *gpio_value)\\n"),\n'
        ']\n'
    )
    if s.count(anchor) != 1:
        raise SystemExit("[opt] oplus_fix.py: EDITS 末尾锚点 count != 1")
    ins = (
        '    # GSI err_cb 在未分配的 channel/event 上为 NULL；6.18 回移 9679077 后，\n'
        '    # gsi_handle_irq() 对该类日志直接丢弃，不再空指针解引用\n'
        '    ("msm/gsi/gsi.c",\n'
        '     "\\t\\tch->props.err_cb(&chan_notify);\\n",\n'
        '     "\\t\\tif (ch->props.err_cb)\\t/* op13: none on a channel not allocated (9679077) */\\n"\n'
        '     "\\t\\t\\tch->props.err_cb(&chan_notify);\\n"\n'
        '     "\\t\\telse\\n"\n'
        '     "\\t\\t\\tGSIERR(\\"ch %u not allocated: error 0x%x ignored\\\\n\\", log->virt_idx, err);\\n"),\n'
        '    ("msm/gsi/gsi.c",\n'
        '     "\\t\\tev->props.err_cb(&evt_notify);\\n",\n'
        '     "\\t\\tif (ev->props.err_cb)\\t/* op13: none on a ring not allocated (9679077) */\\n"\n'
        '     "\\t\\t\\tev->props.err_cb(&evt_notify);\\n"\n'
        '     "\\t\\telse\\n"\n'
        '     "\\t\\t\\tGSIERR(\\"ev %u not allocated: error 0x%x ignored\\\\n\\", log->virt_idx, err);\\n"),\n'
    )
    s = s.replace(anchor, anchor[:-2] + ins + "]\n", 1)
    write(rel, s)
    print("[opt] oplus_fix.py: 注入上游 9679077 GSI err_cb 空指针保护 (2 edits)")

def patch_oplus_fix_rmnet_shs():
    # OnePlus 13 的 datarmnet-ext/shs 是混淆源码，softnet_data 的 dropped 计数在
    # "atomic_inc(&X->\ndropped);" 处跨行；参考仓库 k618_tp_fix.py 的规则只认 OnePlus 15 的明文写法，
    # 漏掉后 op13 rmnet_shs 编译失败，build_vendor 静默改用 OnePlus 15 的 rmnet_shs.ko——其
    # /proc/shs 只有 rmnet_shs_global，原厂 shsusrd 需要的 rmnet_shs_caps/flows/fflows/netdev
    # 全部缺失，mmap 失败后无限重连。6.18 起该字段是 struct numa_drop_counters drop_counters，
    # 写法与 net/core/dev.c 相同：numa_drop_add(&sd->drop_counters, 1)。保留换行，行号不变。
    rel = "scripts/oplus_fix.py"
    s = read(rel)
    marker = "op13: rmnet_shs softnet drop_counters"
    if marker in s:
        print("[opt] oplus_fix.py: rmnet_shs drop_counters 修复已存在，跳过")
        return
    anchor = "EDITS = [\n"
    if s.count(anchor) != 1:
        raise SystemExit("[opt] oplus_fix.py: EDITS 起始锚点 count != 1")
    ins = (
        '    # ' + marker + ' (opt/apply_inject.py): 6.18 softnet_data.dropped -> drop_counters,\n'
        '    # OnePlus 13 混淆源码里跨行，参考仓库的规则匹配不到（OnePlus 15 明文版由 tp_fix.py 处理）\n'
        '    ("datarmnet-ext/shs/rmnet_shs_main.c",\n'
        '     "rps_input_queue_head_incr(DATARMNETe95ad852b4);atomic_inc(&DATARMNETe95ad852b4->\\n"\n'
        '     "dropped);",\n'
        '     "rps_input_queue_head_incr(DATARMNETe95ad852b4);numa_drop_add(&DATARMNETe95ad852b4->\\n"\n'
        '     "drop_counters,1);"),\n'
    )
    s = s.replace(anchor, anchor + ins, 1)
    write(rel, s)
    print("[opt] oplus_fix.py: 注入 op13 rmnet_shs softnet drop_counters 修复")

def patch_oplus_fix_op13_fallbacks():
    # pass 1 里 OnePlus 13 自己的版本编译/链接失败、被 build_vendor 静默换成 OnePlus 15 版本的模块
    # （CI run 48069075473），其中换成 op15 会带来负面影响的这几个，改成 op13 原生源码能编过：
    # - rmnet_perf：其余 11 个 datarmnet 模块都是 op13 的，混一个 op15 的进去，MODVERSIONS=n 时
    #   与 op13 rmnet_core 的结构体布局差异不会在加载时被发现。6.18 的 inet_lookup_established /
    #   __inet6_lookup_established 去掉了 hashinfo 参数，op13 混淆源码里两处 &tcp_hashinfo 跨行。
    # - mm_osvelte：op13 的 zram_opt、uxmem_opt 等链接它的导出符号，换成 op15 等于跨树混用
    #   （mm-config.h 等布局不同）。6.18 不导出 do_send_sig_info；kill_pid(task_tgid(p), sig, 1)
    #   走 kill_pid_info → group_send_sig_info → do_send_sig_info(..., PIDTYPE_TGID)，SEND_SIG_PRIV
    #   不做权限检查，与原调用等价。
    # - shutdown_detect：op15 版缺少 op13 的 102/103 触发命令、开机恢复上次关机记录的线程、
    #   高温老化版本跳过 dump 的保护。6.10 起 block_device 没有 bd_inode，改用
    #   bd_mapping->host（与 op15 的 6.12 分支相同）。
    # （io_metrics 由 opt/common-patches/0003 导出 f2fs tracepoint 解决；memleak_detect 见 opt/mods-drop.txt；
    #  kmsg_wb / last_boot_reason / kswapd_opt / proactive_compact 的 op15 版就是 op13 版的 6.12 移植，保留。）
    rel = "scripts/oplus_fix.py"
    s = read(rel)
    marker = "op13: pass-1 fallbacks to op15"
    if marker in s:
        print("[opt] oplus_fix.py: op13 回退 op15 模块修复已存在，跳过")
        return
    anchor = "EDITS = [\n"
    if s.count(anchor) != 1:
        raise SystemExit("[opt] oplus_fix.py: EDITS 起始锚点 count != 1")
    ins = (
        '    # ' + marker + ' (opt/apply_inject.py patch_oplus_fix_op13_fallbacks)\n'
        '    ("datarmnet-ext/perf/rmnet_perf_tcp.c",\n'
        '     "inet_lookup_established(net,&tcp_hashinfo,DATARMNET3396919a68->\\n",\n'
        '     "inet_lookup_established(net,DATARMNET3396919a68->\\n"),\n'
        '    ("datarmnet-ext/perf/rmnet_perf_tcp.c",\n'
        '     "return __inet6_lookup_established(net,&\\ntcp_hashinfo,&DATARMNET3396919a68->",\n'
        '     "return __inet6_lookup_established(net,\\n&DATARMNET3396919a68->"),\n'
        '    ("mm_osvelte/lowmem-dbg.c",\n'
        '     "\\t\\tdo_send_sig_info(SIGABRT, SEND_SIG_PRIV, bad_process, PIDTYPE_TGID);\\n",\n'
        '     "\\t\\t/* op13: do_send_sig_info is not exported on 6.18; the same TGID-wide, privileged send */\\n"\n'
        '     "\\t\\tkill_pid(task_tgid(bad_process), SIGABRT, 1);\\n"),\n'
        '    ("shutdown_detect/shutdown_detect.c",\n'
        '     "\\tdev_map_file.f_mapping = bdev->bd_inode->i_mapping;\\n"\n'
        '     "\\tdev_map_file.f_flags = O_DSYNC | __O_SYNC | O_NOATIME;\\n"\n'
        '     "\\tdev_map_file.f_inode = bdev->bd_inode;\\n",\n'
        '     "\\t/* op13: no bd_inode since 6.10 -- the bdev inode is bd_mapping\'s host */\\n"\n'
        '     "\\tdev_map_file.f_mapping = bdev->bd_mapping->host->i_mapping;\\n"\n'
        '     "\\tdev_map_file.f_flags = O_DSYNC | __O_SYNC | O_NOATIME;\\n"\n'
        '     "\\tdev_map_file.f_inode = bdev->bd_mapping->host;\\n",\n'
        '     "bdev_file_open_by_dev(dev, BLK_OPEN_READ | BLK_OPEN_WRITE | BLK_OPEN_EXCL, THIS_MODULE, NULL)"),\n'
    )
    s = s.replace(anchor, anchor + ins, 1)
    write(rel, s)
    print("[opt] oplus_fix.py: 注入 op13 回退 op15 模块修复（rmnet_perf / mm_osvelte / shutdown_detect）")
def patch_build_vendor():
    rel = "scripts/build_vendor.sh"
    s = read(rel)
    drop = [ln.strip() for ln in (root / "opt" / "mods-drop.txt").read_text(encoding="utf-8").split("\n")
            if ln.strip() and not ln.strip().startswith("#")]
    if "opt 跳过死模块编译" not in s and drop:
        anchor = 'SYMS="$S/Module.symvers'
        if anchor not in s:
            raise SystemExit("[opt] build_vendor.sh: 未找到 SYMS 锚点")
        # oplus_lock_torture 会二次编译成功（CI 曾因此假红叉）；build_vendor 只提前跳过两份死 WiFi，
        # build_bootimg.sh 仍按完整 opt/mods-drop.txt 兜底剔除全部 3 个模块。
        drop_v = [d for d in drop if d != "oplus_lock_torture"]
        s = s.replace(anchor, VENDOR_BLOCK.replace("__DROP__", " ".join(drop_v)) + anchor, 1)
        print("[opt] build_vendor.sh: 注入死模块提前跳过 " + " ".join(drop_v))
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
        m2 = _re.search(r'^[ \t]*P2=\$W/op15\n([ \t]*prepare "\$P2" "\$ROOT/src/mods8850" 6\.12\n)', s, _re.M)
        if not m2:
            raise SystemExit("[opt] build_vendor.sh: 未找到 P2 prepare 锚点")
        s = s[:m2.start()] + m2.group(0).split('prepare')[0] + VENDOR_CACHE_P2 + s[m2.end():]
        print("[opt] build_vendor.sh: 注入 vendor-prep-cache（op13/op15 预处理缓存 + pass1 peach 跳过）")
    write(rel, s)

def patch_build_gki():
    rel = "scripts/build_gki.sh"
    s = read(rel)
    changed = False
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
        new = [
            '_OP13_KREL=$(cat "$O/include/config/kernel.release")',
            '_OP13_WANT_SFX="${KERNEL_SUFFIX:-oneplus13-4k-aosp17}"',
            'case "$_OP13_KREL" in',
            '\t6.18.*-"$_OP13_WANT_SFX") ;;',
            '\t*) echo "build_gki: kernel release is $_OP13_KREL (want 6.18.*-$_OP13_WANT_SFX)"; exit 1 ;;',
            'esac',
        ]
        lines[i:i + 2] = new
        s = "\n".join(lines)
        changed = True
        print("[opt] build_gki.sh: kernel release 校验改为 kernel_suffix 动态匹配")
    if "_OP13_AFDO" not in s:
        anchor = '{ "${KMAKE[@]}" -j"$J" security/selinux/ && "${KMAKE[@]}" -j"$J" Image modules; } > "$ROOT/out/gki-build.log" 2>&1 || {'
        if s.count(anchor) != 1:
            raise SystemExit("[opt] build_gki.sh: 未找到 AutoFDO 注入锚点")
        ins = (
            '_OP13_AFDO=()\n'
            'if [ -s "$ROOT/opt/afdo/kernel-run44.afdo" ]; then\n'
            '\t_OP13_AFDO=(CLANG_AUTOFDO_PROFILE="$ROOT/opt/afdo/kernel-run44.afdo")\n'
            '\techo "build_gki: AutoFDO profile=$ROOT/opt/afdo/kernel-run44.afdo ($(stat -c %s "$ROOT/opt/afdo/kernel-run44.afdo") B)"\n'
            'fi\n'
            '{ "${KMAKE[@]}" "${_OP13_AFDO[@]}" -j"$J" security/selinux/ && "${KMAKE[@]}" "${_OP13_AFDO[@]}" -j"$J" Image modules; } > "$ROOT/out/gki-build.log" 2>&1 || {'
        )
        s = s.replace(anchor, ins, 1)
        changed = True
        print("[opt] build_gki.sh: 注入 CLANG_AUTOFDO_PROFILE（Run #44 双场景 FS-AutoFDO）")
    if changed:
        write(rel, s)


def patch_build_bootimg():
    rel = "scripts/build_bootimg.sh"
    s = read(rel)
    if daily:
        lines = s.split("\n")
        found = False
        for i, ln in enumerate(lines):
            if ln.startswith("CMDLINE=${CMDLINE:-"):
                found = True
                ln = ln.replace(" op13_hold_reboot=1", "").replace(" op13_deadline=60", "")
                ln = ln.replace(" panic=0}", "}")
                # 上游改写该行时必须报错：静默跳过会让日用包带着调试参数（挂起重启、panic 不重启）出厂
                for tok in ("op13_hold_reboot=", "op13_deadline=", "panic=0"):
                    if tok in ln:
                        raise SystemExit("[opt] build_bootimg.sh: daily_mode 未能清除 CMDLINE 中的 " + tok)
                lines[i] = ln
                print("[opt] build_bootimg.sh: daily_mode 清理 CMDLINE")
                break
        if not found:
            raise SystemExit("[opt] build_bootimg.sh: 未找到 CMDLINE=${CMDLINE:- 行（daily_mode）")
        s = "\n".join(lines)
    drop = [ln.strip() for ln in (root / "opt" / "mods-drop.txt").read_text(encoding="utf-8").split("\n")
            if ln.strip() and not ln.strip().startswith("#")]
    if "OP13_MODS_DROP" not in s and drop:
        anchor = "for d in qcom-dload-mode"
        if anchor not in s:
            raise SystemExit("[opt] build_bootimg.sh: 未找到 rm -f 死模块行")
        s = s.replace(anchor, DROPPED_BLOCK.replace("__DROP__", " ".join(drop)) + anchor, 1)
        print("[opt] build_bootimg.sh: 注入死模块裁剪 " + " ".join(drop))
    if "INITRAMFS_COMPRESSION_LZ4" not in s:
        old = "-d INITRAMFS_FORCE"
        new = old + " -d INITRAMFS_COMPRESSION_NONE -d INITRAMFS_COMPRESSION_GZIP -d INITRAMFS_COMPRESSION_ZSTD -e RD_LZ4 -e INITRAMFS_COMPRESSION_LZ4"
        if old not in s:
            raise SystemExit("[opt] build_bootimg.sh: 未找到 relink INITRAMFS_FORCE")
        s = s.replace(old, new, 1)
        print("[opt] build_bootimg.sh: relink 注入 LZ4 压缩（lz4 -l -12 --favor-decSpeed）")
    # ---- Phase 1A: 跳过无用 boot.img 二次 relink（每次省 ~55 s）----
    old_relink = 'relink "$B/initramfs.cpio" "$B/boot.img"'
    if old_relink in s:
        s = s.replace(old_relink, "# [opt] skipped unused boot.img relink (~55s saved)", 1)
        print("[opt] build_bootimg.sh: 跳过 boot.img 的二次 relink（省 ~55 s）")
    # 末尾的大小/哈希报告仍指向已不生成的 boot.img（只打印 No such file）：改报 boot-full.img
    old_report = ('ls -la "$B/boot.img" | awk \'{print "build_bootimg: boot.img", $5, "bytes"}\'\n'
                  'sha256sum "$B/boot.img" | cut -c1-16\n')
    if old_report in s:
        s = s.replace(old_report,
                      'ls -la "$B/boot-full.img" | awk \'{print "build_bootimg: boot-full.img", $5, "bytes"}\'\n'
                      'sha256sum "$B/boot-full.img" | cut -c1-16\n', 1)
        print("[opt] build_bootimg.sh: 末尾报告改为 boot-full.img")

    if "boot-full-flash.img" not in s:
        anchor = 'relink "$B/initramfs-full.cpio" "$B/boot-full.img"'
        if anchor not in s:
            raise SystemExit("[opt] build_bootimg.sh: 未找到 relink full 调用")
        s = s.replace(anchor, anchor + FLASH_BLOCK, 1)
        print("[opt] build_bootimg.sh: 追加 boot-full-flash.img 产出")
    if "op13: parallel strip+sign" not in s:
        i0 = s.find('for f in $(find "$S" -name ')
        i1 = s.find("\ndone\n", i0)
        if i0 < 0 or i1 < 0:
            raise SystemExit("[opt] build_bootimg.sh: 未找到 strip 循环")
        nl = s.find("\n", i1 + 1) + 1
        s = s[:i0] + PARALLEL_STRIP_BLOCK + s[nl:]
        print("[opt] build_bootimg.sh: strip+sign 改为并发（xargs -P）")
    if "_OP13_AFDO" not in s:
        ra = '\t"${KMAKE[@]}" -j"$J" Image > "$B/relink.log" 2>&1 || { tail -30 "$B/relink.log"; exit 1; }'
        if s.count(ra) != 1:
            raise SystemExit("[opt] build_bootimg.sh: 未找到 relink Image 锚点")
        ri = (
            '\t_OP13_AFDO=()\n'
            '\t[ -s "$ROOT/opt/afdo/kernel-run44.afdo" ] && _OP13_AFDO=(CLANG_AUTOFDO_PROFILE="$ROOT/opt/afdo/kernel-run44.afdo")\n'
            '\t"${KMAKE[@]}" "${_OP13_AFDO[@]}" -j"$J" Image > "$B/relink.log" 2>&1 || { tail -30 "$B/relink.log"; exit 1; }'
        )
        s = s.replace(ra, ri, 1)
        print("[opt] build_bootimg.sh: relink 透传 CLANG_AUTOFDO_PROFILE")
    write(rel, s)

if __name__ == "__main__":
    patch_env_sh()
    patch_config_gki()
    patch_build_gki()
    patch_prep_common()
    patch_prep_common_avc()
    patch_phase2_mtune()
    patch_common_patches()
    patch_phase25_tweaks()
    patch_phase26_thinlto()
    patch_phase26_tweaks()
    patch_oplus_fix()
    patch_oplus_fix_rmnet_shs()
    patch_oplus_fix_op13_fallbacks()
    patch_build_vendor()
    patch_build_bootimg()
    print("[opt] apply_inject 完成")
