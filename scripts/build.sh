#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Builds inside the wup-ps5-build image (docker/Dockerfile): ./scripts/build.sh [ps5|host|all]
#   ps5  -> out/ps5/wup-ps5.elf         (send it to the console's ELF loader, port 9021)
#   host -> out/host/wup-ps5-sim        (the same pipeline on Linux, for trying the GamePad side without a PS5)
set -euo pipefail
root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
what=${1:-ps5}
if [[ ! -f /.dockerenv ]]; then
    docker image inspect wup-ps5-build >/dev/null 2>&1 || docker build -t wup-ps5-build "$root/docker"
    exec docker run --rm -u "$(id -u):$(id -g)" -v "$root:/repo" -w /repo wup-ps5-build ./scripts/build.sh "$what"
fi
targets=("$what"); [[ $what == all ]] && targets=(ps5 host)
for t in "${targets[@]}"; do
    bash "$root/scripts/deps.sh" "$t"
    make -C "$root/payload" TARGET="$t" -j"$(nproc)"
done
