#!/usr/bin/env python3
"""LTO 链接参数注入（Thin/Full LTO + AutoFDO 门控；仅作用于 vmlinux，跳过外部模块）。"""
import os
import sys

C = os.path.abspath(sys.argv[1])
changed = []


def edit(rel, old, new, done=None):
    p = os.path.join(C, rel)
    with open(p, encoding="utf-8", errors="surrogateescape", newline="") as f:
        t = f.read()
    if (done or new) in t:
        return
    if t.count(old) != 1:
        sys.exit(f"thinlto: {rel}: anchor found {t.count(old)} times: {old[:70]!r}")
    with open(p, "w", encoding="utf-8", errors="surrogateescape", newline="") as f:
        f.write(t.replace(old, new, 1))
    if rel not in changed:
        changed.append(rel)


_LTO_TAIL = (
    "-mllvm -enable-ext-tsp-block-placement=1 "
    "-mllvm -enable-misched=true -mllvm -misched-postra=true -mllvm -enable-aarch64-lsr-cost-opt "
    "-mllvm -enable-aarch64-or-like-select -mllvm -enable-loop-distribute -mllvm -vectorizer-min-trip-count=2 "
    "-mllvm -enable-global-merge=false -mllvm -aarch64-enable-global-merge=false\n"
)
_PART_PFX = "KBUILD_LDFLAGS += $(if $(KBUILD_EXTMOD),,--lto-O3 --lto-CGO3 --lto-partitions="
_PART_OLD4 = _PART_PFX + "$(or $(OP13_LTO_PARTITIONS),4)) "
_PART_OLD1 = _PART_PFX + "1) "
_PART_NEW1 = _PART_PFX + "$(or $(OP13_LTO_PARTITIONS),1)) "

edit("init/Kconfig", "depends on !DEBUG_INFO_BTF || (PAHOLE_HAS_LANG_EXCLUDE && !LTO)",
     "depends on !DEBUG_INFO_BTF || PAHOLE_HAS_LANG_EXCLUDE")

edit("Makefile",
     "# Limit inlining across translation units to reduce binary size\n"
     "KBUILD_LDFLAGS += -mllvm -import-instr-limit=5\n",
     "# op13 fork: LTO link flags (opt/thinlto.py)\n"
     "ifdef CONFIG_LTO_CLANG_THIN\n"
     "KBUILD_LDFLAGS += --thinlto-cache-dir=$(objtree)/.thinlto-cache --thinlto-cache-policy=cache_size_bytes=8g "
     "$(if $(OP13_LTO_JOBS),--thinlto-jobs=$(OP13_LTO_JOBS)) $(if $(KBUILD_EXTMOD),,--lto-CGO3) "
     "-mllvm -import-instr-limit=$(if $(filter use,$(OP13_PGO)),100,60) -mllvm -partial-unrolling-threshold=16 "
     + _LTO_TAIL + "else\n" + _PART_NEW1
     + "-mllvm -partial-unrolling-threshold=16 -mllvm -enable-load-pre -mllvm -enable-constraint-elimination "
     + _LTO_TAIL + "endif\n",
     done="# op13 fork: LTO link flags (opt/thinlto.py)")

with open(os.path.join(C, "Makefile"), encoding="utf-8", errors="surrogateescape", newline="") as _f:
    _mt = _f.read()
if _PART_OLD4 in _mt:
    edit("Makefile", _PART_OLD4, _PART_NEW1)
elif _PART_NEW1 not in _mt:
    edit("Makefile", _PART_OLD1, _PART_NEW1)

_FULL_LOAD_OLD = _PART_NEW1 + "-mllvm -partial-unrolling-threshold=16 "
edit("Makefile", _FULL_LOAD_OLD,
     _FULL_LOAD_OLD + "-mllvm -enable-load-pre -mllvm -enable-constraint-elimination ")

edit("kernel/Makefile", "obj-$(CONFIG_IKCONFIG) += configs.o\n",
     "obj-$(CONFIG_IKCONFIG) += configs.o\nCFLAGS_REMOVE_configs.o += $(CC_FLAGS_LTO)\t# op13 fork ThinLTO\n")

edit("scripts/Makefile.autofdo",
     "ifdef CONFIG_LTO_CLANG_THIN\n  ifdef CLANG_AUTOFDO_PROFILE\n",
     "# op13 fork: gate on CONFIG_LTO_CLANG so Full LTO keeps --lto-sample-profile (opt/thinlto.py)\n"
     "ifdef CONFIG_LTO_CLANG\n  ifdef CLANG_AUTOFDO_PROFILE\n",
     done="# op13 fork: gate on CONFIG_LTO_CLANG")
_AFDO_LD = "  KBUILD_LDFLAGS += --mllvm=-enable-fs-discriminator=true --mllvm=-improved-fs-discriminator=true"
edit("scripts/Makefile.autofdo", _AFDO_LD + " -plugin-opt=thinlto\n",
     _AFDO_LD + "\n  ifdef CONFIG_LTO_CLANG_THIN\n    KBUILD_LDFLAGS += -plugin-opt=thinlto\n  endif\n",
     done="    KBUILD_LDFLAGS += -plugin-opt=thinlto\n")

_LTO_BLK = (
    "ifdef CONFIG_LTO\nKBUILD_CFLAGS\t+= -fno-lto $(CC_FLAGS_LTO)\n"
    "KBUILD_AFLAGS\t+= -fno-lto\nexport CC_FLAGS_LTO\n"
)
if os.environ.get("OP13_RUST_LTO", "1") == "1":
    edit("Makefile", _LTO_BLK + "endif\n", _LTO_BLK +
         "# op13 fork: cross-language C+Rust LTO (opt/thinlto.py)\n"
         "ifdef CONFIG_LTO_CLANG\nifdef CONFIG_RUSTC_CLANG_LLVM_COMPATIBLE\n"
         "KBUILD_RUSTFLAGS := $(filter-out -Cembed-bitcode=n -Clto=n,$(KBUILD_RUSTFLAGS))\n"
         "KBUILD_RUSTFLAGS_KERNEL += -Cembed-bitcode=y -Clinker-plugin-lto\n"
         "KBUILD_RUSTFLAGS_MODULE += -Cembed-bitcode=n -Clto=n\nendif\nendif\nendif\n",
         done="# op13 fork: cross-language C+Rust LTO")
    _NO_LTO = "-Cembed-bitcode=y -Clinker-plugin-lto"
    _NATIVE = "private rustc_target_flags += -Cembed-bitcode=n -Clto=n\n"
    edit("rust/Makefile",
         "$(obj)/core.o: private skip_flags = --edition=2021 -Wunreachable_pub\n",
         f"$(obj)/core.o: private skip_flags = --edition=2021 -Wunreachable_pub {_NO_LTO}\n$(obj)/core.o: {_NATIVE}",
         done=_NO_LTO)
    _CB_OBJ = "$(obj)/compiler_builtins.o: private rustc_objcopy = -w -W '__*'\n"
    edit("rust/Makefile", _CB_OBJ,
         f"$(obj)/compiler_builtins.o: private skip_flags = {_NO_LTO}\n$(obj)/compiler_builtins.o: {_NATIVE}" + _CB_OBJ,
         done=f"$(obj)/compiler_builtins.o: private skip_flags = {_NO_LTO}")
    _RIH_TAIL = " \\\n\t\t$(CC_FLAGS_RUST_INLINE_HELPERS) -Wno-override-module -c $(patsubst %.o,%.m.bc,$@) -o $@ \\\n"
    _RIH_DONE = "$(if $(part-of-module),$(filter-out $(CC_FLAGS_LTO),$(KBUILD_CFLAGS)),$(KBUILD_CFLAGS))"
    for rel in ("rust/Makefile", "scripts/Makefile.build"):
        edit(rel, "\t\t$(CC) $(CLANG_FLAGS) $(filter-out $(CC_FLAGS_LTO),$(KBUILD_CFLAGS))" + _RIH_TAIL,
             f"\t\t$(CC) $(CLANG_FLAGS) {_RIH_DONE}" + _RIH_TAIL, done=_RIH_DONE)

if os.environ.get("OP13_SYM_ORDER_EN", "1") == "1":
    edit("Makefile", _LTO_BLK, _LTO_BLK +
         "# op13 fork: hot symbol ordering (non-PGO only; PGO uses --call-graph-profile-sort=cdsort) (opt/thinlto.py)\n"
         "ifdef CONFIG_LTO_CLANG\nifneq ($(OP13_PGO),use)\nifneq ($(OP13_SYM_ORDER),)\n"
         "LDFLAGS_vmlinux += --symbol-ordering-file=$(OP13_SYM_ORDER) --no-warn-symbol-ordering\n"
         "endif\nendif\nendif\n",
         done="# op13 fork: hot symbol ordering")

print(f"thinlto: {len(changed)} changes" + (f" ({', '.join(changed)})" if changed else ""))
