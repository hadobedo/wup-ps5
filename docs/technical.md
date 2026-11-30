# wup-ps5: how it works

The technical notes behind the README: the screen sync, what differs on old firmwares, testing without hardware,
and where things are in the source.

## Testing without a PS5 or a GamePad

`out/host/wup-ps5-sim` is the same pipeline on Linux, with an H.264 file standing in for the console's capture and a
logged virtual pad (`backend_sim.c`). `sim/fakepad.py` speaks the GamePad's side of the protocol. `sim/test.sh` runs
both and checks:

- frames arrive whole at about 60 fps;
- sound flows and the motor answers;
- A→Circle, Y→Square, touch→touchpad;
- 90°/s of gyro arrives as 1.57 rad/s.

The simulator also works with a **real GamePad** on your network:
`out/host/wup-ps5-sim sim_video=clip.h264` (or `sim_pattern=on`). It is the quickest way to check the GamePad app and
the controls before putting anything on the console. Holding Circle plays a tone on the pad, Square rumbles.

## Screen sync (latency)

The GamePad's screen refreshes on its own clock, 59.94 times a second; the console sends 60. Without help a frame waits
up to a whole refresh, two more frames are kept as a cushion, and every 17 s the two clocks slip a frame. A Wii U avoids
this by locking the pad's refresh to the console: Nintendo's display driver (the pad's firmware, LVC `0x17cac`,
"[VOUT] timesync") stretches or shortens the last line of each refresh. wup-ps5 does the same from its GamePad app
(`gamepad/sync.h`):

- the PS5 sends each frame the moment it is encoded instead of in a slot of the pad's refresh;
- the pad times each frame against its own refresh and moves the refresh (LCD `+0x00` high half: 944 is 59.94 Hz, 412 is
  60.00; measured on a pad, 100..1046 run fine, **0 stops the screen until it is turned off**, so the app keeps it in
  200..1046) until the late frames arrive `pad_lead_us` before it; far off it takes the quicker way round, near it a PI
  loop holds it; the stock value comes back when the stream ends;
- the PS5 keeps the pad's queue at `pad_buffer` frames: a frame that came after its refresh is followed by one sent
  twice, two in one refresh (held for half a second) by one left out.

Status shows it: `screen sync locked, late frames +600 us from the aim, pad line 412, ... dropped 2 filled 3 keyframes 1`.
**Presets** (`latency`, and the overlay's Latency > Preset):

| Preset | Capture | Waiting on the pad | Lead | GamePad stream | Feel |
|---|---|---|---|---|---|
| Smooth (default) | 540p | 1 frame | 3 ms | 16 Mbit/s, CRF 15 | no glitches; one refresh (16.7 ms) more delay |
| Lowest latency | 540p | none | 7 ms | 14 Mbit/s, CRF 15 | ~13 ms quicker; a frame is added for 15 s whenever the pad stumbles |
| Sharp | 720p, QP 24/28 | 1 frame | 3 ms | 18 Mbit/s, CRF 13 | crisper; for lighter games |

All three set the Fast encoder (x264 superfast with AQ). In sustained heavy scenes 720p at 20 Mbit/s on Quality went
over a refresh on 4.51 (decode 13/25 ms, encode 15/19 ms avg/worst), so the presets stay a notch below that. The
console's 720p is the other limit: 4.51's capture holds a QP, not a rate, and panning in a busy game made frames of up
to 268 KB that decoded in up to 30 ms (QP 21/25; 23 ms at 24/28). 540p decoded the same scene in 5.6/7.1 ms.

On a good link a GamePad took 20 Mbit/s and frames up to ~38 KB without a loss (measured live, 2026-11-30). On 4.51
the console's CPU is the limit: decoding and scaling the capture (540p ~7 ms at busy scenes, 720p ~8 to 30 ms) and the
GamePad encode (~9 ms on Fast panning a busy game, more on Quality). Since 0.2.0 the two run in parallel (the encoder on
its own thread, the sender only sending), so each has to fit a refresh, not their sum; 0.1.0 ran them in series.

**Buffer 0 and the spare frame.** The pad's decoder works a few rows ahead of the scan. A frame that lands as a scan
starts is drawn mid-refresh (tearing, a "rolled" picture); a refresh with nothing queued stops the decoder until a
keyframe (garbage meanwhile). So the payload builds an all-skip P frame once (a second x264 instance: IDR, then the same
picture at QP 51; without slice headers its 10 bytes are the same for any picture) and sends it with every hello. The pad
counts the frames its decoder still has (+1 per frame handed over, −1 per refresh from the kernel's counter; the
decoder's own queue count reads empty near the end of a scan) and, 1.6 ms before a refresh with that count at 0, queues
the spare: a late frame repeats the last picture instead of breaking it. The PS5 drops the next picture when the pad
reports a spare, so the repeat and the catch-up land together. Keyframes the pad has to ask for still add a queued frame
for 15 s.

Measured on 4.51 with a busy game (buffer 0): with the queue read from the decoder, spares ran 1.7/s regardless of CRF or
lead (false empties); with the app's own count, 0–1 per 30 s at a 7 ms lead, no keyframes. The lead against genuinely
late frames: 0.86/s at 5 ms, 0.42/s at 7 ms, 0.36/s at 9 ms (measured with the earlier counting). `sim/synctest.c` runs
the pad's sync code against a model of its screen and Wi-Fi.

## Old firmwares (4.xx)

ProsperoSunshine's capture and virtual pad were measured on 10.x and 13.x. Two things differ on 4.xx, both read from
the firmware's own libraries (Remote Play and the capture service of 4.51):

- **Avcap2's video record** is 0x230 bytes on 4.00-4.51 (`sceAvcap2OpenVideo` is the same code in all four), laid out
  as 4.51's Remote Play builds it. ProsperoSunshine's 9.60 record gets `0x81950009` from the capture service; wup-ps5
  rebuilds it through ProsperoSunshine's record hook (`backend_ps5.c`, `record_4xx`). It leaves out Remote Play's
  image-paste name: the service would open that shared memory, which only Remote Play creates (`0x81950001`). The
  capture sizes below 1080p are the same values (1 360p, 2 540p, 3 720p).
- **The pad's input** goes with a 16-byte `/dev/hid` request (`0x8010482C`) up to 5.50; the 24-byte one ProsperoSunshine
  sends came with 6.00 (every libScePad from 3.20 to 12.70 compared). `patches/prospero/pad-insert-old-firmware.patch`.

## Layout

```
payload/src/main.c          session loop, control port 50002
payload/src/stream.c        capture → decode → scale → libwupstream; audio
payload/src/input.c         GamePad → DualSense mapping, rumble PWM
payload/src/overlay.c       the settings overlay (drawn into the picture; font_data.h from scripts/mkfont.py, DejaVu Sans)
payload/src/motion.c        gyro/accel axes and calibration (port of wup-cemu's, MPL-2.0)
payload/src/backend_ps5.c   the console (ProsperoSunshine's capture.c / pad.c)
payload/src/backend_sim.c   Linux stand-in
payload/third_party/wupstream   libwupstream from wup-cemu (+ I420 frames, settings without env)
gamepad/                    the GamePad app (wup-cemu's receiver, tag "PS5M"; sync.h: the screen sync)
sim/                        fakepad.py, test.sh
```
