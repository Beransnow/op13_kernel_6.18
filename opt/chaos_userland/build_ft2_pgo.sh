#!/usr/bin/env bash
# Two-stage LLVM 22 IR-PGO + Full-LTO + ExtTSP + Oryon-1 builder for libft2.so (FreeType 2.14.1).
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
STOCK="$USERLAND_OUT/stock_libs"
PGO_DIR="$USERLAND_OUT/pgo"
CHECK="$DIR/check_abi.py"
PGO_RT="-Wl,-u,__llvm_profile_runtime -l:libclang_rt.profile-aarch64-android.a"
mkdir -p "$OUT" "$PGO_DIR" "$USERLAND_OUT/pgo_libs" "$USERLAND_OUT/obj_ft2"

cd "$SRC"
[ -f freetype-VER-2-14-1.tar.gz ] || curl -fL --retry 3 -o freetype-VER-2-14-1.tar.gz https://github.com/freetype/freetype/archive/refs/tags/VER-2-14-1.tar.gz
[ -d freetype-VER-2-14-1 ] || tar -xf freetype-VER-2-14-1.tar.gz

FT="$SRC/freetype-VER-2-14-1"
sed -i 's/^  static AF_AdjustmentDatabaseEntry  adjustment_database\[\]/  const AF_AdjustmentDatabaseEntry  adjustment_database[]/' "$FT/src/autofit/afadjust.c"
CFG="$USERLAND_OUT/obj_ft2/cfg"
mkdir -p "$CFG"
cat > "$CFG/ftmodule.h" << 'H'
FT_USE_MODULE( FT_Module_Class, autofit_module_class )
FT_USE_MODULE( FT_Driver_ClassRec, tt_driver_class )
FT_USE_MODULE( FT_Driver_ClassRec, t1_driver_class )
FT_USE_MODULE( FT_Driver_ClassRec, cff_driver_class )
FT_USE_MODULE( FT_Driver_ClassRec, t1cid_driver_class )
FT_USE_MODULE( FT_Driver_ClassRec, pfr_driver_class )
FT_USE_MODULE( FT_Driver_ClassRec, t42_driver_class )
FT_USE_MODULE( FT_Driver_ClassRec, winfnt_driver_class )
FT_USE_MODULE( FT_Driver_ClassRec, pcf_driver_class )
FT_USE_MODULE( FT_Driver_ClassRec, bdf_driver_class )
FT_USE_MODULE( FT_Module_Class, psaux_module_class )
FT_USE_MODULE( FT_Module_Class, psnames_module_class )
FT_USE_MODULE( FT_Module_Class, pshinter_module_class )
FT_USE_MODULE( FT_Module_Class, sfnt_module_class )
FT_USE_MODULE( FT_Renderer_Class, ft_smooth_renderer_class )
FT_USE_MODULE( FT_Renderer_Class, ft_raster1_renderer_class )
FT_USE_MODULE( FT_Renderer_Class, ft_sdf_renderer_class )
FT_USE_MODULE( FT_Renderer_Class, ft_bitmap_sdf_renderer_class )
FT_USE_MODULE( FT_Renderer_Class, ft_svg_renderer_class )
H
cp "$FT/include/freetype/config/ftoption.h" "$CFG/ftoption.h"
sed -i 's|/\* #define FT_CONFIG_OPTION_SYSTEM_ZLIB \*/|#define FT_CONFIG_OPTION_SYSTEM_ZLIB|; s|/\* #define FT_CONFIG_OPTION_USE_PNG \*/|#define FT_CONFIG_OPTION_USE_PNG|; s|/\* #define FT_CONFIG_OPTION_SUBPIXEL_RENDERING \*/|#define FT_CONFIG_OPTION_SUBPIXEL_RENDERING|' "$CFG/ftoption.h"

FT_SRCS=(
  src/autofit/autofit.c src/base/ftbase.c src/base/ftbbox.c src/base/ftbdf.c
  src/base/ftbitmap.c src/base/ftcid.c src/base/ftfstype.c src/base/ftgasp.c
  src/base/ftglyph.c src/base/ftgxval.c src/base/ftinit.c src/base/ftmm.c
  src/base/ftotval.c src/base/ftpatent.c src/base/ftpfr.c src/base/ftstroke.c
  src/base/ftsynth.c src/base/ftsystem.c src/base/fttype1.c src/base/ftwinfnt.c
  src/base/ftdebug.c src/bdf/bdf.c src/cache/ftcache.c src/cff/cff.c
  src/cid/type1cid.c src/gzip/ftgzip.c src/lzw/ftlzw.c src/pcf/pcf.c
  src/pfr/pfr.c src/psaux/psaux.c src/pshinter/pshinter.c src/psnames/psnames.c
  src/raster/raster.c src/sdf/sdf.c src/sfnt/sfnt.c src/smooth/smooth.c
  src/svg/svg.c src/truetype/truetype.c src/type1/type1.c src/type42/type42.c
  src/winfonts/winfnt.c
)
PN_INC="$SRC/libpng-1.6.51"
PN_CFG="$USERLAND_OUT/obj/png"

build_ft2() {
  local mode="$1" prof="$2"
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
  local B="$USERLAND_OUT/obj_ft2/$mode"
  rm -rf "$B"; mkdir -p "$B"
  for f in "${FT_SRCS[@]}"; do
    local bn=$(echo "$f" | tr '/' '_')
    $CC $cf -DFT2_BUILD_LIBRARY \
      -DFT_CONFIG_MODULES_H="\"$CFG/ftmodule.h\"" \
      -DFT_CONFIG_OPTIONS_H="\"$CFG/ftoption.h\"" \
      -I"$CFG" -I"$FT/include" -I"$PN_CFG" -I"$PN_INC" \
      -c "$FT/$f" -o "$B/${bn%.c}.o"
  done
  $CC $lf -shared -Wl,-soname,libft2.so "$B"/*.o -L"$STOCK" -lpng -lz $ORYON_LIBS -o "$dst/libft2.so"
  if [ "$mode" = "use" ]; then
    $STRIP --strip-unneeded "$dst/libft2.so"
    python3 "$CHECK" "$STOCK/libft2.so" "$dst/libft2.so"
  fi
}

BENCH="$USERLAND_OUT/obj_ft2/bench_ft2"
cat > "$USERLAND_OUT/obj_ft2/bench_ft2.c" << 'C'
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <dlfcn.h>
#include <ft2build.h>
#include FT_FREETYPE_H

static double now_ms(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}
int main(int argc, char **argv) {
    const char *lib_path = argc > 1 ? argv[1] : "/system/lib64/libft2.so";
    void *h = dlopen(lib_path, RTLD_NOW);
    if (!h) { fprintf(stderr, "dlopen err: %s\n", dlerror()); return 1; }
    FT_Error (*init)(FT_Library*) = dlsym(h, "FT_Init_FreeType");
    FT_Error (*done)(FT_Library) = dlsym(h, "FT_Done_FreeType");
    FT_Error (*new_face)(FT_Library, const char*, FT_Long, FT_Face*) = dlsym(h, "FT_New_Face");
    FT_Error (*done_face)(FT_Face) = dlsym(h, "FT_Done_Face");
    FT_Error (*set_px)(FT_Face, FT_UInt, FT_UInt) = dlsym(h, "FT_Set_Pixel_Sizes");
    FT_UInt (*get_idx)(FT_Face, FT_ULong) = dlsym(h, "FT_Get_Char_Index");
    FT_Error (*load_glyph)(FT_Face, FT_UInt, FT_Int32) = dlsym(h, "FT_Load_Glyph");
    FT_Error (*render_glyph)(FT_GlyphSlot, FT_Render_Mode) = dlsym(h, "FT_Render_Glyph");

    FT_Library lib = NULL; FT_Face face = NULL;
    init(&lib);
    new_face(lib, "/system/fonts/Roboto-Regular.ttf", 0, &face);
    set_px(face, 0, 42);
    /* Warmup */
    for (FT_ULong c = 33; c < 127; c++) {
        FT_UInt gi = get_idx(face, c);
        if (gi && load_glyph(face, gi, FT_LOAD_DEFAULT) == 0) render_glyph(face->glyph, FT_RENDER_MODE_NORMAL);
    }
    double t0 = now_ms();
    unsigned long sum = 0;
    for (int r = 0; r < 120; r++) {
        set_px(face, 0, 28 + (r & 31));
        for (FT_ULong c = 33; c < 127; c++) {
            FT_UInt gi = get_idx(face, c);
            if (gi && load_glyph(face, gi, FT_LOAD_DEFAULT) == 0) {
                render_glyph(face->glyph, FT_RENDER_MODE_NORMAL);
                sum += face->glyph->bitmap.width + face->glyph->bitmap.rows;
            }
        }
    }
    double dt = now_ms() - t0;
    printf("  FT2(%s) 11.2k_glyphs=%.1fms (%.0f glyphs/s) sum=%lu\n", lib_path, dt, (120.0 * 94.0) / (dt / 1000.0), sum);
    done_face(face); done(lib);
    dlclose(h);
    return 0;
}
C
$CC $ORYON_CFLAGS $ORYON_LDFLAGS -I"$FT/include" "$USERLAND_OUT/obj_ft2/bench_ft2.c" $ORYON_LIBS -o "$BENCH"

echo "=== STAGE 1: BUILD PGO-INSTRUMENTED libft2.so (2.14.1) ==="
build_ft2 gen ""

echo "=== STAGE 1.5: COLLECT REAL SM8750 FT2 IR-PGO PROFILE ==="
WIN_TMP=/mnt/d/_ul_ft_pgo
rm -rf "$WIN_TMP"; mkdir -p "$WIN_TMP"
cp "$BENCH" "$USERLAND_OUT/pgo_libs/libft2.so" "$WIN_TMP/"
adb_run shell "rm -rf /data/local/tmp/ul_ft && mkdir -p /data/local/tmp/ul_ft"
adb_run push "D:/_ul_ft_pgo/bench_ft2" /data/local/tmp/ul_ft/bench_ft2 >/dev/null 2>&1
adb_run push "D:/_ul_ft_pgo/libft2.so" /data/local/tmp/ul_ft/libft2.so >/dev/null 2>&1
adb_run shell "chmod 0755 /data/local/tmp/ul_ft/bench_ft2 && LLVM_PROFILE_FILE=/data/local/tmp/ul_ft/ft2_%m.profraw /data/local/tmp/ul_ft/bench_ft2 /data/local/tmp/ul_ft/libft2.so && chmod 0644 /data/local/tmp/ul_ft/*.profraw" 2>&1 | tr -d '\r'
rm -f "$PGO_DIR"/ft2_*.profraw "$PGO_DIR/ft2.profdata"
for rf in $(adb_run shell "ls /data/local/tmp/ul_ft/*.profraw" 2>/dev/null | tr -d '\r'); do
  bn=$(basename "$rf")
  adb_run pull "$rf" "D:/_ul_ft_pgo/$bn" >/dev/null 2>&1
  mv -f "$WIN_TMP/$bn" "$PGO_DIR/$bn"
done
adb_run shell "rm -rf /data/local/tmp/ul_ft" >/dev/null 2>&1
rm -rf "$WIN_TMP"
$PROFDATA merge -o "$PGO_DIR/ft2.profdata" "$PGO_DIR"/ft2_*.profraw

echo "=== STAGE 2: BUILD FINAL ORYON-1 + IR-PGO + FULL-LTO + EXTTSP libft2.so ==="
build_ft2 use "$PGO_DIR/ft2.profdata"

echo "=== STAGE 3: PINNED-CORE ABBA BENCHMARK (Prime cpu6 + Perf cpu2) ==="
WIN_TMP=/mnt/d/_ul_ft_b
rm -rf "$WIN_TMP"; mkdir -p "$WIN_TMP"
cp "$BENCH" "$OUT/libft2.so" "$WIN_TMP/"
adb_run shell "rm -rf /data/local/tmp/ul_ft2 && mkdir -p /data/local/tmp/ul_ft2"
adb_run push "D:/_ul_ft_b/bench_ft2" /data/local/tmp/ul_ft2/bench_ft2 >/dev/null 2>&1
adb_run push "D:/_ul_ft_b/libft2.so" /data/local/tmp/ul_ft2/libft2.so >/dev/null 2>&1
rm -rf "$WIN_TMP"
adb_run shell "
chmod 0755 /data/local/tmp/ul_ft2/bench_ft2
echo '=== FT2 PINNED PRIME CPU6 (0x40, ABBA) ==='
taskset 40 /data/local/tmp/ul_ft2/bench_ft2 /system/lib64/libft2.so
taskset 40 /data/local/tmp/ul_ft2/bench_ft2 /data/local/tmp/ul_ft2/libft2.so
taskset 40 /data/local/tmp/ul_ft2/bench_ft2 /data/local/tmp/ul_ft2/libft2.so
taskset 40 /data/local/tmp/ul_ft2/bench_ft2 /system/lib64/libft2.so
echo '=== FT2 PINNED PERF CPU2 (0x04, ABBA) ==='
taskset 04 /data/local/tmp/ul_ft2/bench_ft2 /system/lib64/libft2.so
taskset 04 /data/local/tmp/ul_ft2/bench_ft2 /data/local/tmp/ul_ft2/libft2.so
taskset 04 /data/local/tmp/ul_ft2/bench_ft2 /data/local/tmp/ul_ft2/libft2.so
taskset 04 /data/local/tmp/ul_ft2/bench_ft2 /system/lib64/libft2.so
rm -rf /data/local/tmp/ul_ft2
" 2>&1 | tr -d '\r'
