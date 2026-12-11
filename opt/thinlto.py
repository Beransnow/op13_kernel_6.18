#!/usr/bin/env python3
"""opt/thinlto.py <src/common> —— fork 保留的 ThinLTO 链接参数（tools/prep_common.sh 在 perf_tune.py 之后调用；幂等）。

上游 093bbed 去掉了 ThinLTO：GitHub 的 16 GB runner 链接时内存不够。本 fork 在自己的编译机上构建
（24 核、48 GB，OP13_LTO_JOBS=12 时 run #50 全程通过），所以保留它。内容即上游 093bbed 之前
tools/perf_tune.py 的 thinlto()，AutoFDO 的部分上游仍在维护（perf_tune.py autofdo()），不在这里。
配置开关（LTO_CLANG_THIN，及随之关闭的 MODVERSIONS、GENDWARFKSYMS）在 opt/gki.conf。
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
# the ThinLTO backend: its cache in the object tree, its parallel jobs capped when OP13_LTO_JOBS is
# set (the workflow: the build machine's memory), -O3 code generation for the kernel (not for
# external modules: qca_cld3_peach_v2's stack), the Oryon tuning's inlining
edit("Makefile", "KBUILD_LDFLAGS += -mllvm -import-instr-limit=5\n",
     "# op13 fork: the ThinLTO backend (opt/thinlto.py)\n"
     "KBUILD_LDFLAGS += --thinlto-cache-dir=$(objtree)/.thinlto-cache --thinlto-cache-policy=cache_size_bytes=8g "
     "$(if $(OP13_LTO_JOBS),--thinlto-jobs=$(OP13_LTO_JOBS)) "
     "$(if $(KBUILD_EXTMOD),,--lto-CGO3) "
     "-mllvm -import-instr-limit=300 -mllvm -inline-threshold=300 -mllvm -inlinehint-threshold=500 "
     "-mllvm -unroll-threshold=300 -mllvm -partial-unrolling-threshold=16 "
     "-mllvm -enable-ext-tsp-block-placement=1 -mllvm -align-all-nofallthru-blocks=5 "
     "-mllvm -enable-misched=true -mllvm -misched-postra=true -mllvm -enable-aarch64-lsr-cost-opt "
     "-mllvm -enable-aarch64-or-like-select -mllvm -enable-loop-distribute -mllvm -vectorizer-min-trip-count=2 "
     "-mllvm -enable-global-merge=false -mllvm -aarch64-enable-global-merge=false\n",
     done="# op13 fork: the ThinLTO backend")
# config_data.gz is .incbin'd: under LTO the cache kept an old one
edit("kernel/Makefile", "obj-$(CONFIG_IKCONFIG) += configs.o\n",
     "obj-$(CONFIG_IKCONFIG) += configs.o\nCFLAGS_REMOVE_configs.o += $(CC_FLAGS_LTO)\t# op13 fork ThinLTO\n")
print(f"thinlto: {len(changed)} changes" + (f" ({', '.join(changed)})" if changed else ""))
