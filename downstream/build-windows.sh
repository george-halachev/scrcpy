#!/usr/bin/env bash
# Downstream build for Windows, run from an MSYS2 UCRT64 shell:
#   OFFICIAL=<official release dir> downstream/build-windows.sh <output dir>
# Needs JAVA_HOME and ANDROID_HOME (server) and the MSYS2 packages
#   mingw-w64-ucrt-x86_64-{gcc,meson,ninja,pkgconf,sdl3,ffmpeg,libusb}
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
OUT="${1:?usage: $0 <output dir>}"

# Server (the phone side)
cmd //c "$(cygpath -w "$PWD/gradlew.bat")" -p server assembleRelease --console=plain
SERVER=server/build/outputs/apk/release/server-release-unsigned.apk

# Client (the PC side)
if [[ ! -d build-win ]]; then
    meson setup build-win --buildtype=release --strip -Db_lto=true -Dportable=true \
        -Dcompile_server=false -Dprebuilt_server="$SERVER"
fi
ninja -C build-win

mkdir -p "$OUT"
cp build-win/app/scrcpy.exe "$OUT/"
cp "$SERVER" "$OUT/scrcpy-server"
cp app/data/scrcpy.png "$OUT/scrcpy.png"
cp app/data/disconnected.png "$OUT/disconnected.png"
# Runtime DLLs: the official release's (same major versions, ~17 MB) instead of
# MSYS2's FFmpeg, which pulls in ~140 MB of codec libraries scrcpy does not use
OFFICIAL="${OFFICIAL:-}"
if [[ -n "$OFFICIAL" ]]; then
    for dll in avcodec-*.dll avformat-*.dll avutil-*.dll swresample-*.dll SDL3.dll libusb-1.0.dll; do
        cp "$OFFICIAL"/$dll "$OUT/"
    done
else
    ldd build-win/app/scrcpy.exe | awk '$3 ~ /^\/ucrt64\// {print $3}' | sort -u | while read -r dll; do
        cp -u "$dll" "$OUT/"
    done
fi
echo "Built into $OUT"
