#!/usr/bin/env bash
# Build the LGPL guest codec from BCD's pinned FFmpeg sources.
set -euo pipefail
root="$(pwd)"
out="${1:?output directory required}"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
(cd build/ffmpeg/src && sha256sum -c SHA256SUMS)
tar xf build/ffmpeg/src/ffmpeg-7.1.5.tar.xz -C "$work"
cd "$work/ffmpeg-7.1.5"
./configure --prefix="$work/install" --target-os=mingw32 --arch=x86_64 \
    --cross-prefix=x86_64-w64-mingw32- --enable-cross-compile --disable-autodetect \
    --disable-everything --disable-programs --disable-doc --disable-network --disable-debug \
    --disable-avformat --disable-avfilter --disable-avdevice --disable-swscale --disable-postproc \
    --disable-asm --disable-w32threads --disable-pthreads --disable-gpl --disable-nonfree \
    --enable-swresample --enable-decoder=aac --enable-shared --disable-static --build-suffix=-bcdaac
make -j"$(nproc)" >/dev/null
make install >/dev/null
mkdir -p "$out"
cp "$work"/install/bin/*-bcdaac-*.dll "$out/"
cp COPYING.LGPLv2.1 "$out/FFmpeg-LGPL-2.1.txt"
x86_64-w64-mingw32-g++-posix -std=c++17 -Os -shared -static -s \
    -I"$work/install/include" "$root/build/mk11-aac/decoder.cpp" \
    "$work"/install/lib/lib{avcodec,avutil,swresample}-bcdaac.dll.a \
    -lmfplat -lmfuuid -lole32 -luuid -Wl,--no-insert-timestamp -o "$out/msauddecmft.dll"
for dll in "$out"/*.dll; do x86_64-w64-mingw32-objdump -p "$dll" | grep 'DLL Name:'; done
