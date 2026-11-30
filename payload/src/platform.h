// SPDX-License-Identifier: GPL-3.0-or-later
// What wup-ps5 needs from the machine it runs on. Two backends:
//   backend_ps5.c  the console: Avcap2 capture and the system's virtual DualSense (ProsperoSunshine's platform layer)
//   backend_sim.c  Linux: an H.264 file (or a test pattern) as the "console", and a logged pad, for trying the
//                  GamePad side and the whole pipeline without a PS5
#ifndef WUP_PS5_PLATFORM_H
#define WUP_PS5_PLATFORM_H
#include <stddef.h>
#include <stdint.h>
#include "config.h"

// ---- the platform
int plat_init(const char *argv0);                 // 0, or < 0: wup-ps5 cannot run here
const char *plat_data_dir(void);                  // where config.ini, the log and the gyro calibration live
void plat_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void plat_notify(const char *fmt, ...) __attribute__((format(printf, 1, 2)));   // a toast on the TV (the log on Linux)
double plat_now(void);                            // seconds, monotonic
void plat_sleep_ms(int ms);
// This thread at a raised priority (the console: the lowest real-time level, above the games' time-shared threads), so
// its frames are not held up behind a busy game. 0, or < 0: not allowed (logged).
int plat_boost_thread(const char *name);
void plat_set_boost(int prio);                    // the console's priority for that (256 highest .. 767 lowest; 700 default)

// ---- the console's picture and sound
typedef struct cap cap;
// Opens video (H.264, Annex B, the size from cfg->capture_height) and game audio. 0 or < 0.
int cap_open(cap **out, const wup_config *cfg);
// Nonblocking: > 0 bytes of one access unit (parameter sets in front of every IDR), 0 none yet, < 0 the capture is gone.
int cap_read_video(cap *c, uint8_t *dst, size_t capacity, int *idr);
// Nonblocking: frames of interleaved float stereo at 48 kHz, 0 none yet, < 0 no audio (video goes on).
int cap_read_audio(cap *c, float *lr, int max_frames);
void cap_request_keyframe(cap *c);
// The DualSense haptics a game plays (PS5 games mostly use these, not the classic motors) as a rumble level now,
// 0..255; < 0: no haptics channel. Call it often (every ~10 ms): it reads what has come in.
int cap_haptic_level(cap *c);
// The size the capture really delivers (after the console's fallbacks), for the log.
void cap_describe(cap *c, char *out, size_t n);
void cap_close(cap *c);

// ---- the virtual DualSense
// ScePadButton bits (the same as ProsperoSunshine's ps_pad_button).
enum {
    VP_CREATE = 0x1, VP_L3 = 0x2, VP_R3 = 0x4, VP_OPTIONS = 0x8,
    VP_UP = 0x10, VP_RIGHT = 0x20, VP_DOWN = 0x40, VP_LEFT = 0x80,
    VP_L2 = 0x100, VP_R2 = 0x200, VP_L1 = 0x400, VP_R1 = 0x800,
    VP_TRIANGLE = 0x1000, VP_CIRCLE = 0x2000, VP_CROSS = 0x4000, VP_SQUARE = 0x8000,
    VP_PS = 0x10000, VP_TOUCHPAD = 0x100000
};
typedef struct {
    uint32_t buttons;
    uint8_t lx, ly, rx, ry;    // 0..255, 128 centre, y down positive
    uint8_t l2, r2;            // 0..255
    int touches;               // 0..2
    struct { uint8_t id; uint16_t x, y; } touch[2];   // x 0..1919, y 0..1079
    int motion;                // accel/gyro below are valid
    float accel[3];            // g, DualSense frame (x right, y up out of the face, z towards the player)
    float gyro[3];             // rad/s, same frame
} vpad_state;
typedef struct vpad vpad;
int vpad_open(vpad **out);
int vpad_send(vpad *p, const vpad_state *s);
// The game's rumble now: the stronger of the two motors, 0..255. < 0: not readable.
int vpad_rumble(vpad *p);
void vpad_close(vpad *p);

#endif
