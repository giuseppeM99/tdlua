#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
set -euo pipefail

if (( $# != 4 )); then
    echo "Usage: $0 BUILD RELEASE_NOTES RELEASE_INVENTORY OUTPUT.tar.gz" >&2
    exit 2
fi
root=$(mktemp -d)
trap 'rm -rf -- "$root"' EXIT
build=$(realpath "$1")
out=$(realpath -m "$4")
cmake --install "$build" --prefix "$root" --strip
mapfile -t modules < <(find "$root" -name tdlua.so -type f)
if (( ${#modules[@]} != 1 )); then
    echo "Expected exactly one installed module" >&2
    exit 1
fi
script_dir=$(realpath "$(dirname "$0")")
cmake_cache="$build/CMakeCache.txt"
grep -Fxq 'TDLUA_LINUX_RELEASE:BOOL=ON' "$cmake_cache"
grep -Fxq 'TDLUA_BUILD_TESTS:BOOL=OFF' "$cmake_cache"
"$script_dir/verify-linux-elf.sh" "${modules[0]}"
mkdir -p "$root/share/doc/tdlua"
install -m644 "$2" "$root/share/doc/tdlua/RELEASE-NOTES.md"
install -m644 "$3" "$root/share/doc/tdlua/INVENTORY.md"
install -m644 "$script_dir/../../MEDIA.md" "$script_dir/../../BUILD-LINUX.md" "$root/share/doc/tdlua/"
if grep -Fxq "TDLUA_MEDIA:BOOL=ON" "$cmake_cache"; then
    vpx=$(sed -n 's/^TDLUA_VPX_STATIC_LIBRARY:FILEPATH=//p' "$cmake_cache")
    [[ -n $vpx ]] || { echo "Missing static libvpx build input" >&2; exit 1; }
    echo "eba7ba7a8ca3d51ca85e6170f06a6cf25ed8bde79b8937c4959b642057cedb84  $vpx" | sha256sum -c
    install -m644 "$script_dir/../../NOTICE-MEDIA.md" "$root/share/doc/tdlua/"
fi
(
    cd "$root"
    LC_ALL=C find . -type f ! -name SHA256SUMS -print0 | LC_ALL=C sort -z | xargs -0 sha256sum > SHA256SUMS
    tar --sort=name --mtime="@${SOURCE_DATE_EPOCH:-0}" --owner=0 --group=0 --numeric-owner -cf - .
) | gzip -n > "$out"
