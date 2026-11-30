#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Fetches the sources pinned in deps.lock, checks them, applies patches/<name>/*.patch and builds the static libraries
# wup-ps5 links into out/<target>/deps. target: ps5 (the payload, with the ps5-payload-sdk) or host (the Linux
# simulator). Runs inside the build image (scripts/build.sh); a stamp per library skips what is already built.
set -euo pipefail
target=${1:?usage: deps.sh ps5|host}
root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
sdk=${PS5_PAYLOAD_SDK:-/opt/ps5-payload-sdk}
dl="$root/.cache/dl"; srcroot="$root/.cache/src"; work="$root/.cache/work-$target"
prefix="$root/out/$target/deps"
jobs=$(nproc)
mkdir -p "$dl" "$srcroot" "$work" "$prefix/include" "$prefix/lib" "$prefix/licenses"

declare -A src
while read -r name file sha url; do
    [[ -z "$name" || "$name" == \#* ]] && continue
    [[ -f "$dl/$file" ]] || curl -fsSL --retry 2 -o "$dl/$file" "$url"
    echo "$sha  $dl/$file" | sha256sum -c --quiet -
    dir="$srcroot/$name"
    patches=("$root/patches/$name"/*.patch); [[ -e "${patches[0]}" ]] || patches=()
    want="$sha $(cat "${patches[@]}" /dev/null | sha256sum | cut -d' ' -f1)"
    if [[ "$(cat "$dir/.stamp" 2>/dev/null)" != "$want" ]]; then
        rm -rf "$dir"; mkdir -p "$dir"
        tar -xf "$dl/$file" -C "$dir" --strip-components=1
        for p in "${patches[@]}"; do echo "deps: $(basename "$p") -> $name"; patch -d "$dir" -p1 --forward --quiet < "$p"; done
        echo "$want" > "$dir/.stamp"
        rm -f "$prefix"/.stamp-*"$name"
    fi
    src[$name]=$dir
done < "$root/deps.lock"

if [[ $target == ps5 ]]; then
    cc="$sdk/bin/prospero-clang"; ar="$sdk/bin/prospero-ar"; ranlib="$sdk/bin/prospero-ranlib"
    nm="$sdk/bin/prospero-nm"; strip="$sdk/bin/prospero-strip"
    # the SDK's libc carries libm and libpthread: empty archives of those names satisfy configure scripts that ask
    stub="$work/stub-libs"; mkdir -p "$stub"
    for l in m pthread; do [[ -f "$stub/lib$l.a" ]] || "$ar" rc "$stub/lib$l.a"; done
    ldextra="-L$stub"
else
    cc=clang-18; ar=llvm-ar-18; ranlib=llvm-ranlib-18; nm=llvm-nm-18; strip=llvm-strip-18
    ldextra=""
fi
asm=${WUP_ASM:-1}   # 0: plain C builds of x264 and FFmpeg (slower; for a toolchain that refuses the assembly)

stamp() { local s="$prefix/.stamp-$1"; [[ "$(cat "$s" 2>/dev/null)" == "$2" ]]; }

# x264 with the Wii U GamePad decoder's patch (b_drh_mode: no slice headers, no planar prediction). Single-threaded:
# wup-ps5 encodes one 854x480 frame per refresh with threads=1, and the payload SDK's pthread detection is spared.
want="x264 $asm $(sha256sum "$root/scripts/deps.sh" | cut -c1-16)"
if ! stamp x264 "$want"; then
    echo "deps: building x264 for $target"
    b="$work/x264"; rm -rf "$b"; cp -a "${src[x264]}" "$b"; cd "$b"
    hostopt=(); [[ $target == ps5 ]] && hostopt=(--host=x86_64-unknown-freebsd)
    asmopt=(); [[ $asm == 1 ]] || asmopt=(--disable-asm)
    CC="$cc" AR="$ar" RANLIB="$ranlib" STRIP="$strip" AS=nasm LDFLAGS="$ldextra" ./configure --prefix="$prefix" "${hostopt[@]}" \
        --enable-static --enable-pic --disable-cli --disable-opencl --disable-thread --disable-lavf --disable-swscale \
        --disable-ffms --disable-gpac --disable-lsmash --disable-avs --bit-depth=8 --chroma-format=420 "${asmopt[@]}" \
        --extra-cflags="-O2 -w" > "$work/x264-configure.log" || { tail -30 config.log; exit 1; }
    make -j"$jobs" >/dev/null && make install-lib-static >/dev/null
    cp COPYING "$prefix/licenses/x264.txt"
    cd "$root"; echo "$want" > "$prefix/.stamp-x264"
fi

# FFmpeg: only the H.264 decoder (the console's encoder output) and libswscale (to 854x480 I420).
want="ffmpeg $asm $(sha256sum "$root/scripts/deps.sh" | cut -c1-16)"
if ! stamp ffmpeg "$want"; then
    echo "deps: building FFmpeg for $target"
    b="$work/ffmpeg"; rm -rf "$b"; mkdir -p "$b"; cd "$b"
    cross=(); [[ $target == ps5 ]] && cross=(--enable-cross-compile --target-os=freebsd --arch=x86_64 --host-cc=clang-18)
    asmopt=(); [[ $asm == 1 ]] || asmopt=(--disable-x86asm)
    "${src[ffmpeg]}/configure" --prefix="$prefix" "${cross[@]}" --cc="$cc" --ar="$ar" --ranlib="$ranlib" --nm="$nm" \
        --strip="$strip" --pkg-config=false --extra-cflags='-O2 -w' --extra-ldflags="$ldextra" "${asmopt[@]}" \
        --disable-everything --disable-autodetect --disable-programs --disable-doc --disable-network \
        --disable-debug --disable-shared --enable-static --enable-pic \
        --disable-avformat --disable-avfilter --disable-avdevice --disable-swresample \
        --enable-avcodec --enable-avutil --enable-swscale --enable-decoder=h264 --enable-parser=h264 \
        > "$work/ffmpeg-configure.log" || { tail -30 ffbuild/config.log; exit 1; }
    make -j"$jobs" >/dev/null && make install >/dev/null
    cp "${src[ffmpeg]}/COPYING.LGPLv2.1" "$prefix/licenses/ffmpeg.txt"
    cd "$root"; echo "$want" > "$prefix/.stamp-ffmpeg"
fi
echo "deps: $target ready in $prefix"
