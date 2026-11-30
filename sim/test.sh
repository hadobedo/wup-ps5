#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# End-to-end test without a PS5 or a GamePad: the simulator (an H.264 clip as the console) against sim/fakepad.py
# (the GamePad's side of the protocol). Checks that frames arrive whole at ~60 fps, sound flows, the motor answers and
# the controls reach the "console". Needs ./scripts/build.sh host and ffmpeg (for the clip) on this machine.
set -euo pipefail
root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
work="${TMPDIR:-$HOME/.cache/tmp}/wup-ps5-test"; rm -rf "$work"; mkdir -p "$work"
clip="$root/sim/clips/test540.h264"
[[ -f "$clip" ]] || { mkdir -p "$(dirname "$clip")"; ffmpeg -loglevel error -y -f lavfi -i testsrc2=size=960x540:rate=60 -t 6 \
    -c:v libx264 -preset veryfast -bf 0 -g 120 -pix_fmt yuv420p "$clip"; }
cd "$work"
timeout 30 "$root/out/host/wup-ps5-sim" sim_video="$clip" > sim.log 2>&1 &
sim=$!
sleep 0.5
python3 "$root/sim/fakepad.py" --seconds 8 --json result.json
wait $sim 2>/dev/null || true
# the same with the pad keeping its screen in step (pad_sync, the default: a pad that says it does it)
# (CRF 18: the Python stand-in for the pad, single-threaded, falls behind on the default's bigger frames now and then;
#  this pass checks the sync's logic, not the throughput)
timeout 30 "$root/out/host/wup-ps5-sim" sim_video="$clip" pad_crf=18 > sim-sync.log 2>&1 &
sim=$!
sleep 0.5
python3 "$root/sim/fakepad.py" --seconds 8 --sync --json result-sync.json &
fp=$!
sleep 6
python3 -c 'import socket; s = socket.create_connection(("127.0.0.1", 50002), 2); s.sendall(b"status\n"); print(s.recv(4096).decode())' > status-sync.txt || true
wait $fp
wait $sim 2>/dev/null || true
# the settings overlay: the combo held opens it, then its presses must not reach the console
timeout 30 "$root/out/host/wup-ps5-sim" sim_video="$clip" > sim-overlay.log 2>&1 &
sim=$!
sleep 0.5
python3 "$root/sim/fakepad.py" --seconds 5 --overlay > /dev/null
wait $sim 2>/dev/null || true
python3 - "$work/result.json" "$work/sim.log" "$work/result-sync.json" "$work/status-sync.txt" "$work/sim-overlay.log" <<'PY'
import json, sys
r = json.load(open(sys.argv[1])); log = open(sys.argv[2]).read()
checks = [
    ("frames arrive", r["frames_whole"] > 400),
    ("about 60 fps", 57 <= r["fps"] <= 62),
    ("no incomplete frames", r["frames_incomplete"] <= 1),
    ("sound flows", r["audio_kbytes"] > 500),
    ("the motor answers (Square held 1 s)", 0.6 <= r["rumble_on_s"] <= 1.4),
    ("A reaches the console as Circle", "buttons Circle" in log),
    ("Y reaches the console as Square", "buttons Square" in log),
    ("touch reaches the touchpad", "pad: touch id" in log),
    ("gyro: 90 deg/s -> 1.57 rad/s", "+1.57 rad/s" in log),
]
if len(sys.argv) > 3:                                   # the screen sync pass
    r2 = json.load(open(sys.argv[3]))
    checks += [
        ("sync: frames arrive", r2["frames_whole"] > 400),
        ("sync: the hello asks for it, with the source's rate", r2["sync_hello_period_ns"] is not None
            and abs(r2["sync_hello_period_ns"] - 16666667) < 200000 and r2["sync_hello_lead_us"] == 3000),
        ("sync: no refresh finds the queue empty", r2["sync_starves"] == 0),
        ("sync: the spare frame (all skip) reaches the pad", 0 < r2.get("spare_bytes", 0) < 1200),
    ]
    import re
    st = open(sys.argv[4]).read()
    m = re.search(r"screen sync (locked|locking).*?source ([0-9.]+) Hz.*?sent (\d+) dropped (\d+) filled (\d+)", st)
    checks += [
        ("sync: the sender sends at once to a pad that syncs (status: locked)", bool(m) and m.group(1) == "locked"),
        ("sync: the source's rate measured (60 Hz)", bool(m) and 59.5 <= float(m.group(2)) <= 60.5),
        ("sync: few pictures dropped or sent twice (< 5%; this machine's timing is noisier than the console's)",
            bool(m) and int(m.group(4)) + int(m.group(5)) < 0.05 * int(m.group(3))),
    ]
if len(sys.argv) > 5:                                   # the overlay pass
    ol = open(sys.argv[5], errors="replace").read()
    checks += [
        ("overlay: the combo reaches the console only until it opens", "buttons L2 R2 L3 R3" in ol and "buttons (none)" in ol),
        ("overlay: its presses (down, right) do not reach the console", "buttons Down" not in ol and "buttons Right" not in ol),
    ]
bad = [n for n, ok in checks if not ok]
for n, ok in checks: print(("PASS " if ok else "FAIL ") + n)
sys.exit(1 if bad else 0)
PY
