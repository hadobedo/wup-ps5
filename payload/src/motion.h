// SPDX-License-Identifier: MPL-2.0
// The Wii U GamePad's raw motion sensors in the DualSense's frame: x right, y up out of the face, z towards the player;
// accelerometer in g (resting flat: 0, 1, 0), gyroscope in rad/s. This is SDL's sensor frame, which the PS5's virtual
// pad takes unchanged (ProsperoSunshine docs/re/pad-input.md: Chiaki and Moonlight pass SDL's values through).
#ifndef WUP_PS5_MOTION_H
#define WUP_PS5_MOTION_H
#include <stdint.h>

typedef struct {
    float m[9];        // raw gyro -> rad/s in the frame above, row major
    int valid;
} motion_cal;

typedef struct {
    motion_cal cal;
    int cal_changed;
    float bias[3];     // the gyro's offset at rest, raw units
    float rest_t, rest_sum[3]; int rest_n;
    float last_raw[3];
    // calibration (see motion.c)
    float smooth_a[3], smooth_r[3], win_start_a[3];
    double win_r[3];
    float win_t, win_min_mag, win_max_mag;
    int have_prev;
    double ata[81], atb[9];
    uint32_t samples, last_solve;
    float last_snap[9], last_scale;
    int agree;
} motion_t;

void motion_init(motion_t *m);
// One input report: raw values as wupstream_input gives them, dt in seconds since the last report.
void motion_feed(motion_t *m, const int accel_raw[3], const int gyro_raw[3], float dt, float accel_g[3], float gyro_rad[3]);
// The calibration as text ("9 numbers"), and back. load: 0 when it was read.
int motion_cal_load(motion_t *m, const char *path);
void motion_cal_save(const motion_t *m, const char *path);

#endif
