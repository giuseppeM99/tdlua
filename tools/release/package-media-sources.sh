#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
set -euo pipefail
if (( $# != 7 )); then
    echo "Usage: $0 TG_OWT TGCALLS RNNOISE RNNOISE_MODEL FFMPEG_ARCHIVE VPX_SOURCE_DIR OUTPUT.tar.gz" >&2
    exit 2
fi
owt=$(realpath "$1"); tgcalls=$(realpath "$2"); rnnoise=$(realpath "$3")
model=$(realpath "$4"); ffmpeg=$(realpath "$5"); vpx=$(realpath "$6"); out=$(realpath -m "$7")
[[ $(git -C "$owt" rev-parse HEAD) == a9d098a8f126dff818889d56f4241d7d2aaac9c1 ]]
[[ $(git -C "$tgcalls" rev-parse HEAD) == f0bffbb7ba91a4b95136f9bd9354d3eae9226b7a ]]
[[ $(git -C "$rnnoise" rev-parse HEAD) == 904a876dce1f9ab8860c0a5000ed151f9f6eef58 ]]
for source in "$owt" "$tgcalls" "$rnnoise"; do
    [[ -z $(git -C "$source" status --porcelain --untracked-files=no) ]] || {
        echo "Tracked dependency sources have local changes: $source" >&2; exit 1;
    }
done
echo "4ac81c5c0884ec4bd5907026aaae16209b7b76cd9d7f71af582094a2f98f4b43  $model" | sha256sum -c
echo "1a4d394ae63d190a526cd052eb4415c156b5c5e2df37efab41a7de0b8fde2433  $ffmpeg" | sha256sum -c
(
    cd "$vpx"
    sha256sum -c <<'CHECKSUMS'
35cfacecb71f4c4ddfbb29b53b68fb7e82f1e86e28b67327c72683715c5e22f4  libvpx_1.12.0-1+deb12u5.debian.tar.xz
97b094daf6095e91b43328473e03354fbd4eece0ef697398a8290bf1017657f7  libvpx_1.12.0-1+deb12u5.dsc
f1acc15d0fd0cb431f4bf6eac32d5e932e40ea1186fe78e074254d6d003957bb  libvpx_1.12.0.orig.tar.gz
CHECKSUMS
)
root=$(mktemp -d)
trap 'rm -rf -- "$root"' EXIT
for name in tg_owt tgcalls rnnoise; do mkdir "$root/$name"; done
git -C "$owt" archive HEAD | tar -xf - -C "$root/tg_owt"
git -C "$tgcalls" archive HEAD | tar -xf - -C "$root/tgcalls"
git -C "$rnnoise" archive HEAD | tar -xf - -C "$root/rnnoise"
submodules=$(git -C "$owt" submodule status --recursive)
while read -r revision path _; do
    [[ $revision =~ ^[0-9a-f]{40}$ && $path != /* && $path != *..* ]] || {
        echo "Uninitialized or mismatched tg_owt submodule: $path" >&2; exit 1;
    }
    mkdir -p "$root/tg_owt/$path"
    git -C "$owt/$path" archive "$revision" | tar -xf - -C "$root/tg_owt/$path"
done <<< "$submodules"
cp "$model" "$root/rnnoise-model.tar.gz"
cp "$ffmpeg" "$root/ffmpeg-9.1.tar.xz"
mkdir "$root/libvpx-debian"
cp "$vpx/libvpx_1.12.0-1+deb12u5.debian.tar.xz" "$vpx/libvpx_1.12.0-1+deb12u5.dsc" \
   "$vpx/libvpx_1.12.0.orig.tar.gz" "$root/libvpx-debian/"
(
    cd "$root"
    find . -type f ! -name SHA256SUMS -print0 | LC_ALL=C sort -z | xargs -0 sha256sum > SHA256SUMS
    tar --sort=name --mtime="@${SOURCE_DATE_EPOCH:-0}" --owner=0 --group=0 --numeric-owner -cf - .
) | gzip -n > "$out"
