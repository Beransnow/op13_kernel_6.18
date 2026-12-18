#!/usr/bin/env python3
"""opt/thinlto.py <src/common> —— fork 保留的 LTO 链接参数（tools/prep_common.sh 在 perf_tune.py 之后调用；幂等）。

上游 093bbed 去掉了 LTO 链接参数调优：GitHub 的 16 GB runner 链接 ThinLTO 时内存不够。本 fork 在自己的编译机
上构建（20 核，Hyper-V 动态内存上限 32 GB，实测构建峰值 22.4 GB），因此保留并加强。默认 CONFIG_LTO_CLANG_FULL：
vmlinux 用 --lto-O3 --lto-CGO3，并用 --lto-partitions=$(or $(OP13_LTO_PARTITIONS),1) 控制全程序 IR 优化完成后
SplitModule 的并行后端 CodeGen 分区数。CONFIG_DEBUG_INFO_DWARF5=y 下 SplitModule 会为每个分区深拷贝 DWARF5
元数据，32 GB 宿主上 4 分区实测 total-vm 43.6 GB、被 OOM Killer 杀掉，因此默认保持 1（稳过，不触发 Swap/OOM）；
仅在更大内存宿主机可经 OP13_LTO_PARTITIONS 手动调大。它不改变 IR 优化质量或最终 CDSort / 2MB TEXT_HOT 布局，
--lto-CGO3 保持不变。整份对 KBUILD_EXTMOD 关闭，vendor 的 258 个 .ko 不受影响。
切回 CONFIG_LTO_CLANG_THIN 时走原来的 ThinLTO 参数集（缓存目录、并行 job、import-instr-limit），行为与之前一致。
Full LTO 链接期补上与 perf_tune.py 前端一致的 -mllvm -enable-load-pre 与
-mllvm -enable-constraint-elimination（clang-22/ld.lld-22 实测接受且无告警）。
AutoFDO 的编译期部分在上游 perf_tune.py 的 autofdo()，不在这里；这里只修 scripts/Makefile.autofdo 里
--lto-sample-profile 的链接期门控，让 Full LTO 不再丢掉 profile。
配置开关（LTO_CLANG_FULL，及随之关闭的 MODVERSIONS、GENDWARFKSYMS）在 opt/gki.conf。
"""
import os
import sys

C = os.path.abspath(sys.argv[1])
changed = []


def edit(rel, old, new, done=None):
    """old -> new in rel, once; skipped when `done` (default: new) is already there"""
    p = os.path.join(C, rel)
    with open(p, encoding="utf-8", errors="surrogateescape", newline="") as f:
        t = f.read()
    if (done or new) in t:
        return
    if t.count(old) != 1:
        sys.exit(f"thinlto: {rel}: anchor found {t.count(old)} times: {old[:70]!r}")
    with open(p, "w", encoding="utf-8", errors="surrogateescape", newline="") as f:
        f.write(t.replace(old, new, 1))
    if rel not in changed:  # two edits may hit the same file: count it once
        changed.append(rel)


# Rust with BTF under LTO: pahole excludes the Rust units by language
edit("init/Kconfig", "depends on !DEBUG_INFO_BTF || (PAHOLE_HAS_LANG_EXCLUDE && !LTO)",
     "depends on !DEBUG_INFO_BTF || PAHOLE_HAS_LANG_EXCLUDE")

# The LTO backend, split by mode so a switch back to THIN stays one line in opt/gki.conf.
# Upstream's shared "-mllvm -import-instr-limit=5" is what we replace: under THIN we keep a bounded
# amount of cross-TU inlining (import-instr-limit=60, enough for the Oryon tuning's hot helpers
# without pulling every cold pointer-chasing loop into its caller and thinning the L1 I-cache), under
# FULL the whole module is in one unit so import-instr-limit is meaningless (ThinLTO-only), and what
# matters is the codegen flags.
# --lto-O3/--lto-CGO3/--lto-partitions are vmlinux-only (not for external modules: the vendor .ko's
# stack). Under Full LTO --lto-partitions controls the SplitModule parallel backend CodeGen partition
# count after whole-program IR optimization. With DEBUG_INFO_DWARF5=y each partition deep-copies the
# DWARF5 metadata: four partitions reached 43.6 GB total-vm and were OOM-killed on the 32 GB host,
# so the default is 1 (safe, no Swap/OOM); use OP13_LTO_PARTITIONS only on larger-memory hosts.
edit("Makefile",
     "# Limit inlining across translation units to reduce binary size\n"
     "KBUILD_LDFLAGS += -mllvm -import-instr-limit=5\n",
     "# op13 fork: LTO link flags (opt/thinlto.py)\n"
     "ifdef CONFIG_LTO_CLANG_THIN\n"
     "KBUILD_LDFLAGS += --thinlto-cache-dir=$(objtree)/.thinlto-cache --thinlto-cache-policy=cache_size_bytes=8g "
     "$(if $(OP13_LTO_JOBS),--thinlto-jobs=$(OP13_LTO_JOBS)) "
     "$(if $(KBUILD_EXTMOD),,--lto-CGO3) "
     "-mllvm -import-instr-limit=$(if $(filter use,$(OP13_PGO)),100,60) -mllvm -partial-unrolling-threshold=16 "
     "-mllvm -enable-ext-tsp-block-placement=1 "
     "-mllvm -enable-misched=true -mllvm -misched-postra=true -mllvm -enable-aarch64-lsr-cost-opt "
     "-mllvm -enable-aarch64-or-like-select -mllvm -enable-loop-distribute -mllvm -vectorizer-min-trip-count=2 "
     "-mllvm -enable-global-merge=false -mllvm -aarch64-enable-global-merge=false\n"
     "else\n"
     "KBUILD_LDFLAGS += $(if $(KBUILD_EXTMOD),,--lto-O3 --lto-CGO3 --lto-partitions=$(or $(OP13_LTO_PARTITIONS),1)) "
     "-mllvm -partial-unrolling-threshold=16 -mllvm -enable-load-pre -mllvm -enable-constraint-elimination "
     "-mllvm -enable-ext-tsp-block-placement=1 "
     "-mllvm -enable-misched=true -mllvm -misched-postra=true -mllvm -enable-aarch64-lsr-cost-opt "
     "-mllvm -enable-aarch64-or-like-select -mllvm -enable-loop-distribute -mllvm -vectorizer-min-trip-count=2 "
     "-mllvm -enable-global-merge=false -mllvm -aarch64-enable-global-merge=false\n"
     "endif\n",
     done="# op13 fork: LTO link flags (opt/thinlto.py)")

# Older patched trees already carry the done marker (so the block above is skipped).
# Migrate both the original literal 1 and the previous 4-partition experiment token
# in place; this is a no-op after the injection above and on every subsequent run.
_PART_OLD4 = "KBUILD_LDFLAGS += $(if $(KBUILD_EXTMOD),,--lto-O3 --lto-CGO3 --lto-partitions=$(or $(OP13_LTO_PARTITIONS),4)) "
_PART_OLD1 = "KBUILD_LDFLAGS += $(if $(KBUILD_EXTMOD),,--lto-O3 --lto-CGO3 --lto-partitions=1) "
_PART_NEW1 = "KBUILD_LDFLAGS += $(if $(KBUILD_EXTMOD),,--lto-O3 --lto-CGO3 --lto-partitions=$(or $(OP13_LTO_PARTITIONS),1)) "
with open(os.path.join(C, "Makefile"), encoding="utf-8", errors="surrogateescape", newline="") as _f:
    _mt = _f.read()
if _PART_OLD4 in _mt:
    edit("Makefile", _PART_OLD4, _PART_NEW1)
elif _PART_NEW1 not in _mt:
    edit("Makefile", _PART_OLD1, _PART_NEW1)

# Trees already carrying the block marker skip the template above.  Add the two
# Full-LTO optimization flags (already present in perf_tune.py's front-end flags)
# in place, only after the FULL branch's --lto-partitions prefix (the THIN branch
# keeps its own import-instr-limit line unchanged).  The Full branch is one
# logical make line, so anchor with its partition prefix, not with a newline.
_FULL_LOAD_OLD = _PART_NEW1 + "-mllvm -partial-unrolling-threshold=16 "
_FULL_LOAD_NEW = _FULL_LOAD_OLD + "-mllvm -enable-load-pre -mllvm -enable-constraint-elimination "
edit("Makefile",
     _FULL_LOAD_OLD,
     _FULL_LOAD_NEW,
     done=_FULL_LOAD_NEW)

# config_data.gz is .incbin'd: under LTO the cache kept an old one
edit("kernel/Makefile", "obj-$(CONFIG_IKCONFIG) += configs.o\n",
     "obj-$(CONFIG_IKCONFIG) += configs.o\nCFLAGS_REMOVE_configs.o += $(CC_FLAGS_LTO)\t# op13 fork ThinLTO\n")

# scripts/Makefile.autofdo: --lto-sample-profile sat behind CONFIG_LTO_CLANG_THIN, so a Full LTO link
# silently dropped the profile (the compile-time -fprofile-sample-use stayed, the link-time import did
# not). Gate it on CONFIG_LTO_CLANG instead.
# Two minimal anchors, deliberately: tools/perf_tune.py runs before this script and comments out the
# function-splitting line, so neither anchor may include it -- one whole-block anchor did, matched 0
# times and failed run 49003743253. -plugin-opt=thinlto is the one ThinLTO-only token left in the
# block; it moves into its own THIN branch (splitting stays off: LLVM 22 cold blocks carry no BTI
# landing pad, and perf_tune.py has already commented that probe out).
edit("scripts/Makefile.autofdo",
     "ifdef CONFIG_LTO_CLANG_THIN\n"
     "  ifdef CLANG_AUTOFDO_PROFILE\n",
     "# op13 fork: gate on CONFIG_LTO_CLANG so Full LTO keeps --lto-sample-profile (opt/thinlto.py)\n"
     "ifdef CONFIG_LTO_CLANG\n"
     "  ifdef CLANG_AUTOFDO_PROFILE\n",
     done="# op13 fork: gate on CONFIG_LTO_CLANG")
edit("scripts/Makefile.autofdo",
     "  KBUILD_LDFLAGS += --mllvm=-enable-fs-discriminator=true --mllvm=-improved-fs-discriminator=true -plugin-opt=thinlto\n",
     "  KBUILD_LDFLAGS += --mllvm=-enable-fs-discriminator=true --mllvm=-improved-fs-discriminator=true\n"
     "  ifdef CONFIG_LTO_CLANG_THIN\n"
     "    KBUILD_LDFLAGS += -plugin-opt=thinlto\n"
     "  endif\n",
     done="    KBUILD_LDFLAGS += -plugin-opt=thinlto\n")

print(f"thinlto: {len(changed)} changes" + (f" ({', '.join(changed)})" if changed else ""))
