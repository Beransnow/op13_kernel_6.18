#!/usr/bin/env bash
# opt/pack_avb.sh —— 96 MiB boot 分区永久直刷 AVB Hash Footer 封装（读取 opt/avb-props.conf）
# 输入：out/boot/boot-full.img（上游 scripts/build_bootimg.sh 的产物：zstd 驱动层，header 里带 cmdline）
# 输出：out/boot/boot-full-flash-avb.img（100663296 B）+ .info + .sha256
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
cd "$ROOT"
info() { echo "[pack_avb] $*"; }

# ---- 读取 AVB 参数 ----
CONF=$ROOT/opt/avb-props.conf
[ -f "$CONF" ] || { echo "pack_avb: 缺少 $CONF" >&2; exit 1; }
# shellcheck disable=SC1090
. "$CONF"
: "${PARTITION_SIZE:?}" "${PARTITION_NAME:?}" "${ALGORITHM:?}" "${PROP_OS_VERSION:?}" "${PROP_FINGERPRINT:?}" "${PROP_SECURITY_PATCH:?}"

# ---- 原厂值优先：device/op13/stock/avb-stock.txt（取法见 opt/avb-props.conf）----
# KeyMint 拿到的 boot 系统版本与补丁级别来自这里的 os_version / security_patch：低于手机上原厂的值算降级，
# 高于它则以后刷回原厂 boot 时降级，两种都可能让锁屏密码、指纹失效。所以有原厂记录就以它为准，
# 没有就沿用 avb-props.conf，并明确提示"未核对"
STOCK=$ROOT/device/op13/stock/avb-stock.txt
AVB_SRC="opt/avb-props.conf（未与原厂核对）"
if [ -f "$STOCK" ]; then
    STOCK_VARS=$(python3 -I - "$STOCK" <<'PY'
import re, shlex, sys
lines = [l.rstrip("\r\n") for l in open(sys.argv[1], encoding="utf-8", errors="replace")]
props = {}
for i, l in enumerate(lines):
    # avbtool info_image：    Prop: com.android.build.init_boot.os_version -> '16'
    m = re.search(r"Prop: (com\.android\.build\.[\w.]+) -> '(.*)'\s*$", l)
    if m:
        props.setdefault(m[1], m[2])
        continue
    # 手机上 strings -n 2 | grep -A1：键一行，值在下一行
    s = l.strip()
    if re.fullmatch(r"com\.android\.build\.[\w.]+", s) and i + 1 < len(lines):
        props.setdefault(s, lines[i + 1].strip())
# 同一个 ROM 版本的分区版本号、补丁级别相同；init_boot 不被本 fork 改动，最可靠。boot 只认原厂镜像的记录，
# vendor_boot 的是 vendor 补丁级别，放最后
order = ("init_boot", "boot", "vendor_boot")
want = {"os_version": "PROP_OS_VERSION", "security_patch": "PROP_SECURITY_PATCH", "fingerprint": "PROP_FINGERPRINT"}
fmt = {"os_version": r"\d+(\.\d+){0,2}", "security_patch": r"\d{4}-\d{2}-\d{2}", "fingerprint": r"\S+/\S+:\S+"}
src = set()
for k, var in want.items():
    for part in order:
        v = props.get(f"com.android.build.{part}.{k}")
        if v:
            if not re.fullmatch(fmt[k], v):
                sys.exit(f"pack_avb: {sys.argv[1]}: {part}.{k} = {v!r} 格式不对")
            print(f"{var}={shlex.quote(v)}")
            src.add(part)
            break
    else:
        if k != "fingerprint":
            sys.exit(f"pack_avb: {sys.argv[1]}: 缺少 {k}（init_boot、boot、vendor_boot 都没有）")
print("STOCK_PARTS=" + shlex.quote("+".join(p for p in order if p in src)))
PY
    ) || { echo "pack_avb: 原厂记录 $STOCK 解析失败" >&2; exit 1; }
    CONF_OS=$PROP_OS_VERSION CONF_SP=$PROP_SECURITY_PATCH
    eval "$STOCK_VARS"
    AVB_SRC="device/op13/stock/avb-stock.txt（原厂 $STOCK_PARTS）"
    [ "$CONF_OS" = "$PROP_OS_VERSION" ] || info "os_version：avb-props.conf 的 $CONF_OS 改用原厂 $PROP_OS_VERSION"
    [ "$CONF_SP" = "$PROP_SECURITY_PATCH" ] || info "security_patch：avb-props.conf 的 $CONF_SP 改用原厂 $PROP_SECURITY_PATCH"
else
    echo "::warning::AVB 参数未与原厂核对：缺少 device/op13/stock/avb-stock.txt，沿用 opt/avb-props.conf（os_version=$PROP_OS_VERSION security_patch=$PROP_SECURITY_PATCH）。刷入前请按 opt/avb-props.conf 的说明取原厂值"
fi
info "AVB 参数来源：$AVB_SRC；os_version=$PROP_OS_VERSION security_patch=$PROP_SECURITY_PATCH"
if [ -n "${GITHUB_STEP_SUMMARY:-}" ]; then
    {
        echo '### AVB 封装参数'
        echo "- 来源：$AVB_SRC"
        echo "- os_version=$PROP_OS_VERSION，security_patch=$PROP_SECURITY_PATCH"
        echo "- fingerprint=$PROP_FINGERPRINT"
    } >> "$GITHUB_STEP_SUMMARY"
fi

# ---- avbtool / 测试密钥 ----
TOOLS=${AVB_TOOLS:-/home/dev/k618/avb_pack}
mkdir -p "$TOOLS"
# avbtool 锁定到 platform/external/avb 的固定提交并校验 SHA256（avbtool 1.3.0），文件名带提交号：
# 换版本时改这两行即可，旧缓存不会被误用
AVB_REV=761178607206f4cb2af79ed9eec52d8cbd814adb
AVB_SHA256=e5a664a38db623da00f080219bc0ee60a640a9dc4a872803616fae4938ac749b
AVBTOOL=$TOOLS/avbtool-${AVB_REV:0:12}.py
KEY=$TOOLS/testkey_rsa4096.pem
if [ ! -s "$AVBTOOL" ] || [ "$(sha256sum "$AVBTOOL" | cut -d' ' -f1)" != "$AVB_SHA256" ]; then
    info "下载 AOSP avbtool.py（avb@${AVB_REV:0:12}）..."
    # 先落临时文件、校验 SHA256 再改名：下载/解码中断或内容被替换时不会留下可用的坏文件
    curl -fsSL "https://android.googlesource.com/platform/external/avb/+/$AVB_REV/avbtool.py?format=TEXT" \
        | base64 -d > "$AVBTOOL.tmp"
    [ "$(sha256sum "$AVBTOOL.tmp" | cut -d' ' -f1)" = "$AVB_SHA256" ] \
        || { rm -f "$AVBTOOL.tmp"; echo "pack_avb: avbtool.py SHA256 不符（avb@$AVB_REV）" >&2; exit 1; }
    mv -f "$AVBTOOL.tmp" "$AVBTOOL"
fi
if [ ! -s "$KEY" ]; then
    info "生成一次性 RSA4096 测试私钥 ..."
    # umask 077：私钥从创建起就只对本用户可读；同样先写临时文件，避免半截私钥
    ( umask 077 && openssl genrsa -out "$KEY.tmp" 4096 2>/dev/null )
    mv -f "$KEY.tmp" "$KEY"
fi

# ---- 裸包体积门禁（< 94 MiB，boot 分区 96 MiB 留 2 MiB AVB 余量）----
RAW=out/boot/boot-full.img
OUT=out/boot/boot-full-flash-avb.img
[ -f "$RAW" ] || { echo "pack_avb: $RAW 不存在（先跑 scripts/build_bootimg.sh）" >&2; exit 1; }
RAW_SIZE=$(stat -c %s "$RAW")
RAW_MIB=$(awk "BEGIN{printf \"%.2f\", $RAW_SIZE/1048576}")
info "裸包 $RAW = $RAW_SIZE B ($RAW_MIB MiB)"
if [ "$RAW_SIZE" -ge $((94*1024*1024)) ]; then
    echo "pack_avb: 裸包 $RAW_SIZE B 超过 94 MiB 红线，中止" >&2
    exit 1
fi

# ---- 封装 ----
cp -f "$RAW" "$OUT"
python3 "$AVBTOOL" add_hash_footer \
    --image "$OUT" \
    --partition_size "$PARTITION_SIZE" \
    --partition_name "$PARTITION_NAME" \
    --algorithm "$ALGORITHM" \
    --key "$KEY" \
    --prop "com.android.build.boot.os_version:$PROP_OS_VERSION" \
    --prop "com.android.build.boot.fingerprint:$PROP_FINGERPRINT" \
    --prop "com.android.build.boot.security_patch:$PROP_SECURITY_PATCH"

python3 "$AVBTOOL" info_image --image "$OUT" | tee out/boot/boot-full-flash-avb.info

# ---- 断言 ----
grep -q "Image size:               $PARTITION_SIZE bytes" out/boot/boot-full-flash-avb.info \
    || { echo "pack_avb: 断言失败 Image size != $PARTITION_SIZE" >&2; exit 1; }
grep -qE 'VBMeta size:[[:space:]]+[1-9][0-9]* bytes' out/boot/boot-full-flash-avb.info \
    || { echo "pack_avb: 断言失败 VBMeta size 非正整数" >&2; exit 1; }
for prop in \
    "os_version -> '$PROP_OS_VERSION'" \
    "fingerprint -> '$PROP_FINGERPRINT'" \
    "security_patch -> '$PROP_SECURITY_PATCH'"; do
    grep -qF "$prop" out/boot/boot-full-flash-avb.info \
        || { echo "pack_avb: 断言失败缺少 Prop: $prop" >&2; exit 1; }
done

FINAL_SIZE=$(stat -c %s "$OUT")
[ "$FINAL_SIZE" -eq "$PARTITION_SIZE" ] || { echo "pack_avb: 产物大小 $FINAL_SIZE != $PARTITION_SIZE" >&2; exit 1; }
info "产物 $OUT = $FINAL_SIZE B"
sha256sum "$OUT" | tee out/boot/boot-full-flash-avb.sha256
info "pack_avb 完成"
