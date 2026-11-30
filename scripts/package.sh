#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# A release from the current build: dist/wup-ps5-<version>/ (wup-ps5.elf and ps5.wup are what a release attaches). Build first:
#   ./scripts/build.sh ps5 && ./scripts/build-gamepad.sh && scripts/package.sh
# Refuses to package anything that names this machine (home folders, LAN addresses, e-mail addresses).
set -euo pipefail
root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$root"
ver="$(sed -n 's/^#define WUP_PS5_VERSION "\(.*\)"/\1/p' payload/src/config.h)"
[[ -n "$ver" ]] || { echo "no version in payload/src/config.h"; exit 1; }
for f in out/ps5/wup-ps5.elf out/gamepad/ps5.wup; do [[ -f "$f" ]] || { echo "missing $f: build first"; exit 1; }; done
grep -q "version = $ver" gamepad/app.cfg || { echo "gamepad/app.cfg is not at $ver"; exit 1; }
bad='/home/|/Users/|192\.168\.[0-9]+\.[0-9]+|10\.[0-9]+\.[0-9]+\.[0-9]+|@gmail|@[a-z0-9-]+\.(com|net|org)\b'
for f in out/ps5/wup-ps5.elf out/gamepad/ps5.wup README.md CHANGELOG.md THIRD_PARTY.md FW-SUPPORT.md docs/technical.md; do
    hits="$(strings -n 6 "$f" | grep -E -i "$bad" | grep -v -F -e 'ffmpeg-devel@ffmpeg.org' || true)"   # (allowed: libraries' own public addresses)     # (not grep -q in a pipe: with pipefail its early exit
                                                                #  makes the pipe fail, and the check would pass)
    [[ -z "$hits" ]] || { echo "$f names something private:"; echo "$hits" | head -5; exit 1; }
done
d="dist/wup-ps5-$ver"
rm -rf "$d" "$d.zip"; mkdir -p "$d"
cp out/ps5/wup-ps5.elf out/gamepad/ps5.wup README.md CHANGELOG.md LICENSE THIRD_PARTY.md "$d/"
cat > "$d/INSTALL.txt" <<TXT
wup-ps5 $ver: the Wii U GamePad as a jailbroken PS5's screen and controller.

GamePad (wup-homebrew 2): copy ps5.wup to /apps/ps5/ps5.wup (Homebrew Menu > Settings > Network > File Sharing, FTP),
                          then open "PS5" in the Homebrew Menu.
PS5 (ELF loader):         send wup-ps5.elf, e.g.  nc -q0 <ps5-ip> 9021 < wup-ps5.elf
Both on the same network (the PS5 on a cable is best). They find each other.

While streaming: L3 + R3 + ZL + ZR held for half a second opens the settings; Home is PS; Home + TV leaves.
Settings file: /data/wup-ps5/config.ini on the PS5.  Status: echo status | nc <ps5-ip> 50002
Sources, licences and details: README.md (GPL-3.0; the GamePad app's receiver is MPL-2.0).
TXT
(cd "$d" && sha256sum wup-ps5.elf ps5.wup > SHA256SUMS)
echo "packaged $d (release files: wup-ps5.elf, ps5.wup)"; cat "$d/SHA256SUMS"
