#!/usr/bin/env bash
# Two-stage LLVM 22 IR-PGO + Full-LTO + ExtTSP + Oryon-1 builder for Wave 1 daily-use libraries.
set -euo pipefail

DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
source "$DIR/env.sh"

ADB="${ADB:-/mnt/c/WINDOWS/system32/adb.exe}"
SER="${ADB_SERIAL:-}"
ADB_CMD=("$ADB")
[ -n "$SER" ] && ADB_CMD+=(-s "$SER")
adb_run() { "${ADB_CMD[@]}" "$@" < /dev/null; }

SRC="$USERLAND_OUT/src"
OUT="$USERLAND_OUT/out_libs"
PGO_DIR="$USERLAND_OUT/pgo"
STOCK="$USERLAND_OUT/stock_libs"
CHECK="$DIR/check_abi.py"
PGO_RT="-Wl,-u,__llvm_profile_runtime -l:libclang_rt.profile-aarch64-android.a"
mkdir -p "$OUT" "$PGO_DIR" "$USERLAND_OUT/obj_pgo" "$USERLAND_OUT/pgo_libs"

build_one() {
  local mode="$1" lib="$2" prof="$3"
  local cf="$ORYON_CFLAGS" lf="$ORYON_LDFLAGS" dst="$OUT"
  if [ "$mode" = "gen" ]; then
    cf="$cf -fprofile-generate"
    lf="$lf $PGO_RT"
    dst="$USERLAND_OUT/pgo_libs"
  else
    cf="$cf $ORYON_LTO_CFLAGS -fprofile-use=$prof"
    lf="$lf $ORYON_LTO_LDFLAGS"
    dst="$OUT"
  fi
  local B="$USERLAND_OUT/obj_pgo/${mode}_${lib}"
  rm -rf "$B"; mkdir -p "$B"

  case "$lib" in
    libharfbuzz_ng.so)
      local HB="$SRC/harfbuzz-11.4.1/src"
      $CXX $cf -std=c++17 -fno-exceptions -fno-rtti -fno-threadsafe-statics \
        -DHAVE_PTHREAD -DHAVE_STDBOOL_H -DHAVE_ATEXIT -DHAVE_ISATTY -DHAVE_MMAP -DHAVE_MPROTECT -DHAVE_SYS_MMAN_H -DHAVE_UNISTD_H \
        -I"$HB" -c "$HB/harfbuzz.cc" -o "$B/harfbuzz.o"
      $CXX $lf -shared -Wl,-soname,libharfbuzz_ng.so "$B/harfbuzz.o" $ORYON_LIBS -o "$dst/libharfbuzz_ng.so"
      ;;
    libjpeg.so)
      local JP="$SRC/libjpeg-turbo-3.1.1"
      local C="$USERLAND_OUT/obj/jpeg"
      local JINC="-I$C -I$C/simd/arm -I$JP/src -I$JP/simd -I$JP/simd/arm"
      local JPEG16=(jcapistd.c jccolor.c jcdiffct.c jclossls.c jcmainct.c jcprepct.c jcsample.c jdapistd.c jdcolor.c jddiffct.c jdlossls.c jdmainct.c jdpostct.c jdsample.c jutils.c)
      local JPEG12=("${JPEG16[@]}" jccoefct.c jcdctmgr.c jdcoefct.c jddctmgr.c jdmerge.c jfdctfst.c jfdctint.c jidctflt.c jidctfst.c jidctint.c jidctred.c jquant1.c jquant2.c)
      local JPEG8=("${JPEG12[@]}" jcapimin.c jchuff.c jcicc.c jcinit.c jclhuff.c jcmarker.c jcmaster.c jcomapi.c jcparam.c jcphuff.c jctrans.c jdapimin.c jdatadst.c jdatasrc.c jdhuff.c jdicc.c jdinput.c jdlhuff.c jdmarker.c jdmaster.c jdphuff.c jdtrans.c jerror.c jfdctflt.c jmemmgr.c jmemnobs.c jpeg_nbits.c jaricom.c jcarith.c jdarith.c)
      local SIMD=(arm/jcgray-neon.c arm/jcphuff-neon.c arm/jcsample-neon.c arm/jdmerge-neon.c arm/jdsample-neon.c arm/jfdctfst-neon.c arm/jidctred-neon.c arm/jquanti-neon.c arm/jccolor-neon.c arm/jidctint-neon.c arm/jidctfst-neon.c arm/aarch64/jchuff-neon.c arm/jdcolor-neon.c arm/jfdctint-neon.c arm/aarch64/jsimd.c)
      for f in "${JPEG16[@]}"; do $CC $cf -DBITS_IN_JSAMPLE=16 $JINC -c "$JP/src/$f" -o "$B/16_${f%.c}.o"; done
      for f in "${JPEG12[@]}"; do $CC $cf -DBITS_IN_JSAMPLE=12 $JINC -c "$JP/src/$f" -o "$B/12_${f%.c}.o"; done
      for f in "${JPEG8[@]}"; do $CC $cf -DBITS_IN_JSAMPLE=8 -DNEON_INTRINSICS $JINC -c "$JP/src/$f" -o "$B/8_${f%.c}.o"; done
      for f in "${SIMD[@]}"; do local bn=$(echo "$f" | tr '/' '_'); $CC $cf -DBITS_IN_JSAMPLE=8 -DNEON_INTRINSICS $JINC -c "$JP/simd/$f" -o "$B/s_${bn%.c}.o"; done
      $CC $lf -shared -Wl,-soname,libjpeg.so "$B"/*.o $ORYON_LIBS -o "$dst/libjpeg.so"
      ;;
    libexpat.so)
      local EX="$SRC/expat-2.7.1/lib"
      local C="$USERLAND_OUT/obj/expat"
      for f in xmlparse.c xmlrole.c xmltok.c; do
        $CC $cf -DHAVE_EXPAT_CONFIG_H -I"$C" -I"$EX" -c "$EX/$f" -o "$B/${f%.c}.o"
      done
      $CC $lf -shared -Wl,-soname,libexpat.so "$B"/*.o $ORYON_LIBS -o "$dst/libexpat.so"
      ;;
    libpcre2.so)
      local PC="$SRC/pcre2-10.46/src"
      local C="$USERLAND_OUT/obj/pcre2"
      local PCRE=(pcre2_auto_possess.c pcre2_chkdint.c pcre2_compile.c pcre2_compile_cgroup.c pcre2_compile_class.c pcre2_config.c pcre2_context.c pcre2_convert.c pcre2_dfa_match.c pcre2_error.c pcre2_extuni.c pcre2_find_bracket.c pcre2_jit_compile.c pcre2_maketables.c pcre2_match.c pcre2_match_data.c pcre2_newline.c pcre2_ord2utf.c pcre2_pattern_info.c pcre2_script_run.c pcre2_serialize.c pcre2_string_utils.c pcre2_study.c pcre2_substitute.c pcre2_substring.c pcre2_tables.c pcre2_ucd.c pcre2_valid_utf.c pcre2_xclass.c)
      $CC $cf -DHAVE_CONFIG_H -DPCRE2_CODE_UNIT_WIDTH=8 -I"$C" -I"$PC" -c "$C/pcre2_chartables.c" -o "$B/chartables.o"
      for f in "${PCRE[@]}"; do [ -f "$PC/$f" ] && $CC $cf -DHAVE_CONFIG_H -DPCRE2_CODE_UNIT_WIDTH=8 -I"$C" -I"$PC" -c "$PC/$f" -o "$B/${f%.c}.o"; done
      $CC $lf -shared -Wl,-soname,libpcre2.so "$B"/*.o $ORYON_LIBS -o "$dst/libpcre2.so"
      ;;
    liblz4.so)
      local LZ="$SRC/lz4-1.10.0/lib"
      for f in lz4.c lz4hc.c lz4frame.c xxhash.c; do
        $CC $cf -I"$LZ" -c "$LZ/$f" -o "$B/${f%.c}.o"
      done
      $CC $lf -shared -Wl,-soname,liblz4.so "$B"/*.o $ORYON_LIBS -o "$dst/liblz4.so"
      ;;
    libpng.so)
      local PN="$SRC/libpng-1.6.51"
      local C="$USERLAND_OUT/obj/png"
      local PNGS=(png.c pngerror.c pngget.c pngmem.c pngpread.c pngread.c pngrio.c pngrtran.c pngrutil.c pngset.c pngtrans.c pngwio.c pngwrite.c pngwtran.c pngwutil.c arm/arm_init.c arm/filter_neon_intrinsics.c arm/palette_neon_intrinsics.c)
      for f in "${PNGS[@]}"; do local bn=$(echo "$f" | tr '/' '_'); $CC $cf -DPNG_ARM_NEON_OPT=2 -DPNG_ARM_NEON_IMPLEMENTATION=1 -I"$C" -I"$PN" -c "$PN/$f" -o "$B/${bn%.c}.o"; done
      $CC $lf -shared -Wl,-soname,libpng.so "$B"/*.o -lz $ORYON_LIBS -o "$dst/libpng.so"
      ;;
  esac
  if [ "$mode" = "use" ]; then
    $STRIP --strip-unneeded "$dst/$lib"
    python3 "$CHECK" "$STOCK/$lib" "$dst/$lib"
  fi
}

LIBS=(libharfbuzz_ng.so libjpeg.so libexpat.so libpcre2.so liblz4.so libpng.so)

echo "=== STAGE 1: BUILD PGO-INSTRUMENTED WAVE 1 LIBS ==="
for lib in "${LIBS[@]}"; do
  echo "  [gen] $lib"
  build_one gen "$lib" ""
done

echo "=== STAGE 1.5: COLLECT REAL SM8750 PGO PROFILES ON DEVICE ==="
BENCH_BIN=/home/lily/.gemini/antigravity/brain/0128b59a-95f3-4879-81bd-e3051aa4aef7/scratch/ul_bench/bench_ul
WIN_TMP=/mnt/d/_ul_pgo
rm -rf "$WIN_TMP"; mkdir -p "$WIN_TMP"
cp "$BENCH_BIN" "$USERLAND_OUT/pgo_libs"/*.so "$WIN_TMP/"
adb_run shell "rm -rf /data/local/tmp/ul_pgo && mkdir -p /data/local/tmp/ul_pgo"
for f in bench_ul "${LIBS[@]}"; do
  adb_run push "D:/_ul_pgo/$f" "/data/local/tmp/ul_pgo/$f" >/dev/null 2>&1
done
adb_run shell "chmod 0755 /data/local/tmp/ul_pgo/bench_ul && LLVM_PROFILE_FILE=/data/local/tmp/ul_pgo/w1_%m.profraw /data/local/tmp/ul_pgo/bench_ul /data/local/tmp/ul_pgo && chmod 0644 /data/local/tmp/ul_pgo/*.profraw" 2>&1 | tr -d '\r'
rm -f "$PGO_DIR"/*.profraw "$PGO_DIR/wave1.profdata"
for rf in $(adb_run shell "ls /data/local/tmp/ul_pgo/*.profraw" 2>/dev/null | tr -d '\r'); do
  bn=$(basename "$rf")
  adb_run pull "$rf" "D:/_ul_pgo/$bn" >/dev/null 2>&1
  mv -f "$WIN_TMP/$bn" "$PGO_DIR/$bn"
done
adb_run shell "rm -rf /data/local/tmp/ul_pgo" >/dev/null 2>&1
rm -rf "$WIN_TMP"
$PROFDATA merge -o "$PGO_DIR/wave1.profdata" "$PGO_DIR"/*.profraw
$PROFDATA show "$PGO_DIR/wave1.profdata" | head -n 8

echo "=== STAGE 2: BUILD FINAL ORYON-1 + PGO + FULL-LTO + EXTTSP WAVE 1 LIBS ==="
for lib in "${LIBS[@]}"; do
  echo "  [use] $lib"
  build_one use "$lib" "$PGO_DIR/wave1.profdata"
done
echo "=== STAGE 3: PINNED-CORE ABBA BENCHMARK (C1 cpu6 + C0 cpu2) ==="
WIN_TMP=/mnt/d/_ul_bench2
rm -rf "$WIN_TMP"; mkdir -p "$WIN_TMP"
cp "$BENCH_BIN" "$OUT"/*.so "$WIN_TMP/"
adb_run shell "rm -rf /data/local/tmp/ul_pgo2 && mkdir -p /data/local/tmp/ul_pgo2"
for f in bench_ul "${LIBS[@]}"; do
  adb_run push "D:/_ul_bench2/$f" "/data/local/tmp/ul_pgo2/$f" >/dev/null 2>&1
done
rm -rf "$WIN_TMP"
adb_run shell "
chmod 0755 /data/local/tmp/ul_pgo2/bench_ul
echo '=== PINNED PRIME CPU6 (ABBA) ==='
taskset -c 6 /data/local/tmp/ul_pgo2/bench_ul /system/lib64
taskset -c 6 /data/local/tmp/ul_pgo2/bench_ul /data/local/tmp/ul_pgo2
taskset -c 6 /data/local/tmp/ul_pgo2/bench_ul /data/local/tmp/ul_pgo2
taskset -c 6 /data/local/tmp/ul_pgo2/bench_ul /system/lib64
echo '=== PINNED PERF CPU2 (ABBA) ==='
taskset -c 2 /data/local/tmp/ul_pgo2/bench_ul /system/lib64
taskset -c 2 /data/local/tmp/ul_pgo2/bench_ul /data/local/tmp/ul_pgo2
taskset -c 2 /data/local/tmp/ul_pgo2/bench_ul /data/local/tmp/ul_pgo2
taskset -c 2 /data/local/tmp/ul_pgo2/bench_ul /system/lib64
rm -rf /data/local/tmp/ul_pgo2
" 2>&1 | tr -d '\r'
