#!/usr/bin/env bash
# Download and stage pinned upstream ARM64 AOT compiler (bb-recomp v1.3.0).
# No Bloodborne game files, catalogs, or variants are included.
set -Eeuo pipefail
trap 'printf "AOT compiler staging failed at line %s: %s\n" "$LINENO" "$BASH_COMMAND" >&2' ERR
cd -- "$(dirname -- "$0")/../../.."
root=$PWD
ndk=${GOW3_NDK:-${ANDROID_NDK_HOME:-}}
readelf=
if [[ -n "$ndk" && -x "$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-readelf" ]]; then
    readelf="$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-readelf"
else
    readelf=$(command -v readelf || command -v llvm-readelf)
fi
[[ -n "$readelf" ]] || { echo "readelf or llvm-readelf is required" >&2; exit 2; }

out="$root/out/bionic/aot-compiler"
cache="$root/.local-deps/android/bb-recomp-v1.3.0-aarch64.tar.xz"
url="https://github.com/ducvd89/Bloodborne-android-rebuild-tool/releases/download/v1.3.0/bb-recomp-android-aarch64.tar.xz"
digest="e0598aebe5b148419d06484e2f02aa19a2a2743915cfdd87a45da814f34d0681"

if [[ -x "$out/bin/libbbrecomp.so" && -f "$out/bundle/helpers-aarch64.o" && \
      -f "$out/bundle/libbbcpu-stub.so" && -f "$out/upstream.sha256" ]]; then
    if [[ "$(cat "$out/upstream.sha256")" == "$digest" ]]; then
        echo "Pinned AOT compiler already staged ($out)"
        exit 0
    fi
fi

mkdir -p "$(dirname "$cache")"
if [[ ! -s "$cache" ]] || ! echo "$digest  $cache" | sha256sum -c --status; then
    tmp="$cache.download"
    rm -f "$tmp"
    curl -fL --retry 3 --connect-timeout 25 --max-time 300 "$url" -o "$tmp"
    echo "$digest  $tmp" | sha256sum -c
    mv "$tmp" "$cache"
fi
echo "$digest  $cache" | sha256sum -c

stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT
mkdir -p "$stage/extract" "$stage/payload/bin"
tar -xJf "$cache" -C "$stage/extract" --no-same-owner --no-same-permissions
binary=$(find "$stage/extract" -type f -name libbbrecomp.so -print -quit)
bundle=$(find "$stage/extract" -type d -name bundle -print -quit)
[[ -n "$binary" && -s "$binary" ]] || { echo "Missing libbbrecomp.so in archive" >&2; exit 1; }
[[ -n "$bundle" && -s "$bundle/helpers-aarch64.o" && -s "$bundle/libbbcpu-stub.so" ]] || {
    echo "Missing LLVM linker bundle files in archive" >&2
    exit 1
}

cp "$binary" "$stage/payload/bin/libbbrecomp.so"
chmod 755 "$stage/payload/bin/libbbrecomp.so"
cp -a "$bundle" "$stage/payload/bundle"
upstream_licenses=$(find "$stage/extract" -type d -name licenses -print -quit)
if [[ -n "$upstream_licenses" ]]; then
    cp -a "$upstream_licenses" "$stage/payload/licenses"
fi

"$readelf" -h "$stage/payload/bin/libbbrecomp.so" | grep -Eq 'Machine:.*AArch64'
"$readelf" -l "$stage/payload/bin/libbbrecomp.so" | grep -F '/system/bin/linker64'
printf '%s\n' "$digest" > "$stage/payload/upstream.sha256"

rm -rf "$out"
mkdir -p "$(dirname "$out")"
mv "$stage/payload" "$out"
echo "Staged verified AArch64 AOT compiler (sha256=$digest): $out"
