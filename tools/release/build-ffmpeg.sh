#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
set -euo pipefail

if (( $# != 2 )); then
    echo "Usage: $0 SOURCE_ARCHIVE WORK_DIRECTORY" >&2
    exit 2
fi
archive=$(realpath "$1")
mkdir -p "$2"
root=$(realpath "$2")
echo "1a4d394ae63d190a526cd052eb4415c156b5c5e2df37efab41a7de0b8fde2433  $archive" | sha256sum -c
mkdir "$root/ffmpeg-source"
tar -xf "$archive" -C "$root/ffmpeg-source" --strip-components=1
cd "$root/ffmpeg-source"
./configure --prefix=/usr --enable-pic --enable-static --disable-shared \
    --disable-gpl --disable-nonfree --disable-version3 --disable-programs --disable-doc \
    --disable-network --disable-autodetect --disable-everything --disable-avdevice --disable-avfilter \
    --enable-demuxer=mov,ogg,matroska,mpegts --enable-decoder=h264,hevc,vp8,vp9,av1,aac,opus,pcm_s16le \
    --enable-parser=h264,hevc,vp8,vp9,av1,aac,opus
make -j"${TDLUA_BUILD_JOBS:-2}"
make DESTDIR="$root/ffmpeg-stage" install
mv "$root/ffmpeg-stage/usr" "$root/ffmpeg-lgpl"
install -Dm644 COPYING.LGPLv2.1 COPYING.GPLv2 COPYING.LGPLv3 COPYING.GPLv3 -t "$root/ffmpeg-lgpl/share/licenses/ffmpeg"

# Keep pkg-config metadata relocatable with the SDK rather than /usr.
for pc in "$root"/ffmpeg-lgpl/lib/pkgconfig/*.pc; do
    sed -i 's|^prefix=/usr|prefix=${pcfiledir}/../..|; s|^libdir=/usr/lib|libdir=${prefix}/lib|; s|^includedir=/usr/include|includedir=${prefix}/include|' "$pc"
done
