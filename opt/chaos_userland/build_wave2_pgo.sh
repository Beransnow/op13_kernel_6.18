#!/usr/bin/env bash
# Two-stage LLVM 22 IR-PGO + Full-LTO + ExtTSP + Oryon-1 builder for Wave 2 (libjpeg.so + liblz4.so).
set -euo pipefail

DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
source "$DIR/env.sh"

ADB="${ADB:-adb}"
SER="${ADB_SERIAL:-ba46281e}"
ADB_CMD=("$ADB")
[ -n "$SER" ] && ADB_CMD+=(-s "$SER")
adb_run() { "${ADB_CMD[@]}" "$@" < /dev/null; }

SRC="$USERLAND_OUT/src"
OUT="$USERLAND_OUT/out_libs"
PGO_DIR="$USERLAND_OUT/pgo"
STOCK="$USERLAND_OUT/stock_libs"
CHECK="$DIR/check_abi.py"
PGO_RT="-Wl,-u,__llvm_profile_runtime -l:libclang_rt.profile-aarch64-android.a"
WORK="$USERLAND_OUT/obj_w2"
mkdir -p "$OUT" "$PGO_DIR" "$WORK" "$USERLAND_OUT/pgo_libs"

# Build a small self-contained ARM64 benchmark for libjpeg.so + liblz4.so (both PGO workload and ABBA bench)
cat > "$WORK/bench_w2.c" <<'EOF'
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

/* Minimal libjpeg-turbo ABI declarations (matches jpeglib.h v62/v80 on Android) */
struct jpeg_error_mgr_stub { char opaque[256]; };
struct jpeg_compress_stub  { void *err; char opaque[1024]; };
struct jpeg_decompress_stub { void *err; char opaque[1536]; };

static int bench_lz4(const char *dir) {
    char path[256];
    snprintf(path, sizeof(path), "%s/liblz4.so", dir);
    void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!h) { fprintf(stderr, "dlopen %s failed: %s\n", path, dlerror()); return 1; }
    int (*c_def)(const char *, char *, int, int) = dlsym(h, "LZ4_compress_default");
    int (*c_hc)(const char *, char *, int, int, int) = dlsym(h, "LZ4_compress_HC");
    int (*d_safe)(const char *, char *, int, int) = dlsym(h, "LZ4_decompress_safe");
    int (*c_bound)(int) = dlsym(h, "LZ4_compressBound");
    if (!c_def || !c_hc || !d_safe || !c_bound) {
        fprintf(stderr, "lz4 dlsym failed\n"); return 1;
    }

    const int sz = 1024 * 1024;
    int maxd = c_bound(sz);
    char *src = malloc(sz), *cmp = malloc(maxd), *out = malloc(sz);
    const char *pat = "android.app.ActivityThread$H.handleMessage;com.tencent.mm;memcomp_page_payload_64k_";
    size_t plen = strlen(pat);
    for (int i = 0; i < sz; i++)
        src[i] = (char)(pat[i % plen] ^ ((i >> 11) & 0x3f));

    int csz = c_def(src, cmp, sz, maxd);
    if (csz <= 0 || d_safe(cmp, out, csz, sz) != sz || memcmp(src, out, sz) != 0) {
        fprintf(stderr, "lz4 roundtrip mismatch!\n"); return 1;
    }

    double t0 = now_ms();
    for (int r = 0; r < 120; r++) csz = c_def(src, cmp, sz, maxd);
    double t_c = now_ms() - t0;

    t0 = now_ms();
    for (int r = 0; r < 600; r++) d_safe(cmp, out, csz, sz);
    double t_d = now_ms() - t0;

    t0 = now_ms();
    for (int r = 0; r < 8; r++) c_hc(src, cmp, sz, maxd, 9);
    double t_hc = now_ms() - t0;

    printf("lz4[%s]: comp=%.2fms decomp=%.2fms hc=%.2fms (csz=%d)\n", dir, t_c, t_d, t_hc, csz);
    free(src); free(cmp); free(out);
    dlclose(h);
    return 0;
}

/* libjpeg benchmark using standard libjpeg API via headers compiled directly */
#include <jpeglib.h>

static int bench_jpeg(const char *dir) {
    char path[256];
    snprintf(path, sizeof(path), "%s/libjpeg.so", dir);
    void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!h) { fprintf(stderr, "dlopen %s failed: %s\n", path, dlerror()); return 1; }

    struct jpeg_error_mgr *(*std_err)(struct jpeg_error_mgr *) = dlsym(h, "jpeg_std_error");
    void (*create_c)(j_compress_ptr, int, size_t) = dlsym(h, "jpeg_CreateCompress");
    void (*destroy_c)(j_compress_ptr) = dlsym(h, "jpeg_destroy_compress");
    void (*mem_dest)(j_compress_ptr, unsigned char **, unsigned long *) = dlsym(h, "jpeg_mem_dest");
    void (*set_def)(j_compress_ptr) = dlsym(h, "jpeg_set_defaults");
    void (*set_q)(j_compress_ptr, int, boolean) = dlsym(h, "jpeg_set_quality");
    void (*start_c)(j_compress_ptr, boolean) = dlsym(h, "jpeg_start_compress");
    JDIMENSION (*write_sl)(j_compress_ptr, JSAMPARRAY, JDIMENSION) = dlsym(h, "jpeg_write_scanlines");
    void (*fin_c)(j_compress_ptr) = dlsym(h, "jpeg_finish_compress");

    void (*create_d)(j_decompress_ptr, int, size_t) = dlsym(h, "jpeg_CreateDecompress");
    void (*destroy_d)(j_decompress_ptr) = dlsym(h, "jpeg_destroy_decompress");
    void (*mem_src)(j_decompress_ptr, const unsigned char *, unsigned long) = dlsym(h, "jpeg_mem_src");
    int (*read_hdr)(j_decompress_ptr, boolean) = dlsym(h, "jpeg_read_header");
    boolean (*start_d)(j_decompress_ptr) = dlsym(h, "jpeg_start_decompress");
    JDIMENSION (*read_sl)(j_decompress_ptr, JSAMPARRAY, JDIMENSION) = dlsym(h, "jpeg_read_scanlines");
    boolean (*fin_d)(j_decompress_ptr) = dlsym(h, "jpeg_finish_decompress");

    if (!std_err || !create_c || !mem_dest || !create_d || !mem_src) {
        fprintf(stderr, "jpeg dlsym failed\n"); return 1;
    }

    const int W = 1280, H = 720;
    unsigned char *rgb = malloc((size_t)W * H * 3);
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            size_t idx = ((size_t)y * W + x) * 3;
            rgb[idx + 0] = (unsigned char)((x * 3 + y) & 255);
            rgb[idx + 1] = (unsigned char)(((x ^ y) * 5) & 255);
            rgb[idx + 2] = (unsigned char)((y * 2 + (x >> 2)) & 255);
        }
    }

    unsigned char *jbuf = NULL;
    unsigned long jsz = 0;

    double t0 = now_ms();
    for (int r = 0; r < 15; r++) {
        struct jpeg_compress_struct cinfo;
        struct jpeg_error_mgr jerr;
        free(jbuf); jbuf = NULL; jsz = 0;
        cinfo.err = std_err(&jerr);
        create_c(&cinfo, JPEG_LIB_VERSION, sizeof(cinfo));
        mem_dest(&cinfo, &jbuf, &jsz);
        cinfo.image_width = W;
        cinfo.image_height = H;
        cinfo.input_components = 3;
        cinfo.in_color_space = JCS_RGB;
        set_def(&cinfo);
        set_q(&cinfo, 85, TRUE);
        start_c(&cinfo, TRUE);
        while (cinfo.next_scanline < cinfo.image_height) {
            JSAMPROW row = &rgb[cinfo.next_scanline * W * 3];
            write_sl(&cinfo, &row, 1);
        }
        fin_c(&cinfo);
        destroy_c(&cinfo);
    }
    double t_enc = now_ms() - t0;

    unsigned char *dec = malloc((size_t)W * H * 3);
    t0 = now_ms();
    for (int r = 0; r < 30; r++) {
        struct jpeg_decompress_struct dinfo;
        struct jpeg_error_mgr jerr;
        dinfo.err = std_err(&jerr);
        create_d(&dinfo, JPEG_LIB_VERSION, sizeof(dinfo));
        mem_src(&dinfo, jbuf, jsz);
        read_hdr(&dinfo, TRUE);
        start_d(&dinfo);
        while (dinfo.output_scanline < dinfo.output_height) {
            JSAMPROW row = &dec[dinfo.output_scanline * W * 3];
            read_sl(&dinfo, &row, 1);
        }
        fin_d(&dinfo);
        destroy_d(&dinfo);
    }
    double t_dec = now_ms() - t0;

    printf("jpeg[%s]: enc=%.2fms dec=%.2fms (jsz=%lu)\n", dir, t_enc, t_dec, jsz);
    free(rgb); free(dec); free(jbuf);
    dlclose(h);
    return 0;
}

int main(int argc, char **argv) {
    const char *dir = argc > 1 ? argv[1] : "/system/lib64";
    int rc = 0;
    rc |= bench_jpeg(dir);
    rc |= bench_lz4(dir);
    return rc;
}
EOF

$CC $ORYON_CFLAGS -I"$USERLAND_OUT/obj/jpeg" -I"$SRC/libjpeg-turbo-3.1.1/src" \
  -c "$WORK/bench_w2.c" -o "$WORK/bench_w2.o"
$CC $ORYON_LDFLAGS "$WORK/bench_w2.o" $ORYON_LIBS -o "$WORK/bench_w2"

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
  local B="$WORK/${mode}_${lib}"
  rm -rf "$B"; mkdir -p "$B"

  case "$lib" in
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
    liblz4.so)
      local LZ="$SRC/lz4-1.10.0/lib"
      for f in lz4.c lz4hc.c lz4frame.c xxhash.c; do
        $CC $cf -I"$LZ" -c "$LZ/$f" -o "$B/${f%.c}.o"
      done
      $CC $lf -shared -Wl,-soname,liblz4.so "$B"/*.o $ORYON_LIBS -o "$dst/liblz4.so"
      ;;
  esac
  if [ "$mode" = "use" ]; then
    $STRIP --strip-unneeded "$dst/$lib"
    python3 "$CHECK" "$STOCK/$lib" "$dst/$lib"
  fi
}

LIBS=(libjpeg.so)

echo "=== STAGE 1: BUILD PGO-INSTRUMENTED WAVE 2 LIBS ==="
for lib in "${LIBS[@]}"; do
  echo "  [gen] $lib"
  build_one gen "$lib" ""
done

echo "=== STAGE 1.5: COLLECT REAL SM8750 PGO PROFILES ON DEVICE ==="
adb_run shell "rm -rf /data/local/tmp/ul_w2 && mkdir -p /data/local/tmp/ul_w2"
adb_run push "$WORK/bench_w2" /data/local/tmp/ul_w2/bench_w2 >/dev/null
for lib in "${LIBS[@]}"; do
  adb_run push "$USERLAND_OUT/pgo_libs/$lib" "/data/local/tmp/ul_w2/$lib" >/dev/null
done
adb_run shell "chmod 0755 /data/local/tmp/ul_w2/bench_w2 && LLVM_PROFILE_FILE=/data/local/tmp/ul_w2/w2_%m.profraw /data/local/tmp/ul_w2/bench_w2 /data/local/tmp/ul_w2"
rm -f "$PGO_DIR"/w2_*.profraw "$PGO_DIR/wave2.profdata"
for rf in $(adb_run shell "ls /data/local/tmp/ul_w2/*.profraw" | tr -d '\r'); do
  bn=$(basename "$rf")
  adb_run pull "$rf" "$PGO_DIR/$bn" >/dev/null
done
adb_run shell "rm -rf /data/local/tmp/ul_w2" >/dev/null
$PROFDATA merge -o "$PGO_DIR/wave2.profdata" "$PGO_DIR"/w2_*.profraw
$PROFDATA show "$PGO_DIR/wave2.profdata" | head -n 6

echo "=== STAGE 2: BUILD FINAL ORYON-1 + PGO + FULL-LTO + EXTTSP WAVE 2 LIBS ==="
for lib in "${LIBS[@]}"; do
  echo "  [use] $lib"
  build_one use "$lib" "$PGO_DIR/wave2.profdata"
done

echo "=== STAGE 3: PINNED-CORE ABBA BENCHMARK (C1 cpu6 + C0 cpu2) ==="
adb_run shell "rm -rf /data/local/tmp/ul_w2b && mkdir -p /data/local/tmp/ul_w2b"
adb_run push "$WORK/bench_w2" /data/local/tmp/ul_w2b/bench_w2 >/dev/null
for lib in "${LIBS[@]}"; do
  adb_run push "$OUT/$lib" "/data/local/tmp/ul_w2b/$lib" >/dev/null
done
adb_run shell "
chmod 0755 /data/local/tmp/ul_w2b/bench_w2
echo '=== PINNED PRIME CPU6 (ABBA) ==='
taskset 40 /data/local/tmp/ul_w2b/bench_w2 /system/lib64
taskset 40 /data/local/tmp/ul_w2b/bench_w2 /data/local/tmp/ul_w2b
taskset 40 /data/local/tmp/ul_w2b/bench_w2 /data/local/tmp/ul_w2b
taskset 40 /data/local/tmp/ul_w2b/bench_w2 /system/lib64
echo '=== PINNED PERF CPU2 (ABBA) ==='
taskset 04 /data/local/tmp/ul_w2b/bench_w2 /system/lib64
taskset 04 /data/local/tmp/ul_w2b/bench_w2 /data/local/tmp/ul_w2b
taskset 04 /data/local/tmp/ul_w2b/bench_w2 /data/local/tmp/ul_w2b
taskset 04 /data/local/tmp/ul_w2b/bench_w2 /system/lib64
rm -rf /data/local/tmp/ul_w2b
"
