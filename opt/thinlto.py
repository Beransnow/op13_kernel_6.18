#!/usr/bin/env python3
"""opt/thinlto.py <src/common> —— fork 保留的 LTO 链接参数（tools/prep_common.sh 在 perf_tune.py 之后调用；幂等）。

上游 093bbed 去掉了 LTO 链接参数调优：GitHub 的 16 GB runner 链接 ThinLTO 时内存不够。本 fork 在自己的编译机
上构建（20 核，Hyper-V 动态内存上限 32 GB，实测构建峰值 22.4 GB），因此保留并加强。默认 CONFIG_LTO_CLANG_FULL：
vmlinux 用 --lto-O3 --lto-CGO3，并用 --lto-partitions=$(or $(OP13_LTO_PARTITIONS),4) 控制全程序 IR 优化完成后
SplitModule 的并行后端 CodeGen 分区数（默认 4，适配 32 GB 内存上限，可用 OP13_LTO_PARTITIONS 覆盖）。
它不改变 IR 优化质量或最终 CDSort / 2MB TEXT_HOT 布局，--lto-CGO3 保持不变。整份对 KBUILD_EXTMOD 关闭，
vendor 的 258 个 .ko 不受影响。
切回 CONFIG_LTO_CLANG_THIN 时走原来的 ThinLTO 参数集（缓存目录、并行 job、import-instr-limit），行为与之前一致。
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
# count after whole-program IR optimization: default 4, bounded for the 32 GB runner and overridable
# with OP13_LTO_PARTITIONS. It does not change IR optimization quality or final code layout; --lto-CGO3 stays.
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
     "KBUILD_LDFLAGS += $(if $(KBUILD_EXTMOD),,--lto-O3 --lto-CGO3 --lto-partitions=$(or $(OP13_LTO_PARTITIONS),4)) "
     "-mllvm -partial-unrolling-threshold=16 "
     "-mllvm -enable-ext-tsp-block-placement=1 "
     "-mllvm -enable-misched=true -mllvm -misched-postra=true -mllvm -enable-aarch64-lsr-cost-opt "
     "-mllvm -enable-aarch64-or-like-select -mllvm -enable-loop-distribute -mllvm -vectorizer-min-trip-count=2 "
     "-mllvm -enable-global-merge=false -mllvm -aarch64-enable-global-merge=false\n"
     "endif\n",
     done="# op13 fork: LTO link flags (opt/thinlto.py)")

# Older patched trees already carry the done marker (so the block above is skipped)
# and keep --lto-partitions=1. Upgrade that token in place; this is a no-op on a
# fresh upstream Makefile after the edit above and on every subsequent run.
edit("Makefile",
     "KBUILD_LDFLAGS += $(if $(KBUILD_EXTMOD),,--lto-O3 --lto-CGO3 --lto-partitions=1) ",
     "KBUILD_LDFLAGS += $(if $(KBUILD_EXTMOD),,--lto-O3 --lto-CGO3 --lto-partitions=$(or $(OP13_LTO_PARTITIONS),4)) ")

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
