#!/bin/bash
# build_ksu_lkm.sh: official KernelSU (tiann/KernelSU, src/KernelSU-LKM, scripts/fetch.sh pins it)
# as a loadable module, android17-6.18_kernelsu.ko, built against this kernel's own tree and
# .config. KernelSU's manager patches the phone's init_boot with it ("Select LKM" with this file):
# its ksuinit loads the module before Android's init and resolves every symbol from
# /proc/kallsyms itself, so the module carries an empty __versions section, as KernelSU's own LKM
# builds do, and stays unsigned. Checked against this kernel's vmlinux with KernelSU's check_symbol.
# From JlANBA/op13_kernel_6.18 (5bfd0de).
set -e
. "$(dirname "$0")/env.sh"

KSU_DIR=$ROOT/src/KernelSU-LKM/kernel
OUT_DIR=$ROOT/out/ksu-lkm
KO=$OUT_DIR/android17-6.18_kernelsu.ko
[ -f "$KSU_DIR/Kbuild" ] || { echo "build_ksu_lkm: $KSU_DIR missing (scripts/fetch.sh)"; exit 1; }
[ -f "$O/vmlinux" ] && [ -f "$O/Module.symvers" ] || { echo "build_ksu_lkm: build the kernel first (scripts/build_gki.sh)"; exit 1; }
rm -rf "$OUT_DIR" && mkdir -p "$OUT_DIR"

# the UAPI headers, for KernelSU's preinit runner
[ -f "$O/usr/include/linux/unistd.h" ] || "${KMAKE[@]}" headers_install INSTALL_HDR_PATH="$O/usr" > "$OUT_DIR/headers.log" 2>&1

"${KMAKE[@]}" M="$KSU_DIR" CONFIG_KSU=m clean > /dev/null 2>&1 || true
# pass 1: every object, and the link commands Kbuild records for the final module
"${KMAKE[@]}" M="$KSU_DIR" CONFIG_KSU=m KBUILD_MODPOST_WARN=1 -j"$J" modules > "$OUT_DIR/build.log" 2>&1 || {
	grep -E ': (fatal )?error: |\*\*\* ' "$OUT_DIR/build.log" | head -30
	echo "build_ksu_lkm: FAILED"
	exit 1
}
# pass 2: kernelsu.mod.c again against an empty Module.symvers, so __versions is empty; the
# kernel's own Module.symvers is put back whatever happens
cp -a "$O/Module.symvers" "$OUT_DIR/Module.symvers.bak"
trap 'mv -f "$OUT_DIR/Module.symvers.bak" "$O/Module.symvers"' EXIT
: > "$O/Module.symvers"
rm -f "$KSU_DIR/kernelsu.mod.c" "$KSU_DIR/kernelsu.mod.o" "$KSU_DIR/kernelsu.ko"
"${KMAKE[@]}" M="$KSU_DIR" CONFIG_KSU=m KBUILD_MODPOST_WARN=1 -j"$J" modules > "$OUT_DIR/modpost.log" 2>&1 || true
mv -f "$OUT_DIR/Module.symvers.bak" "$O/Module.symvers"
trap - EXIT
[ -f "$KSU_DIR/kernelsu.mod.c" ] || { tail -20 "$OUT_DIR/modpost.log"; echo "build_ksu_lkm: no kernelsu.mod.c"; exit 1; }
# with nothing in Module.symvers 6.18's extended modversions leave ____version_ext_names[] as `= ;`
sed -i 's/^;$/{};/' "$KSU_DIR/kernelsu.mod.c"
(
	cd "$KSU_DIR"
	eval "$(sed -n 's/^savedcmd_kernelsu\.mod\.o := //p' .kernelsu.mod.o.cmd)"
	eval "$(sed -n 's/^savedcmd_kernelsu\.ko := //p' .kernelsu.ko.cmd)"
)

# every symbol it needs is in this vmlinux, and its __versions is empty
clang "$KSU_DIR/tools/check_symbol.c" -o "$OUT_DIR/check_symbol"
"$OUT_DIR/check_symbol" "$KSU_DIR/kernelsu.ko" "$O/vmlinux"
# debug info off; unsigned, so ksuinit's relocation of the ELF in memory works
llvm-strip --strip-debug -o "$KO" "$KSU_DIR/kernelsu.ko"
ver=$(strings "$KO" | grep -m1 -E '^vermagic=' || true)
echo "build_ksu_lkm: KernelSU $(git -C "$ROOT/src/KernelSU-LKM" rev-parse --short HEAD), $(du -h "$KO" | cut -f1), $ver"
