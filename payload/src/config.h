// SPDX-License-Identifier: GPL-3.0-or-later
// config.ini in the data directory (/data/wup-ps5 on the console): "key = value" lines, '#' comments. Every key is
// optional; config.c writes a commented file with the defaults on the first start.
#ifndef WUP_PS5_CONFIG_H
#define WUP_PS5_CONFIG_H
#define WUP_PS5_VERSION "0.2.0"

enum { LAYOUT_POSITION, LAYOUT_LABEL };           // face buttons by place (A = Circle) or by name (A = Cross)
enum { RUMBLE_OFF, RUMBLE_ON, RUMBLE_PWM };
enum { SCALER_BILINEAR, SCALER_BICUBIC, SCALER_LANCZOS };
enum { LATENCY_CUSTOM, LATENCY_SMOOTH, LATENCY_LOWEST, LATENCY_SHARP };

typedef struct {
    int capture_height;     // 360, 540, 720 or 1080: what the console's encoder makes (decoded and scaled to 854x480)
    int capture_kbps;       // the console's encoder (below 11.x it sets its quality: >= 20000 is QP 21/25, 8000 is 27/31)
    int scaler;             // SCALER_*: the console's picture down to the GamePad's 854x480
    int pad_kbps;           // the stream to the GamePad: its Wi-Fi tops out near 10000
    float pad_crf;          // x264's quality for the GamePad, lower is better
    char pad_ip[64];        // empty: the first GamePad running the app that announces itself
    int pad_sync;           // the GamePad's screen kept in step with the console's frames (its own refresh moved)
    int pad_buffer;         // with pad_sync: frames waiting on the GamePad besides the one shown, 0..2 (16.7 ms each)
    int pad_lead_us;        // with pad_sync: how long before the pad's refresh the late frames should be in
    int thread_priority;    // the video and sender threads' priority on the console: 256 (highest) .. 767; 0: left at 700
    int pad_encoder;        // 0 fast (x264 superfast with AQ), 1 quality (veryfast with AQ), 2 fastest (superfast, no AQ:
                            // ~15% quicker, but flat and dark areas band: "bit-crushed")
    int latency;            // LATENCY_*: a preset of pad_buffer, pad_lead_us and pad_kbps (custom: those as they are)
    int layout;
    int touch;              // the GamePad's screen as the DualSense touchpad
    int motion;             // gyro and accelerometer
    int rumble;
    int rumble_threshold;   // RUMBLE_ON: motor level (0..255) from which the GamePad's one-speed motor runs
    int stick_deadzone;     // in GamePad stick units (full tilt ~1100)
    float stick_gain;       // 1.0: full tilt reaches the edge; the GamePad's sticks rarely reach 1100 diagonally
    int audio;              // the game's sound on the GamePad's speakers
    int sim_pattern;        // simulator: a moving test picture instead of sim_video
    int sim_slow_ms;        // simulator: each frame's decoding made this much slower (tests falling behind)
    char sim_video[512];    // simulator: an H.264 Annex B file played as the console's capture (looped)
    char x264_extra[256];   // more x264 settings for the GamePad stream, "key=value:key=value"
} wup_config;

void config_defaults(wup_config *c);
// Reads `path`; writes it with the defaults when it does not exist. Unknown keys are logged and ignored.
void config_load(wup_config *c, const char *path);
// One "key=value" (the simulator's command line uses this too). 0, or < 0: unknown key.
int config_set(wup_config *c, const char *key, const char *value);
// The settings the overlay changes, written into `path`: each key's line replaced (comments and the rest kept), a
// missing key added at the end. 0, or < 0.
int config_save(const wup_config *c, const char *path);
// A latency preset's values into c (LATENCY_CUSTOM leaves them).
//   smooth: 540p, 1 frame waiting on the pad, 3 ms lead, 16 Mbit/s, CRF 15: no glitches, a refresh (16.7 ms) more delay
//   lowest: 540p, none waiting, 7 ms lead, 14 Mbit/s, CRF 15; a late frame: the pad shows the last picture once more
//           (its spare frame) instead of tearing
//   sharp:  720p at capture QP 24/28 (12000), 1 frame waiting, 3 ms lead, 18 Mbit/s, CRF 13: for lighter games
// All three set the Fast encoder.
// With no frame waiting (any preset) the session adds one for 15 s whenever the pad stumbles (a stall, a lost frame,
// a keyframe it had to ask for).
void config_latency_preset(wup_config *c, int preset);

#endif
