# Changelog

## 0.1.0

First release. Tested on a 4.51 PS5 with a Panasonic-panel GamePad.

- **Streaming:** Avcap2 capture (H.264, 360p–1080p) → FFmpeg decode → scale to 854×480 → x264 in the GamePad's profile
  (drh patch) → libwupstream over UDP. Game audio, and rumble from the motors and the haptics channel.
- **Input:** GamePad buttons, sticks, touch screen, gyro and accelerometer as a virtual DualSense (`/dev/hid`).
- **Firmware 4.00–4.51:** Avcap2's 0x230-byte video record (read from 4.51's Remote Play and capture service) and the
  short pad input request used up to 5.50.
- **Screen sync:** the GamePad's refresh is phase-locked to the stream by trimming the last line of each frame, as
  the stock firmware locks the pad to a Wii U. Frames are sent a steady delay after capture.
- **Presets:** *Smooth* (one frame buffered), *Lowest latency* (none buffered; a late frame repeats the last picture
  via an all-skip spare frame) and *Sharp* (one frame buffered, CRF 12 at up to 18 Mbit/s). All capture 540p: 720p
  costs ~20 ms a frame on 4.51, past a refresh.
- **Capture reader thread** with a 3-frame queue: a decoder that falls behind skips to the next keyframe instead of
  letting Avcap2 overrun (`0x81950004`).
- **Settings overlay** (L3 + R3 + ZL + ZR) and `config.ini`; GamePad-side settings on Minus. Gyro calibrates itself.
- Raised thread priority (`scePthreadSetprio`). GamePad encoder selectable live in the overlay: *Fast* (x264 superfast
  with AQ, default), *Quality* (veryfast), *Fastest* (no AQ).
- Sending the payload again unloads it; a different build replaces it in place.
- Control port (TCP 50002): `status`, `set`, `build`, `quit`.
