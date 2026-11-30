# wup-ps5

**Use your Wii U GamePad with your jailbroken PS5!**

`wup-ps5` grabs the PS5's output through Avcap2 (the same hardware encoder Remote Play uses) at 960×540, downscales it to the GamePad's native 854×480, re-encodes it in the GamePad decoder's H.264 profile and streams it over UDP. The GamePad's
inputs are forwarded as a virtual DualSense.

**Firmware:** 4.00–4.51 (tested on 4.51). 9.20–13.60 untested, 5.xx-8.xx unsupported (for now, see below).

**Help me (and [ProsperoSunshine](https://github.com/Darkatek7/ProsperoSunshine)) add support for more firmwares!** Each
one needs its Avcap2 video record layout and pad input request, read from that firmware's own libraries;
[FW-SUPPORT.md](FW-SUPPORT.md) is the procedure (point an AI agent at it with your firmware's decrypted files).

## Requirements

- Jailbroken PS5
- GamePad running [wup-homebrew](https://github.com/ravensclawx/wup-homebrew/releases) 2.x (Panasonic-panel GamePads,
  like mine, need the fix from [wup-homebrew#38](https://github.com/ravensclawx/wup-homebrew/issues/38): black screen on
  ≤ 2.1.0)
- PS5 and GamePad on the same network (PS5 wired ideally, GamePad on 5 GHz)

## Setup

1. Copy `ps5.wup` to `/apps/ps5/ps5.wup` on the GamePad (Homebrew Menu › Settings › Network › File Sharing → FTP).
2. Send `wup-ps5.elf` to the PS5.
3. Open **PS5** on the GamePad. Discovery is automatic (UDP broadcast; set `pad_ip` if your network blocks it).

Sending the same ELF again unloads it; sending it once more loads it. A different build replaces the running one in
place. Or: `echo quit | nc <ps5-ip> 50002`.

## Controls

| GamePad | PS5 |
|---|---|
| A B X Y | ○ × △ □ by position (`layout = label` for A = ×) |
| L R ZL ZR / sticks / L3 R3 / D-pad | L1 R1 L2 R2 (digital) / sticks / L3 R3 / D-pad |
| + / − / Home / TV | Options / Create / PS / touchpad click |
| touch screen, gyro | touchpad, motion |
| L3 + R3 + ZL + ZR (hold ½ s) | settings overlay |
| Home + TV | leave the stream |
| − on the waiting screen | GamePad-side settings (sync on/off, brightness) |

## Settings

Change them live in the overlay (L3 + R3 + ZL + ZR) or in `/data/wup-ps5/config.ini`. *Save as default* in the
overlay writes the file.

- **Smooth** (default): 720p capture, one frame buffered on the GamePad, 20 Mbit/s at CRF 14. No judder, one refresh (16.7 ms) more delay.
- **Lowest latency:** 540p capture, nothing buffered, 16 Mbit/s at CRF 14. A frame that's late shows the previous picture once more instead of tearing.
- **Sharp:** as Smooth at CRF 12. Crisper, as quick as Smooth.

| | |
|---|---|
| Picture | `capture_height` 720 (1080 is too heavy on 4.51), `pad_kbps` 20000 (max), `pad_crf` 14 (lower: sharper), `scaler` lanczos, `pad_encoder` fast/quality/fastest |
| Controls | `layout` position/label, `stick_deadzone`, `stick_gain`, `rumble` off/on/pwm, `touch`, `motion`, `audio` |
| Advanced | `pad_ip`, `pad_sync`, `pad_buffer`, `pad_lead_us`, `capture_kbps`, `thread_priority`, `x264_extra` (commented in `config.ini`) |

The gyro calibrates itself while you play; *Gyro* in the overlay starts over.

`echo status | nc <ps5-ip> 50002` shows capture, sync, timings and the GamePad's counters; `set <key> <value>` changes a
setting until the next start. Log: `/data/wup-ps5/log.txt`. Internals: [docs/technical.md](docs/technical.md).

## Known issues

- Analog/adaptive triggers, lightbar, speaker and mic aren't mapped. HDR is captured as SDR.
- Another Avcap2 user (PS VR, a second streamer) blocks the capture; the GamePad keeps working as a controller.
- After an HDR toggle on the PS5 the GamePad once kept dropping the stream until it was restarted.
- Occasional GamePad crashes (red screen / kernel panic) are possible; restart the GamePad. Being investigated.

## Building

```sh
./scripts/build.sh all         # out/ps5/wup-ps5.elf, out/host/wup-ps5-sim (Docker: ps5-payload-sdk, deps in deps.lock)
./scripts/build-gamepad.sh     # out/gamepad/ps5.wup (host LLVM + Pillow; fetches libwup)
sim/test.sh                    # end-to-end against a GamePad protocol simulator
./scripts/package.sh           # dist/wup-ps5-<version>/ (wup-ps5.elf, ps5.wup)
```

## Credits

[wup-homebrew](https://github.com/ravensclawx/wup-homebrew) and [wup-cemu](https://github.com/ravensclawx/wup-cemu)
(libwupstream, the x264 GamePad patch, the receiver), [ProsperoSunshine](https://github.com/Darkatek7/ProsperoSunshine)
(Avcap2 capture, virtual DualSense), [ps5-payload-sdk](https://github.com/ps5-payload-dev/sdk), x264, FFmpeg.
GPL-3.0; the GamePad receiver and the motion code are MPL-2.0. See [THIRD_PARTY.md](THIRD_PARTY.md).
