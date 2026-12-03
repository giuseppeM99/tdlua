#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
set -euo pipefail
export LC_ALL=C
module=$(realpath "$1")
test -f "$module"
readelf -h "$module"
dynamic=$(readelf -d "$module")
printf '%s\n' "$dynamic"
if grep -Eq '\((RUNPATH|RPATH)\)|Shared library: \[([^]]*/|lib(tdjson|avcodec|avformat|avutil|swresample|swscale)\.so)' <<< "$dynamic"; then
    echo "Unexpected ELF path, external TDLib or external libav" >&2
    exit 1
fi
if ! grep -Eq '\(FLAGS_1\).*NODELETE' <<< "$dynamic"; then
    echo "Missing ELF module residency flag" >&2
    exit 1
fi
symbols=$(nm -D --defined-only --format=posix "$module" | awk '{print $1}')
printf '%s\n' "$symbols"
grep -Fxq luaopen_tdlua <<< "$symbols"
grep -Fxq tdlua_readiness_abi_version <<< "$symbols"
if grep -Eqv '^(luaopen_tdlua|tdlua_readiness_[a-z_]+)$' <<< "$symbols"; then
    echo "Unexpected public symbol" >&2
    exit 1
fi
dependencies=$(env -i PATH=/usr/bin:/bin LC_ALL=C ldd "$module")
printf '%s\n' "$dependencies"
if grep -Eq 'not found|=> (/home/|/tmp/)|lib(tdjson|avcodec|avformat|avutil|swresample|swscale)\.so' <<< "$dependencies"; then
    echo "Unresolved or development dependency" >&2
    exit 1
fi
