#!/usr/bin/env python3
"""opt/thinlto.py <src/common> —— fork 保留的 LTO 链接参数（tools/prep_common.sh 在 perf_tune.py 之后调用；幂等）。

上游 093bbed 去掉了 LTO 链接参数调优：GitHub 的 16 GB runner 链接 ThinLTO 时内存不够。本 fork 在自己的编译机
上构建（20 核，Hyper-V 动态内存上限 32 GB，实测构建峰值 22.4 GB），因此保留并加强。默认 CONFIG_LTO_CLANG_FULL：
vmlinux 用 --lto-O3 --lto-CGO3 --lto-partitions=1，单分区串行链接——多个 backend 同时启动会向 hv_balloon 索要
一大笔内存，而动态内存的膨胀速率追不上突发分配（实测 0.3 s/GiB 的冲击会先 OOM）。整份对 KBUILD_EXTMOD 关闭，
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
    changed.append(rel)


# Rust with BTF under LTO: pahole excludes the Rust units by language
edit("init/Kconfig", "depends on !DEBUG_INFO_BTF || (PAHOLE_HAS_LANG_EXCLUDE && !LTO)",
     "depends on !DEBUG_INFO_BTF || PAHOLE_HAS_LANG_EXCLUDE")

# The LTO backend, split by mode so a switch back to THIN stays one line in opt/gki.conf.
# Upstream's shared "-mllvm -import-instr-limit=5" is what we replace: under THIN we keep the Oryon
# tuning's cross-TU inlining (import-instr-limit=300), under FULL the whole module is in one unit so
# import-instr-limit is meaningless (ThinLTO-only), and what matters is the codegen flags.
# --lto-O3/--lto-CGO3/--lto-partitions=1 are vmlinux-only (not for external modules: the vendor .ko's
# stack), and the single partition is what keeps lld from spawning several backends at once.
edit("Makefile",
     "# Limit inlining across translation units to reduce binary size\n"
     "KBUILD_LDFLAGS += -mllvm -import-instr-limit=5\n",
     "# op13 fork: LTO link flags (opt/thinlto.py)\n"
     "ifdef CONFIG_LTO_CLANG_THIN\n"
     "KBUILD_LDFLAGS += --thinlto-cache-dir=$(objtree)/.thinlto-cache --thinlto-cache-policy=cache_size_bytes=8g "
     "$(if $(OP13_LTO_JOBS),--thinlto-jobs=$(OP13_LTO_JOBS)) "
     "$(if $(KBUILD_EXTMOD),,--lto-CGO3) "
     "-mllvm -import-instr-limit=300 -mllvm -inline-threshold=300 -mllvm -inlinehint-threshold=500 "
     "-mllvm -unroll-threshold=300 -mllvm -partial-unrolling-threshold=16 "
     "-mllvm -enable-ext-tsp-block-placement=1 -mllvm -align-all-nofallthru-blocks=5 "
     "-mllvm -enable-misched=true -mllvm -misched-postra=true -mllvm -enable-aarch64-lsr-cost-opt "
     "-mllvm -enable-aarch64-or-like-select -mllvm -enable-loop-distribute -mllvm -vectorizer-min-trip-count=2 "
     "-mllvm -enable-global-merge=false -mllvm -aarch64-enable-global-merge=false\n"
     "else\n"
     "KBUILD_LDFLAGS += $(if $(KBUILD_EXTMOD),,--lto-O3 --lto-CGO3 --lto-partitions=1) "
     "-mllvm -inline-threshold=300 -mllvm -inlinehint-threshold=500 "
     "-mllvm -unroll-threshold=300 -mllvm -partial-unrolling-threshold=16 "
     "-mllvm -enable-ext-tsp-block-placement=1 -mllvm -align-all-nofallthru-blocks=5 "
     "-mllvm -enable-misched=true -mllvm -misched-postra=true -mllvm -enable-aarch64-lsr-cost-opt "
     "-mllvm -enable-aarch64-or-like-select -mllvm -enable-loop-distribute -mllvm -vectorizer-min-trip-count=2 "
     "-mllvm -enable-global-merge=false -mllvm -aarch64-enable-global-merge=false\n"
     "endif\n",
     done="# op13 fork: LTO link flags (opt/thinlto.py)")

# config_data.gz is .incbin'd: under LTO the cache kept an old one
edit("kernel/Makefile", "obj-$(CONFIG_IKCONFIG) += configs.o\n",
     "obj-$(CONFIG_IKCONFIG) += configs.o\nCFLAGS_REMOVE_configs.o += $(CC_FLAGS_LTO)\t# op13 fork ThinLTO\n")

# scripts/Makefile.autofdo: --lto-sample-profile sat behind CONFIG_LTO_CLANG_THIN, so a Full LTO link
# silently dropped the profile (the compile-time -fprofile-sample-use stayed, the link-time import did
# not). Gate it on CONFIG_LTO_CLANG instead. -plugin-opt=thinlto and the hot/cold splitting probe are
# ThinLTO backend options and would be rejected by a Full LTO link, so they stay in their own THIN
# branch (splitting is off by design: LLVM 22 cold blocks carry no BTI landing pad).
edit("scripts/Makefile.autofdo",
     "ifdef CONFIG_LTO_CLANG_THIN\n"
     "  ifdef CLANG_AUTOFDO_PROFILE\n"
     "    KBUILD_LDFLAGS += --lto-sample-profile=$(CLANG_AUTOFDO_PROFILE)\n"
     "    KBUILD_LDFLAGS += --mllvm=-sample-profile-use-profi=false\n"
     "  endif\n"
     "  KBUILD_LDFLAGS += --mllvm=-enable-fs-discriminator=true --mllvm=-improved-fs-discriminator=true -plugin-opt=thinlto\n"
     "  KBUILD_LDFLAGS += $(call ld-option,-plugin-opt=-function-splitting=all,-plugin-opt=-split-machine-functions)\n"
     "endif\n",
     "# op13 fork: gate on CONFIG_LTO_CLANG so Full LTO keeps --lto-sample-profile (opt/thinlto.py)\n"
     "ifdef CONFIG_LTO_CLANG\n"
     "  ifdef CLANG_AUTOFDO_PROFILE\n"
     "    KBUILD_LDFLAGS += --lto-sample-profile=$(CLANG_AUTOFDO_PROFILE)\n"
     "    KBUILD_LDFLAGS += --mllvm=-sample-profile-use-profi=false\n"
     "  endif\n"
     "  KBUILD_LDFLAGS += --mllvm=-enable-fs-discriminator=true --mllvm=-improved-fs-discriminator=true\n"
     "  ifdef CONFIG_LTO_CLANG_THIN\n"
     "    KBUILD_LDFLAGS += -plugin-opt=thinlto\n"
     "    KBUILD_LDFLAGS += $(call ld-option,-plugin-opt=-function-splitting=all,-plugin-opt=-split-machine-functions)\n"
     "  endif\n"
     "endif\n",
     done="# op13 fork: gate on CONFIG_LTO_CLANG")

print(f"thinlto: {len(changed)} changes" + (f" ({', '.join(changed)})" if changed else ""))
