#!/system/bin/sh
# Post-reboot ART re-optimization helper for SM8750 Oryon (+lse,+crc,+fp16,+dotprod).
# Only run AFTER rebooting with dalvik.vm.isa.arm64.features=lse,crc,fp16,dotprod active!
set -u

FEAT=$(getprop dalvik.vm.isa.arm64.features)
echo "[chaos-rt] live dalvik.vm.isa.arm64.features=$FEAT"
case "$FEAT" in
*lse*) ;;
*)
  echo "[chaos-rt] ERROR: lse not active yet! Reboot once so system.prop takes effect, then re-run."
  exit 1
  ;;
esac

echo "[chaos-rt] 1/3 Rebuilding boot image & system_server via odrefresh --force-compile ..."
/apex/com.android.art/bin/odrefresh --force-compile || true

echo "[chaos-rt] 2/3 Recompiling core system UI (speed) ..."
for pkg in com.android.systemui com.android.launcher com.android.settings; do
  echo "  -> speed: $pkg"
  cmd package compile -m speed -f "$pkg" >/dev/null 2>&1 || true
done

echo "[chaos-rt] 3/3 Recompiling heavy daily apps (speed-profile if prof exists, else speed) ..."
for pkg in com.tencent.mm com.tencent.mobileqq tv.danmaku.bili com.ss.android.ugc.aweme com.twitter.android com.max.xiaoheihe com.android.chrome com.google.android.inputmethod.latin; do
  if pm path "$pkg" >/dev/null 2>&1; then
    cmd package compile -m speed-profile -f "$pkg" >/dev/null 2>&1 || true
    odex=$(ls /data/app/*/${pkg}*/oat/arm64/base.odex 2>/dev/null | head -n 1)
    cf=""
    [ -r "$odex" ] && cf=$(oatdump --header-only --oat-file="$odex" 2>/dev/null | awk -F'= ' '/compiler-filter/{print $2; exit}')
    if [ "$cf" != "speed-profile" ]; then
      echo "  -> speed (no prof, fallback from ${cf:-none}): $pkg"
      cmd package compile -m speed -f "$pkg" >/dev/null 2>&1 || true
    else
      echo "  -> speed-profile (AppImage+hot): $pkg"
    fi
  fi
done

echo "[chaos-rt] Verifying compiled ISA features:"
for f in /data/misc/apexdata/com.android.art/dalvik-cache/arm64/boot.oat \
         /data/dalvik-cache/arm64/system_ext@priv-app@SystemUI@SystemUI.apk@classes.dex; do
  if [ -r "$f" ]; then
    echo "  $f:"
    oatdump --header-only --oat-file="$f" 2>/dev/null | grep -A 1 "INSTRUCTION SET FEATURES" || true
  fi
done
echo "[chaos-rt] DONE."
