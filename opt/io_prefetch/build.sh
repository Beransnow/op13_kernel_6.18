#!/usr/bin/env bash
set -euo pipefail
DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
BUILD_OUT=${BUILD_OUT:-/home/lily/k618/chaos_build}
TARGET="aarch64-unknown-linux-musl"

mkdir -p "$BUILD_OUT"
cd "$DIR"
cargo build --release --target "$TARGET"
cp -f "target/$TARGET/release/io_prefetch" "$BUILD_OUT/io_prefetch"
chmod 755 "$BUILD_OUT/io_prefetch"
file "$BUILD_OUT/io_prefetch"
ls -lh "$BUILD_OUT/io_prefetch"
sha256sum "$BUILD_OUT/io_prefetch"
