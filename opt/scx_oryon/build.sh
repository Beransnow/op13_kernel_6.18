#!/usr/bin/env bash
# Cross-compile scx_oryon (fully static arm64 binary) on g615lm using LLVM 22,
# bpftool, the kernel's own BTF (vmlinux.h), and in-tree tools/lib/bpf.
set -euo pipefail

DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
WORK=${WORK:-/home/dev/k618/actions-runner-618/_work/op13_kernel_6.18/op13_kernel_6.18}
COMMON=${COMMON:-$WORK/src/common}
BTF_SRC=${BTF_SRC:-$WORK/out/gki/vmlinux.unstripped}
OUT=${OUT:-$DIR/out}
CLANG=${CLANG:-/usr/lib/llvm-22/bin/clang}
BPFTOOL=${BPFTOOL:-/usr/sbin/bpftool}

mkdir -p "$OUT/libbpf" "$OUT/libbpf-install"
echo "[scx_oryon] building arm64 static libbpf + headers..."
make -C "$COMMON/tools/lib/bpf" \
	ARCH=arm64 \
	CC="$CLANG --target=aarch64-linux-gnu" \
	LD=/usr/lib/llvm-22/bin/ld.lld \
	AR=/usr/lib/llvm-22/bin/llvm-ar \
	OUTPUT="$OUT/libbpf/" \
	DESTDIR="$OUT/libbpf-install" \
	prefix=/usr \
	BUILD_STATIC_ONLY=1 \
	EXTRA_CFLAGS="-O2 -g -D_GNU_SOURCE" \
	install_headers "$OUT/libbpf/libbpf.a"

echo "[scx_oryon] BTF source: $BTF_SRC"
"$BPFTOOL" btf dump file "$BTF_SRC" format c > "$OUT/vmlinux.h"

echo "[scx_oryon] building BPF object (arm64 CO-RE)..."
"$CLANG" -g -O2 -Wall -Wextra -Wno-unused-parameter -target bpf -D__TARGET_ARCH_arm64 \
	-I"$OUT" \
	-I"$DIR" \
	-I"$OUT/libbpf-install/usr/include" \
	-I"$COMMON/tools/sched_ext/include" \
	-c "$DIR/scx_oryon.bpf.c" -o "$OUT/scx_oryon.bpf.o"

"$BPFTOOL" gen skeleton "$OUT/scx_oryon.bpf.o" > "$OUT/scx_oryon.skel.h"

echo "[scx_oryon] linking static arm64 loader..."
SYSROOT_LIB=${SYSROOT_LIB:-/home/dev/k618/arm64-sysroot/lib}
EXTRA_LFLAGS=()
[ -d "$SYSROOT_LIB" ] && EXTRA_LFLAGS+=(-L"$SYSROOT_LIB")
"$CLANG" --target=aarch64-linux-gnu -O2 -Wall -Wextra -Wno-sign-compare \
	-I"$OUT" -I"$DIR" \
	-I"$OUT/libbpf-install/usr/include" \
	-I"$COMMON/tools/sched_ext/include" \
	-I"$COMMON/tools/include/uapi" \
	"${EXTRA_LFLAGS[@]}" \
	"$DIR/scx_oryon.c" "$OUT/libbpf/libbpf.a" \
	-lelf -lz -static -o "$OUT/scx_oryon"

ls -lh "$OUT/scx_oryon"
echo "[scx_oryon] OK: $OUT/scx_oryon"
