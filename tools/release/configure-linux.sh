#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
set -euo pipefail

if (( $# != 6 )); then
    echo "Usage: $0 SOURCE BUILD json|native LUA_ABI core|media TESTS_ON|TESTS_OFF" >&2
    exit 2
fi
src=$(realpath "$1")
build=$(realpath -m "$2") backend=$3 abi=$4 profile=$5 tests=$6
case "$backend" in json|native) ;; *) exit 2;; esac
case "$tests" in TESTS_ON|TESTS_OFF) ;; *) exit 2;; esac

args=()
prefix_maps="-ffile-prefix-map=$src=tdlua -ffile-prefix-map=$build=tdlua-build"
case "$profile" in
    core) args+=(-DTDLUA_MEDIA=OFF);;
    media)
        : "${TDLUA_TGCALLS_SOURCE_DIR:?Set the pinned tgcalls checkout}"
        : "${TDLUA_TG_OWT_SOURCE_DIR:?Set the pinned tg_owt checkout}"
        : "${TDLUA_FFMPEG_ROOT:?Set the static FFmpeg SDK from build-ffmpeg.sh}"
        : "${TDLUA_TG_OWT_CMAKE_DIR:?Set the pinned tg_owt CMake package directory}"
        args+=(-DTDLUA_MEDIA=ON "-DTDLUA_TGCALLS_SOURCE_DIR=$TDLUA_TGCALLS_SOURCE_DIR"
               "-DTDLUA_TG_OWT_SOURCE_DIR=$TDLUA_TG_OWT_SOURCE_DIR"
               "-DTDLUA_FFMPEG_ROOT=$TDLUA_FFMPEG_ROOT" "-Dtg_owt_DIR=$TDLUA_TG_OWT_CMAKE_DIR")
        prefix_maps+=" -ffile-prefix-map=$TDLUA_TGCALLS_SOURCE_DIR=tgcalls -ffile-prefix-map=$TDLUA_TG_OWT_SOURCE_DIR=tg_owt -ffile-prefix-map=$TDLUA_FFMPEG_ROOT=ffmpeg-sdk";;
    *) exit 2;;
esac
if [[ -n ${TDLUA_TD_CMAKE_DIR:-} ]]; then
    args+=(-DTDLUA_BUNDLED_TDLIB=OFF "-DTd_DIR=$TDLUA_TD_CMAKE_DIR")
    if [[ $backend == native ]]; then
        : "${TDLUA_TDLIB_CODEGEN_BUILD_DIR:?Set the pinned host codegen tools build}"
        args+=("-DTDLUA_TDLIB_CODEGEN_BUILD_DIR=$TDLUA_TDLIB_CODEGEN_BUILD_DIR")
    fi
else
    args+=(-DTDLUA_BUNDLED_TDLIB=ON)
fi
if [[ -n ${TDLUA_LUA_INCLUDE:-} ]]; then args+=("-DLUA_INCLUDE_DIR=$TDLUA_LUA_INCLUDE"); fi
if [[ -n ${TDLUA_LUA_LIBRARY:-} ]]; then args+=("-DLUA_LIBRARY=$TDLUA_LUA_LIBRARY"); fi

cmake -S "$src" -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
    "-DCMAKE_C_FLAGS_RELEASE=${TDLUA_RELEASE_C_FLAGS:--O2 -DNDEBUG} $prefix_maps" \
    "-DCMAKE_CXX_FLAGS_RELEASE=${TDLUA_RELEASE_CXX_FLAGS:--O2 -DNDEBUG} $prefix_maps" \
    -DTDLUA_LINUX_RELEASE=ON "-DTDLUA_BACKEND=$backend" "-DTDLUA_LUA_VERSION=$abi" \
    "-DTDLUA_BUILD_TESTS=${tests#TESTS_}" "${args[@]}"
