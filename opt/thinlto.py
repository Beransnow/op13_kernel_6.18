#!/usr/bin/env python3
"""LTO 链接参数注入（Thin/Full LTO + AutoFDO 门控；仅作用于 vmlinux，跳过外部模块）。"""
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

# Full LTO 默认 lto-partitions=1 防止 32GB 宿主机 DWARF5 拷贝 OOM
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

_PART_OLD4 = "KBUILD_LDFLAGS += $(if $(KBUILD_EXTMOD),,--lto-O3 --lto-CGO3 --lto-partitions=$(or $(OP13_LTO_PARTITIONS),4)) "
_PART_OLD1 = "KBUILD_LDFLAGS += $(if $(KBUILD_EXTMOD),,--lto-O3 --lto-CGO3 --lto-partitions=1) "
_PART_NEW1 = "KBUILD_LDFLAGS += $(if $(KBUILD_EXTMOD),,--lto-O3 --lto-CGO3 --lto-partitions=$(or $(OP13_LTO_PARTITIONS),1)) "
with open(os.path.join(C, "Makefile"), encoding="utf-8", errors="surrogateescape", newline="") as _f:
    _mt = _f.read()
if _PART_OLD4 in _mt:
    edit("Makefile", _PART_OLD4, _PART_NEW1)
elif _PART_NEW1 not in _mt:
    edit("Makefile", _PART_OLD1, _PART_NEW1)

_FULL_LOAD_OLD = _PART_NEW1 + "-mllvm -partial-unrolling-threshold=16 "
_FULL_LOAD_NEW = _FULL_LOAD_OLD + "-mllvm -enable-load-pre -mllvm -enable-constraint-elimination "
edit("Makefile",
     _FULL_LOAD_OLD,
     _FULL_LOAD_NEW,
     done=_FULL_LOAD_NEW)

edit("kernel/Makefile", "obj-$(CONFIG_IKCONFIG) += configs.o\n",
     "obj-$(CONFIG_IKCONFIG) += configs.o\nCFLAGS_REMOVE_configs.o += $(CC_FLAGS_LTO)\t# op13 fork ThinLTO\n")

# Full LTO 保留 --lto-sample-profile，仅将 -plugin-opt=thinlto 留在 THIN 分支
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

# C + Rust 跨语言 LTO（同源 LLVM 22.1.2）与热符号排序支持
edit("Makefile",
     "ifdef CONFIG_LTO\n"
     "KBUILD_CFLAGS\t+= -fno-lto $(CC_FLAGS_LTO)\n"
     "KBUILD_AFLAGS\t+= -fno-lto\n"
     "export CC_FLAGS_LTO\n"
     "endif\n",
     "ifdef CONFIG_LTO\n"
     "KBUILD_CFLAGS\t+= -fno-lto $(CC_FLAGS_LTO)\n"
     "KBUILD_AFLAGS\t+= -fno-lto\n"
     "export CC_FLAGS_LTO\n"
     "# op13 fork: cross-language C+Rust LTO + hot symbol ordering (opt/thinlto.py)\n"
     "ifdef CONFIG_LTO_CLANG\n"
     "ifdef CONFIG_RUSTC_CLANG_LLVM_COMPATIBLE\n"
     "KBUILD_RUSTFLAGS := $(filter-out -Cembed-bitcode=n -Clto=n,$(KBUILD_RUSTFLAGS))\n"
     "KBUILD_RUSTFLAGS_KERNEL += -Cembed-bitcode=y -Clinker-plugin-lto\n"
     "KBUILD_RUSTFLAGS_MODULE += -Cembed-bitcode=n -Clto=n\n"
     "endif\n"
     "ifneq ($(OP13_SYM_ORDER),)\n"
     "LDFLAGS_vmlinux += --symbol-ordering-file=$(OP13_SYM_ORDER) --no-warn-symbol-ordering\n"
     "endif\n"
     "endif\n"
     "endif\n",
     done="# op13 fork: cross-language C+Rust LTO")
# 自愈升级：旧版将 --symbol-ordering-file 放进 KBUILD_LDFLAGS，会污染 vdso/vmlinux.o 并触发 fast_relink 二次 LTO
with open(os.path.join(C, "Makefile"), encoding="utf-8", errors="surrogateescape", newline="") as _f:
    _mt = _f.read()
_OLD_SYM = "KBUILD_LDFLAGS += $(if $(KBUILD_EXTMOD),,--symbol-ordering-file=$(OP13_SYM_ORDER) --no-warn-symbol-ordering)\n"
_NEW_SYM = "LDFLAGS_vmlinux += --symbol-ordering-file=$(OP13_SYM_ORDER) --no-warn-symbol-ordering\n"
if _OLD_SYM in _mt:
    edit("Makefile", _OLD_SYM, _NEW_SYM, done=_NEW_SYM)

# core.o / compiler_builtins.o 需要 llvm-objcopy 重命名内建符号，保持原生 ELF
edit("rust/Makefile",
     "$(obj)/core.o: private skip_flags = --edition=2021 -Wunreachable_pub\n",
     "$(obj)/core.o: private skip_flags = --edition=2021 -Wunreachable_pub -Cembed-bitcode=y -Clinker-plugin-lto\n"
     "$(obj)/core.o: private rustc_target_flags += -Cembed-bitcode=n -Clto=n\n",
     done="-Cembed-bitcode=y -Clinker-plugin-lto")
edit("rust/Makefile",
     "$(obj)/compiler_builtins.o: private rustc_objcopy = -w -W '__*'\n",
     "$(obj)/compiler_builtins.o: private skip_flags = -Cembed-bitcode=y -Clinker-plugin-lto\n"
     "$(obj)/compiler_builtins.o: private rustc_target_flags += -Cembed-bitcode=n -Clto=n\n"
     "$(obj)/compiler_builtins.o: private rustc_objcopy = -w -W '__*'\n",
     done="$(obj)/compiler_builtins.o: private skip_flags = -Cembed-bitcode=y -Clinker-plugin-lto")
# RUST_INLINE_HELPERS 合并 helpers.bc 后的 clang 步为内置目标保留 $(CC_FLAGS_LTO)（产出真 LLVM IR bitcode）
edit("rust/Makefile",
     "\t\t$(CC) $(CLANG_FLAGS) $(filter-out $(CC_FLAGS_LTO),$(KBUILD_CFLAGS)) \\\n"
     "\t\t$(CC_FLAGS_RUST_INLINE_HELPERS) -Wno-override-module -c $(patsubst %.o,%.m.bc,$@) -o $@ \\\n",
     "\t\t$(CC) $(CLANG_FLAGS) $(if $(part-of-module),$(filter-out $(CC_FLAGS_LTO),$(KBUILD_CFLAGS)),$(KBUILD_CFLAGS)) \\\n"
     "\t\t$(CC_FLAGS_RUST_INLINE_HELPERS) -Wno-override-module -c $(patsubst %.o,%.m.bc,$@) -o $@ \\\n",
     done="$(if $(part-of-module),$(filter-out $(CC_FLAGS_LTO),$(KBUILD_CFLAGS)),$(KBUILD_CFLAGS))")
edit("scripts/Makefile.build",
     "\t\t$(CC) $(CLANG_FLAGS) $(filter-out $(CC_FLAGS_LTO),$(KBUILD_CFLAGS)) \\\n"
     "\t\t$(CC_FLAGS_RUST_INLINE_HELPERS) -Wno-override-module -c $(patsubst %.o,%.m.bc,$@) -o $@ \\\n",
     "\t\t$(CC) $(CLANG_FLAGS) $(if $(part-of-module),$(filter-out $(CC_FLAGS_LTO),$(KBUILD_CFLAGS)),$(KBUILD_CFLAGS)) \\\n"
     "\t\t$(CC_FLAGS_RUST_INLINE_HELPERS) -Wno-override-module -c $(patsubst %.o,%.m.bc,$@) -o $@ \\\n",
     done="$(if $(part-of-module),$(filter-out $(CC_FLAGS_LTO),$(KBUILD_CFLAGS)),$(KBUILD_CFLAGS))")

print(f"thinlto: {len(changed)} changes" + (f" ({', '.join(changed)})" if changed else ""))
