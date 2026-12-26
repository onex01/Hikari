#!/bin/sh
set -eu
: "${PSPDEV:?Set PSPDEV to the PSP toolchain directory}"
export PATH="$PSPDEV/bin:$PATH"
cd "$(dirname "$0")/.."
mkdir -p build/ffmpeg
cd build/ffmpeg
archive=ffmpeg-6.1.2.tar.xz
if [ ! -f "$archive" ]; then
    curl -fsSL "https://ffmpeg.org/releases/$archive" -o "$archive.tmp"
    mv "$archive.tmp" "$archive"
fi
echo "3b624649725ecdc565c903ca6643d41f33bd49239922e45c9b1442c63dca4e38  $archive" | sha256sum -c -
if [ ! -f ffmpeg-6.1.2/config.h ] || [ ! -f ffmpeg-6.1.2/ffbuild/hikari-configured ] ||
   [ ../../tools/build-ffmpeg.sh -nt ffmpeg-6.1.2/ffbuild/hikari-configured ]; then
    if [ ! -d ffmpeg-6.1.2 ]; then tar -xf "$archive"; fi
    cd ffmpeg-6.1.2
    ./configure --enable-cross-compile --cross-prefix=psp- --arch=mips --cpu=generic \
        --target-os=none --disable-everything --disable-programs --disable-doc \
        --disable-avdevice --enable-demuxer=mov --disable-swscale --disable-swresample \
        --disable-avfilter --disable-network --disable-pthreads --disable-w32threads \
        --disable-os2threads --disable-asm --disable-inline-asm --disable-debug \
        --enable-decoder=h264 --disable-hwaccels --disable-iconv --disable-zlib \
        --disable-bzlib --disable-lzma --disable-sdl2 --disable-xlib --enable-small \
        --extra-cflags="-G0 -D_DEFAULT_SOURCE -DPSP -I$(psp-config --pspsdk-path)/include -Wno-error=incompatible-pointer-types" \
        --optflags=-O2
    make clean
    touch ffbuild/hikari-configured
else
    cd ffmpeg-6.1.2
fi
make -j"${JOBS:-8}" libavformat/libavformat.a libavcodec/libavcodec.a libavutil/libavutil.a
