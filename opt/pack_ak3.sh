#!/usr/bin/env bash
# opt/pack_ak3.sh —— OnePlus 13 (SM8750, arm64-only) AnyKernel3 卡刷包封装
# 目的：跨 ColorOS OTA 升级直接保留手机当前 boot 分区的 AVB VBMeta 属性
#       （com.android.build.boot.{os_version,security_patch,fingerprint}），只替换内核 Image 与 header cmdline。
# 输入：out/boot/boot-full.img（scripts/build_bootimg.sh 产物：Image 内已含 zstd 驱动层 + CONFIG_CMDLINE）
# 输出：out/boot/op13-6.18-ak3.zip + out/boot/op13-6.18-ak3.zip.sha256
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
cd "$ROOT"
info() { echo "[pack_ak3] $*"; }

# ---- 输入检查 ----
RAW=out/boot/boot-full.img
OUT=out/boot/op13-6.18-ak3.zip
TMPL=$ROOT/opt/ak3/anykernel.sh
UNPACK=$ROOT/src/mkbootimg/unpack_bootimg.py

[ -f "$RAW" ] || { echo "pack_ak3: $RAW 不存在（先跑 scripts/build_bootimg.sh）" >&2; exit 1; }
[ -f "$TMPL" ] || { echo "pack_ak3: 缺少模板 $TMPL" >&2; exit 1; }
[ -f "$UNPACK" ] || { echo "pack_ak3: 缺少 $UNPACK" >&2; exit 1; }

REL=$(cat out/gki/include/config/kernel.release 2>/dev/null || true)
[ -n "$REL" ] || REL="6.18-oneplus13-4k-aosp17"

# ---- 锁定上游 osm0sis/AnyKernel3 缓存（脚本 master + 纯 64 位 arm64-tools）----
# SM8750 (Oryon) 不支持 32 位 ARM EL0，master 分支自带的 32 位 tools/* 会报 Exec format error；
# 必须用官方 arm64-tools 分支的 64 位 aarch64 二进制（且 magiskboot v31.1 实机已验证不误拆 75 MiB 内核、
# 正确平移 96 MiB boot 分区 AVB footer 并原样保留 OTA VBMeta 属性）。
AK3_CACHE=${AK3_CACHE:-/home/dev/k618/ak3_cache}
AK3_REPO="https://github.com/osm0sis/AnyKernel3.git"
AK3_BASE_REV=41f04bdb4ee30a44e429c2c1131d5e8bb32b15f1
AK3_ARM64_REV=cc7d2cee9b1b4298f6ab8666eb4486dea342748c
BASE_DIR=$AK3_CACHE/base-${AK3_BASE_REV:0:12}
ARM64_DIR=$AK3_CACHE/arm64-${AK3_ARM64_REV:0:12}

mkdir -p "$AK3_CACHE"

fetch_pinned() {
    local dir=$1 branch=$2 rev=$3 label=$4
    if [ -d "$dir/.git" ] && [ "$(git -C "$dir" rev-parse HEAD 2>/dev/null || true)" = "$rev" ]; then
        return 0
    fi
    info "拉取 AnyKernel3 ($label @ ${rev:0:12}) ..."
    rm -rf "$dir.tmp"
    git clone --quiet --depth 1 --branch "$branch" "$AK3_REPO" "$dir.tmp"
    if [ "$(git -C "$dir.tmp" rev-parse HEAD)" != "$rev" ]; then
        git -C "$dir.tmp" fetch --quiet --depth 1 origin "$rev"
        git -C "$dir.tmp" checkout --quiet "$rev"
    fi
    [ "$(git -C "$dir.tmp" rev-parse HEAD)" = "$rev" ] \
        || { rm -rf "$dir.tmp"; echo "pack_ak3: $label 提交不匹配期望 $rev" >&2; exit 1; }
    rm -rf "$dir"
    mv "$dir.tmp" "$dir"
}

fetch_pinned "$BASE_DIR" master "$AK3_BASE_REV" "master"
fetch_pinned "$ARM64_DIR" arm64-tools "$AK3_ARM64_REV" "arm64-tools"

# ---- 解包 boot-full.img，提取 Image 与 header cmdline ----
STAGE=$(mktemp -d)
trap 'rm -rf "$STAGE"' EXIT

mkdir -p "$STAGE/unpack" "$STAGE/ak3"
UNPACK_INFO=$(python3 "$UNPACK" --boot_img "$RAW" --out "$STAGE/unpack")
KERNEL=$STAGE/unpack/kernel
[ -f "$KERNEL" ] || { echo "pack_ak3: unpack_bootimg 未产出 kernel" >&2; exit 1; }

KERNEL_SIZE=$(stat -c %s "$KERNEL")
KERNEL_MIB=$(awk "BEGIN{printf \"%.2f\", $KERNEL_SIZE/1048576}")
info "提取 Image = $KERNEL_SIZE B ($KERNEL_MIB MiB)"
if [ "$KERNEL_SIZE" -ge $((94*1024*1024)) ]; then
    echo "pack_ak3: Image $KERNEL_SIZE B 超过 94 MiB 红线（boot 分区 96 MiB 需留 header + AVB 余量），中止" >&2
    exit 1
fi

# 校验 ARM64 Image 魔数（offset 0x38 = "ARM\x64"）
python3 - "$KERNEL" <<'PY'
import sys
with open(sys.argv[1], "rb") as f:
    f.seek(0x38)
    magic = f.read(4)
if magic != b"ARM\x64":
    sys.exit(f"pack_ak3: Image ARM64 魔数异常: {magic!r}")
PY

CMDLINE=$(printf '%s\n' "$UNPACK_INFO" | sed -n 's/^command line args: //p' | head -n 1)
info "kernel.release=$REL"
info "cmdline (${#CMDLINE} chars): $CMDLINE"

# ---- 组装纯 ARM64 AnyKernel3 目录 ----
cp -a "$BASE_DIR/META-INF" "$BASE_DIR/LICENSE" "$STAGE/ak3/"
mkdir -p "$STAGE/ak3/tools"
cp -a "$BASE_DIR/tools/ak3-core.sh" "$STAGE/ak3/tools/"

ARM64_BINS=(busybox fec httools_static lptools_static magiskboot magiskpolicy snapshotupdater_static)
for b in "${ARM64_BINS[@]}"; do
    [ -f "$ARM64_DIR/$b" ] || { echo "pack_ak3: arm64-tools 缺少 $b" >&2; exit 1; }
    cp -a "$ARM64_DIR/$b" "$STAGE/ak3/tools/$b"
    chmod 755 "$STAGE/ak3/tools/$b"
done
chmod 755 "$STAGE/ak3/tools/ak3-core.sh" "$STAGE/ak3/META-INF/com/google/android/update-binary"

# 硬断言：所有工具二进制必须是 64 位 ELF AArch64（防止 32 位 ARM 混入 SM8750 包）
python3 - "$STAGE/ak3/tools" "${ARM64_BINS[@]}" <<'PY'
import os, struct, sys
tools_dir = sys.argv[1]
for name in sys.argv[2:]:
    p = os.path.join(tools_dir, name)
    with open(p, "rb") as f:
        hdr = f.read(20)
    if hdr[:4] != b"\x7fELF" or hdr[4] != 2 or struct.unpack("<H", hdr[18:20])[0] != 183:
        sys.exit(f"pack_ak3: {name} 非 64 位 AArch64 ELF (class={hdr[4]} machine={struct.unpack('<H', hdr[18:20])[0]})")
PY

cp -f "$KERNEL" "$STAGE/ak3/Image"

# 渲染 anykernel.sh（避免 sed 特殊字符转义风险）
python3 - "$TMPL" "$STAGE/ak3/anykernel.sh" "$REL" "$CMDLINE" <<'PY'
import sys
tmpl, dst, rel, cmdline = sys.argv[1:5]
if "'" in cmdline or "\n" in cmdline or "\r" in cmdline:
    sys.exit(f"pack_ak3: cmdline 包含非法字符: {cmdline!r}")
text = open(tmpl, encoding="utf-8").read()
text = text.replace("__KERNEL_RELEASE__", rel).replace("__K618_CMDLINE__", cmdline)
if "__KERNEL_RELEASE__" in text or "__K618_CMDLINE__" in text:
    sys.exit("pack_ak3: anykernel.sh 仍有未替换占位符")
with open(dst, "w", encoding="utf-8", newline="\n") as f:
    f.write(text)
PY
chmod 755 "$STAGE/ak3/anykernel.sh"

cat > "$STAGE/ak3/version" <<EOF
$REL
EOF

cat > "$STAGE/ak3/banner" <<EOF
========================================
 OnePlus 13 (SM8750) Linux 6.18 Kernel
 Release : $REL
 Mode    : AK3 arm64 (AVB OTA-Sync)
========================================
EOF

# ---- 打包 Zip（保留可执行权限；Image 内已有 45 MiB zstd，deflate -6 兼顾速度与体积）----
rm -f "$OUT.tmp" "$OUT"
if command -v zip >/dev/null 2>&1; then
    ( cd "$STAGE/ak3" && zip -q -r -6 "$ROOT/$OUT.tmp" . )
else
    python3 - "$STAGE/ak3" "$ROOT/$OUT.tmp" <<'PY'
import os, stat, sys, zipfile
src, out = sys.argv[1], sys.argv[2]
with zipfile.ZipFile(out, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
    for root, dirs, files in os.walk(src):
        dirs.sort()
        files.sort()
        for fn in files:
            full = os.path.join(root, fn)
            arc = os.path.relpath(full, src)
            st = os.stat(full)
            zi = zipfile.ZipInfo(arc)
            zi.create_system = 3  # Unix
            zi.external_attr = (stat.S_IMODE(st.st_mode) | stat.S_IFREG) << 16
            with open(full, "rb") as f:
                zf.writestr(zi, f.read(), compress_type=zipfile.ZIP_DEFLATED, compresslevel=6)
PY
fi
mv -f "$OUT.tmp" "$OUT"

# ---- 完整性断言 ----
python3 - "$OUT" <<'PY'
import sys, zipfile
p = sys.argv[1]
required = {
    "META-INF/com/google/android/update-binary",
    "META-INF/com/google/android/updater-script",
    "anykernel.sh",
    "tools/ak3-core.sh",
    "tools/magiskboot",
    "tools/busybox",
    "Image",
    "LICENSE",
}
with zipfile.ZipFile(p, "r") as zf:
    bad = zf.testzip()
    if bad is not None:
        sys.exit(f"pack_ak3: zip CRC 校验失败: {bad}")
    names = set(zf.namelist())
    missing = sorted(required - names)
    if missing:
        sys.exit(f"pack_ak3: zip 缺少关键文件: {missing}")
    ak = zf.read("anykernel.sh").decode("utf-8")
    if "__KERNEL_RELEASE__" in ak or "__K618_CMDLINE__" in ak:
        sys.exit("pack_ak3: zip 内 anykernel.sh 存在未替换占位符")
    for exe in ("META-INF/com/google/android/update-binary", "tools/magiskboot", "tools/busybox", "anykernel.sh"):
        mode = (zf.getinfo(exe).external_attr >> 16) & 0o777
        if (mode & 0o111) == 0:
            sys.exit(f"pack_ak3: {exe} 缺少可执行权限 (mode={oct(mode)})")
PY

ZIP_SIZE=$(stat -c %s "$OUT")
ZIP_MIB=$(awk "BEGIN{printf \"%.2f\", $ZIP_SIZE/1048576}")
info "产物 $OUT = $ZIP_SIZE B ($ZIP_MIB MiB)"
sha256sum "$OUT" | tee "${OUT}.sha256"
info "pack_ak3 完成"
