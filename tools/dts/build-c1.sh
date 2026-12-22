#!/bin/bash
# Standalone converter update for the installed webOS 1.2.1 host only.
# That host passes a Reader with char url[4096] first as the read context.
# Regular builds already prefetch in hproxy and must use build-ffmpeg.sh.
set -eu
cd "$(dirname "$0")/../.."
W=${ORIGIN_BUILD:-$HOME/origin-build}
TC=$W/ffmpeg/tc-webos
P=$W/ffmpeg/prefix-webos-prev
SDK=$W/sdk/arm-webos-linux-gnueabi_sdk-buildroot/arm-webos-linux-gnueabi/sysroot
B=build/c1
mkdir -p "$B"
export ZIG_GLOBAL_CACHE_DIR="$PWD/build/zig-cache"
cat > "$B/ranges.c" <<'SRC'
#include "core/net.c"
static pthread_once_t init = PTHREAD_ONCE_INIT;
static int ok;
static void init_ranges(void) {
  snprintf(caPath, sizeof caPath, "/media/developer/apps/usr/palm/applications/tv.stremioorigin.app/assets/cacert.pem");
  ok = resolve();
  if (ok) share_start();
}
int ranges_ready(void) { pthread_once(&init, init_ranges); return ok; }
SRC
"$TC/cc" -std=c11 -O2 -fPIC -shared -fvisibility=hidden -D_GNU_SOURCE -DSBD_PREVIEW -DSBD_SUBS -DSBD_C1_121 -DSB_WEBOS -D_FILE_OFFSET_BITS=64 \
  -ffunction-sections -fdata-sections -I"$P/include" -Isrc -Ithird_party/cjson -idirafter "$SDK/usr/include" \
  tools/dts/sbdts.c "$B/ranges.c" "$P"/lib/{libavformat,libavcodec,libswresample,libavutil}.a \
  "$W/dovi/target/armv7-unknown-linux-gnueabi/release/libsbdovi.a" "$SDK/usr/lib/libz.so" "$SDK/lib/libgcc_s.so.1" "$SDK/usr/lib/libSDL2.so" \
  -Wl,--no-undefined -Wl,--gc-sections -Wl,-T,tools/webos-relocs.ld -Wl,--version-script="$TC/exports.map" -Wl,--strip-all -Wl,-soname,libsbdts.so -ldl -lpthread -lm -o "$B/libsbdts.so"
python3 tools/relocs-check.py "$B/libsbdts.so"
shasum -a 256 "$B/libsbdts.so"
