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
