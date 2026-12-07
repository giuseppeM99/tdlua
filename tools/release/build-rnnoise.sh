#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
set -euo pipefail

if (( $# != 3 )); then
    echo "Usage: $0 RNNOISE_SOURCE MODEL_ARCHIVE INSTALL_PREFIX" >&2
    exit 2
fi
source_dir=$(realpath "$1")
model=$(realpath "$2")
prefix=$(realpath -m "$3")
[[ $(git -C "$source_dir" rev-parse HEAD) == 904a876dce1f9ab8860c0a5000ed151f9f6eef58 ]]
[[ -z $(git -C "$source_dir" status --porcelain --untracked-files=no) ]]
echo "4ac81c5c0884ec4bd5907026aaae16209b7b76cd9d7f71af582094a2f98f4b43  $model" | sha256sum -c
cd "$source_dir"
tar -xf "$model"
autoreconf -isf
./configure "--prefix=$prefix" --disable-shared --enable-static --with-pic
make -j"${TDLUA_BUILD_JOBS:-2}"
make install
