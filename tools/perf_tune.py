#!/usr/bin/env python3
"""perf_tune.py <kernel src> <perf dir>: the performance tuning's source changes to ACK 6.18, run by
tools/prep_common.sh with OP13_PERF=1 (its configuration: perf/gki.conf, tools/config_gki.sh).
From walunt236/op13_kernel_6.18 (opt/apply_inject.py), on 6.18.67:

- ADIOS (I/O scheduler) and BBRv3 (TCP congestion control), perf/patches
- code generation for the OnePlus 13's Oryon cores (-mtune=oryon-1, armv8.6-a), -O3 on the hot
  paths of the kernel and of 17 vendor modules, ThinLTO, 16-byte function alignment
- LZ4 decompression with NEON (EROFS, zram), perf/lz4armv8.S
- f2fs (background GC merged, ATGC, urgent GC every 50 ms, fsync threshold), dentry cache pressure,
  DAMON reclaim age, NEXT_BUDDY/LB_MIN, a larger SELinux AVC cache

Each change is checked against its anchor (exactly one hit) and skipped once made. Idempotent."""

import os
import re
import shutil
import subprocess
import sys

C = PERF = None
changed = []


def path(rel):
    p = os.path.join(C, rel)
    if not os.path.exists(p):
        sys.exit(f"perf_tune: {rel} missing")
    return p


def read(rel):
    return open(path(rel), encoding="utf-8", errors="surrogateescape").read()


def write(rel, text):
    with open(os.path.join(C, rel), "w", encoding="utf-8", errors="surrogateescape", newline="") as f:
        f.write(text)
    changed.append(rel)


def edit(rel, old, new, done=None):
    """old -> new in rel, once; skipped when `done` (default: new) is already there"""
    t = read(rel)
    if (done or new) in t:
        return
    if t.count(old) != 1:
        sys.exit(f"perf_tune: {rel}: anchor found {t.count(old)} times: {old[:70]!r}")
    write(rel, t.replace(old, new, 1))


def clang_takes(*flags):
    """the compiler on PATH (scripts/env.sh's) accepts these flags"""
    r = subprocess.run(["clang", "--target=aarch64-linux-gnu", "-x", "c", "-c", "-", "-o", os.devnull, *flags],
                       input=b"int f(int a) { return a + 1; }\n", capture_output=True)
    return r.returncode == 0


# ---- ADIOS and BBRv3 ----
def patches():
    for p in sorted(os.listdir(os.path.join(PERF, "patches"))):
        pp = os.path.join(PERF, "patches", p)
        git = ["git", "-C", C, "apply"]
        if subprocess.run(git + ["--reverse", "--check", pp], capture_output=True).returncode == 0:
            continue
        r = subprocess.run(git + ["--check", pp], capture_output=True, text=True)
        if r.returncode:
            sys.exit(f"perf_tune: {p} does not apply:\n{r.stderr[-1500:]}")
        subprocess.run(git + [pp], check=True)
        changed.append(p)


# ---- code generation ----
POLLY = "-mllvm -polly -mllvm -polly-vectorizer=stripmine"
O3 = "-O3 -mno-global-merge"	# LLVM's GlobalMerge at -O3 breaks the per-CPU variables' BTF


def codegen():
    tune = ("-mtune=oryon-1 -march=armv8.6-a+crc+lse+rcpc+rng+ssbs -fno-semantic-interposition "
            "-fno-math-errno -falign-loops=32 -mllvm -enable-ext-tsp-block-placement=1 "
            "-mllvm -inline-threshold=300 -mllvm -inlinehint-threshold=500 -mllvm -unroll-threshold=300 "
            "-mllvm -partial-unrolling-threshold=16 -mllvm -enable-load-pre -mllvm -enable-constraint-elimination "
            "-mllvm -align-all-nofallthru-blocks=5 -mllvm -enable-misched=true -mllvm -misched-postra=true "
            "-mllvm -enable-aarch64-lsr-cost-opt -mllvm -enable-aarch64-or-like-select "
            "-mllvm -enable-loop-distribute -mllvm -vectorizer-min-trip-count=2")
    if not clang_takes(*tune.split()):
        sys.exit("perf_tune: the compiler refuses the Oryon tuning flags (LLVM 22 needed)")
    polly = POLLY if clang_takes("-O3", *POLLY.split()) else ""
    if not polly:
        print("perf_tune: the compiler has no Polly: its loop optimisations left out")
    # arch/arm64/Makefile: for the kernel and every module built against it
    edit("arch/arm64/Makefile", "CC_FLAGS_NO_FPU\t:= -mgeneral-regs-only\n",
         "CC_FLAGS_NO_FPU\t:= -mgeneral-regs-only\n# op13 perf: Oryon (tools/perf_tune.py)\n"
         f"KBUILD_CFLAGS += {tune}\n", done="# op13 perf: Oryon")

    # -O3 on the hot paths (per object, or the whole directory)
    o3 = {
        "block": ["adios", "blk-cgroup"],
        "drivers/android": ["binder", "binder_alloc"],
        "kernel/sched": ["fair", "core"],
        "mm": ["slub", "page_alloc", "memory", "filemap", "memcontrol", "memcontrol-v1", "rmap",
               "pgtable-generic", "vmscan", "vmstat", "mmap_lock", "swap", "vmalloc", "mprotect"],
        "fs/f2fs": ["data", "node", "file", "compress"],
        "fs": ["dcache", "namei", "file", "seq_file", "file_table", "read_write"],
        "net/core": ["dev", "skbuff"],
        "net/ipv4": ["tcp", "tcp_input", "tcp_output", "tcp_bbr", "tcp_rate"],
        "security/selinux": ["avc", "hooks"],
        "kernel/locking": ["spinlock", "qspinlock", "rwsem", "mutex"],
        "kernel/time": ["sched_clock", "tick-sched"],
        "fs/proc": ["task_mmu"],
        "kernel": ["softirq", "workqueue", "seccomp"],
        "kernel/futex": ["core", "waitwake"],
        "arch/arm64/kernel": ["syscall", "ptrace"],
        "arch/arm64/mm": ["fault"],
        "net/ipv4/netfilter": ["ip_tables"],
    }
    whole = {"lib/zstd": f"{O3} {polly}", "lib": O3, "lib/crc": f"{O3} {polly}",
             "lib/crypto": f"{O3} {polly}", "crypto": O3}
    mark = "# op13 perf: -O3 (tools/perf_tune.py)\n"
    for d in sorted(set(o3) | set(whole)):
        rel = f"{d}/Makefile"
        if mark in read(rel):
            continue
        for o in o3.get(d, []):
            path(f"{d}/{o}.c")
        lines = [f"CFLAGS_{o}.o += {O3}" for o in o3.get(d, [])]
        if d in whole:
            lines.append(f"ccflags-y += {whole[d].strip()}")
        t = read(rel)
        write(rel, t + ("" if t.endswith("\n") else "\n") + mark + "\n".join(lines) + "\n")
    # lib/lz4 has its own -O3
    edit("lib/lz4/Makefile", "ccflags-y += -O3\n", f"ccflags-y += {O3}\n")

    # 17 hot vendor modules at -O3 (Makefile.lib's c_flags, by module name)
    hot = ("sched_walt msm_kgsl msm_drm ipam oplus_bsp_hybridswap_zram qca_cld3_peach_v2 rmnet_core "
           "rmnet_perf rmnet_shs rmnet_offload gsim ipanetm oplus_bsp_synaptics_tcm2 oplus_locking_strategy "
           "oplus_binder_strategy sched_penalty qrtr")
    edit("scripts/Makefile.lib", "\t\t $(basename_flags) $(modname_flags)\n",
         "\t\t $(basename_flags) $(modname_flags)\n# op13 perf: hot vendor modules at -O3 (tools/perf_tune.py)\n"
         f"OP13_HOT_MODS := {hot}\n"
         f"c_flags += $(if $(and $(part-of-module),$(filter $(OP13_HOT_MODS),$(call name-fix-token,$(modname)))),{O3})\n",
         done="# op13 perf: hot vendor modules")
    # inlining at -O3 and under LTO grows some vendor functions' frames past 2 KB (camera_extension,
    # qca_cld3_peach_v2): 3 KB for modules built outside the tree (16 KB stacks); the kernel's stays
    edit("scripts/Makefile.extrawarn", "KBUILD_CFLAGS += -Wframe-larger-than=$(CONFIG_FRAME_WARN)\n",
         "KBUILD_CFLAGS += -Wframe-larger-than=$(CONFIG_FRAME_WARN)\n"
         "# op13 perf: external modules' frames (tools/perf_tune.py)\n"
         "ifneq ($(KBUILD_EXTMOD),)\nKBUILD_CFLAGS += -Wframe-larger-than=3072\nendif\n",
         done="# op13 perf: external modules' frames")
    # no DWARF for external modules when nothing reads it (no MODVERSIONS, no module BTF): stripped anyway
    edit("scripts/Makefile.debug", "KBUILD_CFLAGS\t+= $(DEBUG_CFLAGS)\n",
         "# op13 perf: no DWARF for external modules nothing reads it from (tools/perf_tune.py)\n"
         "ifneq ($(if $(KBUILD_EXTMOD),,1)$(CONFIG_MODVERSIONS)$(CONFIG_DEBUG_INFO_BTF_MODULES),)\n"
         "KBUILD_CFLAGS += $(DEBUG_CFLAGS)\nendif\n", done="# op13 perf: no DWARF")
    # 16-byte function alignment (FUNCTION_ALIGNMENT 16, perf/gki.conf), assembly included
    edit("arch/arm64/Kconfig", "\tselect FUNCTION_ALIGNMENT_4B\n",
         "\tselect FUNCTION_ALIGNMENT_4B\n\tselect FUNCTION_ALIGNMENT_16B\t# op13 perf\n")
    edit("arch/arm64/lib/clear_page.S", "SYM_FUNC_START(__pi_clear_page)", "\t.p2align 4\nSYM_FUNC_START(__pi_clear_page)")


def thinlto():
    # Rust with BTF under LTO: pahole excludes the Rust units by language
    edit("init/Kconfig", "depends on !DEBUG_INFO_BTF || (PAHOLE_HAS_LANG_EXCLUDE && !LTO)",
         "depends on !DEBUG_INFO_BTF || PAHOLE_HAS_LANG_EXCLUDE")
    # the ThinLTO backend: its cache in the object tree, its parallel jobs capped when OP13_LTO_JOBS
    # is set (CI: the runner's memory), -O3 code generation for the kernel (not for
    # external modules: qca_cld3_peach_v2's stack), the Oryon tuning's inlining
    edit("Makefile", "KBUILD_LDFLAGS += -mllvm -import-instr-limit=5\n",
         "# op13 perf: the ThinLTO backend (tools/perf_tune.py)\n"
         "KBUILD_LDFLAGS += --thinlto-cache-dir=$(objtree)/.thinlto-cache --thinlto-cache-policy=cache_size_bytes=8g "
         "$(if $(OP13_LTO_JOBS),--thinlto-jobs=$(OP13_LTO_JOBS)) "
         "$(if $(KBUILD_EXTMOD),,--lto-CGO3) "
         "-mllvm -import-instr-limit=300 -mllvm -inline-threshold=300 -mllvm -inlinehint-threshold=500 "
         "-mllvm -unroll-threshold=300 -mllvm -partial-unrolling-threshold=16 "
         "-mllvm -enable-ext-tsp-block-placement=1 -mllvm -align-all-nofallthru-blocks=5 "
         "-mllvm -enable-misched=true -mllvm -misched-postra=true -mllvm -enable-aarch64-lsr-cost-opt "
         "-mllvm -enable-aarch64-or-like-select -mllvm -enable-loop-distribute -mllvm -vectorizer-min-trip-count=2 "
         "-mllvm -enable-global-merge=false -mllvm -aarch64-enable-global-merge=false\n",
         done="# op13 perf: the ThinLTO backend")
    # config_data.gz is .incbin'd: under LTO the cache kept an old one
    edit("kernel/Makefile", "obj-$(CONFIG_IKCONFIG) += configs.o\n",
         "obj-$(CONFIG_IKCONFIG) += configs.o\nCFLAGS_REMOVE_configs.o += $(CC_FLAGS_LTO)\t# op13 perf\n")
    # AutoFDO (perf/kernel.afdo, scripts/build_gki.sh): no machine-function splitting -- LLVM 22 jumps
    # into the split-off cold parts without a BTI landing pad
    for old in ("  CFLAGS_AUTOFDO_CLANG += -fsplit-machine-functions\n",
                "  RUSTFLAGS_AUTOFDO_CLANG += -Cllvm-args=-split-machine-functions\n",
                "  KBUILD_LDFLAGS += $(call ld-option,-plugin-opt=-function-splitting=all,-plugin-opt=-split-machine-functions)\n"):
        edit("scripts/Makefile.autofdo", old, "  # op13 perf: no machine-function splitting (BTI)\n" + "#" + old.lstrip(),
             done="#" + old.lstrip())


def lz4():
    dst = os.path.join(C, "lib/lz4/lz4armv8/lz4armv8.S")
    src = os.path.join(PERF, "lz4armv8.S")
    if not os.path.exists(dst) or open(dst, "rb").read() != open(src, "rb").read():
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        shutil.copyfile(src, dst)
        changed.append("lib/lz4/lz4armv8/lz4armv8.S")
    t = read("lib/lz4/Makefile")
    if "lz4armv8/lz4armv8.o" not in t:
        write("lib/lz4/Makefile", t + "\n# op13 perf: NEON decompression (tools/perf_tune.py)\n"
              "ifeq ($(CONFIG_ARM64)$(CONFIG_KERNEL_MODE_NEON),yy)\n"
              "obj-$(CONFIG_LZ4_DECOMPRESS) += lz4armv8/lz4armv8.o\nendif\n")
    rel = "lib/lz4/lz4_decompress.c"
    edit(rel, "#include <linux/unaligned.h>\n",
         "#include <linux/unaligned.h>\n"
         "#if defined(CONFIG_ARM64) && defined(CONFIG_KERNEL_MODE_NEON) && !defined(STATIC)\n"
         "#include <asm/simd.h>\t/* op13 perf: NEON decompression (tools/perf_tune.py) */\n"
         "asmlinkage int _lz4_decompress_asm(u8 **dst_ptr, u8 *dst_begin, u8 *dst_end,\n"
         "\t\t\t\t   const u8 **src_ptr, const u8 *src_end, bool dip);\n"
         "#endif\n", done="_lz4_decompress_asm(u8 **dst_ptr")
    # the NEON path for whole blocks into a buffer apart from the input only: EROFS decompresses in
    # place (input and output overlapping), and the assembly copies 63 bytes past its margin
    edit(rel, "\tif ((endOnInput) && unlikely(srcSize == 0))\n\t\treturn -1;\n",
         "\tif ((endOnInput) && unlikely(srcSize == 0))\n\t\treturn -1;\n"
         "\n#if defined(CONFIG_ARM64) && defined(CONFIG_KERNEL_MODE_NEON) && !defined(STATIC)\n"
         "\tif (endOnInput == endOnInputSize && dict == noDict &&\n"
         "\t    outputSize > 128 && srcSize > 128 &&\n"
         "\t    lowPrefix == (const BYTE *)dst &&\n"
         "\t    ((uintptr_t)ip >= (uintptr_t)oend || (uintptr_t)op >= (uintptr_t)iend) &&\n"
         "\t    may_use_simd()) {\n"
         "\t\tu8 *dst_ptr = op;\n\t\tconst u8 *src_ptr = ip;\n\t\tint asm_ret;\n\n"
         "\t\tscoped_ksimd()\n"
         "\t\t\tasm_ret = _lz4_decompress_asm(&dst_ptr, op, oend - 128,\n"
         "\t\t\t\t\t\t      &src_ptr, iend - 128, false);\n"
         "\t\tif (unlikely(asm_ret))\n\t\t\treturn -1;\n"
         "\t\tip = src_ptr;\n\t\top = dst_ptr;\n"
         "\t\tif (unlikely(ip == iend))\n\t\t\treturn (int)(((char *)op) - dst);\n"
         "\t\tif (unlikely(ip > iend || op > oend))\n\t\t\treturn -1;\n"
         "\t}\n#endif\n", done="asm_ret = _lz4_decompress_asm(")


def tunables():
    edit("fs/dcache.c", "static int sysctl_vfs_cache_pressure __read_mostly = 100;",
         "static int sysctl_vfs_cache_pressure __read_mostly = 50;\t/* op13 perf */")
    edit("fs/f2fs/gc.h", "#define DEF_GC_THREAD_URGENT_SLEEP_TIME\t500\t/* 500 ms */",
         "#define DEF_GC_THREAD_URGENT_SLEEP_TIME\t50\t/* 50 ms, op13 perf */")
    edit("fs/f2fs/segment.h", "#define DEF_MIN_FSYNC_BLOCKS\t8", "#define DEF_MIN_FSYNC_BLOCKS\t20\t/* op13 perf */")
    # f2fs: background GC in its own thread merged with the foreground one; ATGC (age-threshold GC)
    # on adaptive read-write mounts, cleared again when the mount asks for mode=lfs
    edit("fs/f2fs/super.c", "\tif (f2fs_sb_has_readonly(sbi))\n\t\tF2FS_OPTION(sbi).active_logs = NR_CURSEG_RO_TYPE;",
         "\tset_opt(sbi, GC_MERGE);\t/* op13 perf */\n"
         "\tif (f2fs_sb_has_readonly(sbi))\n\t\tF2FS_OPTION(sbi).active_logs = NR_CURSEG_RO_TYPE;")
    edit("fs/f2fs/super.c",
         "\tif (f2fs_sb_has_blkzoned(sbi))\n\t\tF2FS_OPTION(sbi).fs_mode = FS_MODE_LFS;\n"
         "\telse\n\t\tF2FS_OPTION(sbi).fs_mode = FS_MODE_ADAPTIVE;\n",
         "\tif (f2fs_sb_has_blkzoned(sbi)) {\n\t\tF2FS_OPTION(sbi).fs_mode = FS_MODE_LFS;\n\t} else {\n"
         "\t\tF2FS_OPTION(sbi).fs_mode = FS_MODE_ADAPTIVE;\n"
         "\t\tif (!remount && !f2fs_sb_has_readonly(sbi) && !f2fs_is_readonly(sbi))\n"
         "\t\t\tset_opt(sbi, ATGC);\t/* op13 perf */\n\t}\n")
    edit("fs/f2fs/super.c", "\tf2fs_apply_options(fc, sb);\n\n\terr = f2fs_sanity_check_options(sbi, false);\n",
         "\tf2fs_apply_options(fc, sb);\n\n"
         "\tif (F2FS_OPTION(sbi).fs_mode == FS_MODE_LFS)\n\t\tclear_opt(sbi, ATGC);\t/* op13 perf */\n\n"
         "\terr = f2fs_sanity_check_options(sbi, false);\n")
    edit("mm/damon/reclaim.c", "static unsigned long min_age __read_mostly = 120000000;",
         "static unsigned long min_age __read_mostly = 30000000;\t/* op13 perf */")
    for feat in ("NEXT_BUDDY", "LB_MIN"):
        edit("kernel/sched/features.h", f"SCHED_FEAT({feat}, false)", f"SCHED_FEAT({feat}, true)")
    # SELinux's access vector cache: 512 slots -> 32768
    t = read("security/selinux/avc.c")
    if not re.search(r"#define\s+AVC_CACHE_SLOTS\s+32768\b", t):
        for name in ("AVC_CACHE_SLOTS", "AVC_DEF_CACHE_THRESHOLD"):
            t, k = re.subn(r"(#define\s+%s\s+)\d+\b" % name, r"\g<1>32768", t)
            if k != 1:
                sys.exit(f"perf_tune: security/selinux/avc.c: {name} found {k} times")
        write("security/selinux/avc.c", t)
    # a CPU going offline: an IRQ that cannot move is not a warning on a phone
    edit("kernel/irq/cpuhotplug.c", 'pr_warn_ratelimited("IRQ%u: set affinity failed(%d).\\n",',
         'pr_debug_ratelimited("IRQ%u: set affinity failed(%d).\\n",')
    # GKI's selects of what perf/gki.conf switches off
    edit("init/Kconfig.gki", "\tselect HMM_MIRROR if (DRM)\n", "\tselect HMM_MIRROR if (DRM && MMU_NOTIFIER)\n")
    edit("init/Kconfig.gki", "        select CAN_RX_OFFLOAD\n", "        select CAN_RX_OFFLOAD if (CAN_DEV && CAN_NETLINK)\n")


def main(argv):
    global C, PERF
    C, PERF = os.path.abspath(argv[1]), os.path.abspath(argv[2])
    patches()
    codegen()
    thinlto()
    lz4()
    tunables()
    print(f"perf_tune: {len(changed)} changes" + (f" ({', '.join(sorted(set(changed)))})" if changed else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
