#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""A stand-in for the Wii U GamePad's side of the wupstream protocol (gamepad/main.c), for testing wup-ps5 (the
payload or the simulator) without a GamePad.

It announces itself with the wup-ps5 app's tag, answers like the pad does (input reports with a screen-refresh clock),
puts the video frames back together, and at the end says what came in: frames, keyframes, packets lost, audio, the
motor. Its "controls" run a script: Circle (A) held, then Square (Y) held, sticks swept, a touch, the pad tilted.

  python3 sim/fakepad.py --seconds 8 [--target 127.0.0.1] [--json result.json] [--sync]

--sync plays a pad that keeps its screen in step with the frames (the wup-ps5 app's screen sync), as the app does it:
its refresh at the console's rate, its phase moved slowly (a tenth of the error each half second) until the late frames
come the asked lead before it; its decoder takes one frame a refresh, and a refresh with nothing queued stops it until
a keyframe (as the real one does). It reports the hello's sync fields, the
frames' spacing and the refreshes that found nothing queued.
"""
import argparse, json, math, socket, struct, time

TAG = b"PS5M"
REFRESH = 1 / 59.94
TICKS = 997300.0                     # the pad's clock (~997.3 kHz)

def report(seq, t, script, overlay=False):
    r = bytearray(128)
    struct.pack_into("<H", r, 0, seq & 0xFFFF)
    buttons = 0
    lx = ly = rx = ry = 0
    accel = [0, 0, -8200]            # lying face up
    gyro = [0, 0, 0]
    touch = None
    if script:
        if 1.0 <= t < 2.5: buttons |= 0x8000             # A held (-> Circle: the simulator's tone)
        if 3.0 <= t < 4.0: buttons |= 0x1000             # Y held (-> Square: full rumble)
        if 4.0 <= t < 5.0:
            lx = int(1100 * math.sin((t - 4) * 2 * math.pi)); ry = 900
        if 5.0 <= t < 5.5: touch = (2000, 2000)          # raw touch units, about the middle
        if 5.5 <= t < 7.0:                               # turning about one axis at 90 deg/s
            a = (t - 5.5) * math.pi / 2
            accel = [0, int(8200 * math.sin(a)), int(-8200 * math.cos(a))]
            gyro = [0, 0, int(90 * 16.4)]
    if overlay:                                          # the settings overlay: the combo held, then down x3, right x1
        buttons = 0
        if 1.0 <= t < 1.8: buttons |= 0x80 | 0x40; r[0x50] |= 0xC0   # ZL ZR, L3 R3
        for k, at in enumerate((2.2, 2.5, 2.8)):
            if at <= t < at + 0.1: buttons |= 0x0100     # down
        if 3.2 <= t < 3.3: buttons |= 0x0400             # right
    r[2] = buttons >> 8 & 0xFF; r[3] = buttons & 0xFF
    r[4] = 0; r[5] = 160                                 # power flags, battery
    for i, v in enumerate((lx, ly, rx, ry)):
        struct.pack_into("<H", r, 6 + 2 * i, (v + 0x800) & 0xFFF)
    r[14] = 128
    for i in range(3):
        struct.pack_into("<h", r, 15 + 2 * i, accel[i])
        g = gyro[i] & 0xFFFFFF
        r[21 + 3 * i] = g & 0xFF; r[22 + 3 * i] = g >> 8 & 0xFF; r[23 + 3 * i] = g >> 16 & 0xFF
    if touch:
        for i in range(10):
            struct.pack_into("<HH", r, 36 + 4 * i, touch[0] | 0x8000, touch[1] | 0x8000)
    return bytes(r)

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--seconds", type=float, default=8)
    ap.add_argument("--target", default="127.0.0.1", help="where the beacon goes (wup-ps5's address, or a broadcast)")
    ap.add_argument("--no-script", action="store_true")
    ap.add_argument("--json")
    ap.add_argument("--sync", action="store_true")
    ap.add_argument("--overlay", action="store_true", help="open the settings overlay and move in it (instead of the script)")
    ap.add_argument("--stumble-at", type=float, default=0, help="report one lost frame from this second on (the pad's counts)")
    a = ap.parse_args()

    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    s.bind(("0.0.0.0", 50000))
    s.setblocking(False)
    peer = None
    t0 = time.monotonic(); vbase = t0; seq = 0
    last_beacon = last_in = 0.0
    frames = {}; whole = 0; keys = 0; first_frame = None; frame_times = []
    packets = 0; nacks = 0; audio_bytes = 0; rumble_on_t = 0.0; rumble_since = None; hellos = 0; bytes_v = 0
    need_key = 1; next_f = None
    started = None
    # --sync: the pad's queue and refresh (vnext: the next refresh), what the hellos said, the frames' arrivals
    q = 0; vnext = None; starves = 0; sync_hello = None; arrivals = []; last_arr = 0.0; win = []; spare = b""; spares_used = 0
    while True:
        now = time.monotonic()
        if started and now - started > a.seconds: break
        if not started and now - t0 > 30: print("fakepad: nobody answered in 30 s"); return 1
        if not peer and now - last_beacon > 1:
            s.sendto(b"B\x02\x00\x00" + TAG, (a.target, 50001)); last_beacon = now
        try:
            while True:
                d, frm = s.recvfrom(2048)
                k = d[:1]
                if k == b"H" and len(d) >= 8 and d[4:8] == TAG:
                    if not peer: peer = frm; started = now; print(f"fakepad: stream from {frm}")
                    hellos += 1
                    if len(d) >= 16 and d[2] & 4:
                        ns, lead = struct.unpack_from("<IH", d, 8); sync_hello = (ns, lead)
                elif not peer or frm != peer: continue
                elif k == b"V":
                    packets += 1; bytes_v += len(d) - 16
                    fno, off, total = struct.unpack_from("<III", d, 4)
                    idr = d[1] & 1
                    f = frames.setdefault(fno, {"total": total, "have": set(), "idr": idr})
                    f["have"].add(off)
                    if len(f["have"]) * 1400 >= total and not f.get("done"):
                        f["done"] = 1; whole += 1; keys += idr; frame_times.append(now)
                        if idr: need_key = 0
                        if first_frame is None: first_frame = now
                        if a.sync and not need_key:
                            if idr: q = 0                       # (a keyframe starts the decoder afresh)
                            q += 1
                            if now - last_arr > 0.006:           # (not a cushion's frame sent at once)
                                arrivals.append(now)
                                lead = (sync_hello[1] if sync_hello else 3000) / 1e6
                                if vnext is None: vnext = now + lead
                                else:                           # where it came against the refresh after it
                                    e = (vnext - now) % (1 / 60.0)
                                    win.append(e - lead)        # (+: earlier than aimed)
                                    if len(win) == 30:          # the late ones (all but the last two) aimed at the lead
                                        late = sorted(win)[2]; win.clear()
                                        vnext -= 0.1 * late
                            last_arr = now
                elif k == b"S": spare = d[4:]                  # (the spare frame: the last picture again)
                elif k == b"A": audio_bytes += len(d) - 8
                elif k == b"R":
                    if d[1] & 1 and rumble_since is None: rumble_since = now
                    if not d[1] & 1 and rumble_since is not None: rumble_on_t += now - rumble_since; rumble_since = None
                elif k == b"Q": print("fakepad: the other side quit"); started = started or now; break
        except BlockingIOError:
            pass
        if a.sync and vnext is not None:
            while now >= vnext:                              # a refresh: the decoder takes a frame, or stops without one
                if q > 0: q -= 1
                elif spare and not need_key: spares_used += 1      # (as the app: the spare frame in, the decoder runs on)
                elif not need_key: starves += 1; need_key = 1
                vbase = vnext; vnext += 1 / 60.0
        if peer and now - last_in > 0.0055:              # an input report ~180 times a second
            if not a.sync or vnext is None:
                while now - vbase > REFRESH: vbase += REFRESH
            since = int((now - vbase) * TICKS) & 0xFFFF
            waiting = (min(q, 7) if a.sync else 2) if whole > 3 else 0
            flags = (need_key if (whole == 0 or a.sync) else 0) | waiting << 1 | (0x30 if a.sync else 0)
            msg = bytes([ord("I"), flags, since & 0xFF, since >> 8 & 0xFF, 4, 0, 0, 0])
            lost_n = 1 if a.stumble_at and now - started >= a.stumble_at else 0   # (the pad's counts: lost, stalls, ...)
            counts = struct.pack("<6H", lost_n, 0, 0, 0, keys, 0)
            s.sendto(msg + report(seq, now - started, not a.no_script and not a.overlay, a.overlay) + counts, peer)
            seq += 1; last_in = now
        time.sleep(0.0005)
    if rumble_since is not None: rumble_on_t += time.monotonic() - rumble_since
    if peer:
        for _ in range(3): s.sendto(b"Q\x00\x00\x00", peer)
    dur = (frame_times[-1] - frame_times[0]) if len(frame_times) > 1 else 0
    gaps = [b - a_ for a_, b in zip(frame_times, frame_times[1:])]
    res = {
        "hellos": hellos, "frames_whole": whole, "keyframes": keys,
        "fps": round((len(frame_times) - 1) / dur, 2) if dur else 0,
        "max_gap_ms": round(max(gaps) * 1000, 1) if gaps else None,
        "video_kbps": round(bytes_v * 8 / 1000 / a.seconds), "packets": packets,
        "frames_incomplete": sum(1 for f in frames.values() if not f.get("done")),
        "audio_kbytes": round(audio_bytes / 1024), "rumble_on_s": round(rumble_on_t, 2),
        "first_frame_after_s": round(first_frame - started, 3) if first_frame else None,
    }
    if a.sync:
        sp = [b - a_ for a_, b in zip(arrivals, arrivals[1:])]
        res.update({"sync_hello_period_ns": sync_hello[0] if sync_hello else None,
                    "sync_hello_lead_us": sync_hello[1] if sync_hello else None,
                    "sync_arrival_hz": round((len(arrivals) - 1) / (arrivals[-1] - arrivals[0]), 3) if len(arrivals) > 1 else 0,
                    "sync_spacing_ms_max": round(max(sp[10:]) * 1000, 2) if len(sp) > 10 else None,
                    "sync_starves": starves, "spare_bytes": len(spare), "spares_used": spares_used})
    print("fakepad:", json.dumps(res))
    if a.json: open(a.json, "w").write(json.dumps(res))
    return 0 if whole > 0 else 1

if __name__ == "__main__":
    raise SystemExit(main())
