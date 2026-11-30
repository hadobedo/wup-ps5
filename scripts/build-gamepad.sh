#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Builds the GamePad app (gamepad/) with wup-homebrew's libwup -> out/gamepad/ps5.wup. Runs on the host (not in the
# Docker image): needs LLVM (clang, ld.lld), Python 3 with Pillow, git. wup-homebrew is fetched at a pinned commit;
# WUP_HOMEBREW=path uses a checkout of your own instead.
set -euo pipefail
root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
commit=ee559b5a78f6d827ac67317445845e40c39dcb09
wh=${WUP_HOMEBREW:-$root/.cache/wup-homebrew}
if [[ -z "${WUP_HOMEBREW:-}" ]]; then
    if [[ ! -d "$wh/.git" ]]; then git clone -q https://github.com/ravensclawx/wup-homebrew "$wh"; fi
    git -C "$wh" fetch -q origin "$commit" 2>/dev/null || true
    git -C "$wh" -c advice.detachedHead=false checkout -q "$commit"
fi
(cd "$wh/libwup" && python3 tools/wupbuild.py "$root/gamepad")
mkdir -p "$root/out/gamepad"
cp "$wh/libwup/build/apps/ps5.wup" "$root/out/gamepad/ps5.wup"
echo "built $root/out/gamepad/ps5.wup"
echo "install: copy it to /apps on the GamePad (Homebrew Menu > Settings > Network > File Sharing, FTP), or"
echo "         python3 $wh/libwup/tools/wuplink.py $root/out/gamepad/ps5.wup   (press Y in the Homebrew Menu first)"
