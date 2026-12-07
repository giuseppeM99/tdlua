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

# Debian 12 x86_64 is the release baseline. A binary may request older ABI
# symbols, but it must not require symbols introduced after this baseline.
versions=$(readelf --version-info "$module")
for spec in GLIBC:2.36 GLIBCXX:3.4.30 CXXABI:1.3.13; do
    family=${spec%%:*}
    ceiling=${spec#*:}
    highest=$(printf '%s\n' "$versions" | grep -oE "${family}_[0-9]+(\.[0-9]+)+" | sed "s/^${family}_//" | sort -Vu | tail -1 || true)
    if [[ -n $highest && $(printf '%s\n%s\n' "$ceiling" "$highest" | sort -V | tail -1) != "$ceiling" ]]; then
        echo "${family} requirement ${highest} exceeds ${ceiling}" >&2
        exit 1
    fi
done
allowed='^(linux-vdso\.so\.1|ld-linux-x86-64\.so\.2|lib(c|m|dl|rt|pthread|resolv|util)\.so\.6|libgcc_s\.so\.1|libstdc\+\+\.so\.6|lib(lua5\.[1-4]|luajit-5\.1)\.so\.[02]|lib(ssl|crypto)\.so\.3|lib(nss3|nssutil3|nspr4|plc4|plds4)\.so|libz\.so\.1|libopus\.so\.0|libopenh264\.so\.7|libsrtp2\.so\.1|librnnoise\.so\.0|lib(glib-2\.0|gobject-2\.0|gio-2\.0)\.so\.0|libpcre2-8\.so\.0|libffi\.so\.8|libmount\.so\.1|libblkid\.so\.1|libselinux\.so\.1|libjpeg\.so\.62|lib(X11|Xext|Xfixes|Xrender|Xrandr|Xcomposite|Xdamage|Xtst)\.so\.[0-9]+|libxcb\.so\.1|libXau\.so\.6|libXdmcp\.so\.6|libbsd\.so\.0|libmd\.so\.0|liblzma\.so\.5|libzstd\.so\.1|liblz4\.so\.1|libsystemd\.so\.0|libgcrypt\.so\.20|libgpg-error\.so\.0|libcap\.so\.2)$'
while IFS= read -r library; do
    if [[ ! $library =~ $allowed ]]; then
        echo "Runtime SONAME outside Debian 12 contract: $library" >&2
        exit 1
    fi
done < <(printf '%s\n' "$dependencies" | awk '/=>/ {print $1}')
if strings -a "$module" | grep -Eq '/(home|workspace|work|tmp)/[^[:space:]]+'; then
    echo "Workspace-specific path embedded in module" >&2
    exit 1
fi
