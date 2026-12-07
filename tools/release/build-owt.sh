#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
set -euo pipefail
if (( $# != 4 )); then
    echo "Usage: $0 TG_OWT_SOURCE FFMPEG_SDK BUILD_DIRECTORY INSTALL_PREFIX" >&2
    exit 2
fi
source_dir=$(realpath "$1")
ffmpeg=$(realpath "$2")
build_dir=$(realpath -m "$3")
install_dir=$(realpath -m "$4")
revision=$(git -C "$source_dir" rev-parse HEAD)
[[ $revision == a9d098a8f126dff818889d56f4241d7d2aaac9c1 ]]
[[ -z $(git -C "$source_dir" status --porcelain --untracked-files=no) ]]
export PKG_CONFIG_PATH="$ffmpeg/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
cmake -S "$source_dir" -B "$build_dir" -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON -DCMAKE_DISABLE_FIND_PACKAGE_absl=ON -DTG_OWT_BUILD_AUDIO_BACKENDS=OFF \
    "-DCMAKE_C_FLAGS_RELEASE=-O2 -DNDEBUG -ffile-prefix-map=$source_dir=tg_owt -ffile-prefix-map=$build_dir=tg_owt-build -ffile-prefix-map=$ffmpeg=ffmpeg-sdk" \
    "-DCMAKE_CXX_FLAGS_RELEASE=-O2 -DNDEBUG -ffile-prefix-map=$source_dir=tg_owt -ffile-prefix-map=$build_dir=tg_owt-build -ffile-prefix-map=$ffmpeg=ffmpeg-sdk" \
    -DTG_OWT_DLOPEN_PIPEWIRE=ON "-DCMAKE_INSTALL_PREFIX=$install_dir"
cmake --build "$build_dir" -j"${TDLUA_BUILD_JOBS:-2}"
cmake --install "$build_dir"
