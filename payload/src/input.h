// SPDX-License-Identifier: GPL-3.0-or-later
// The GamePad's controls as a DualSense:
//   A B X Y      -> Circle Cross Triangle Square (layout = position; layout = label: A Cross, B Circle, X Square, Y Triangle)
//   L R / ZL ZR  -> L1 R1 / L2 R2 (the GamePad's triggers are digital: fully pressed or not)
//   + / -        -> Options / Create        Home -> PS        TV -> touchpad click
//   sticks, L3, R3, D-pad as they are; the touch screen -> the touchpad (the same spot of the picture)
//   gyroscope and accelerometer -> the DualSense's motion sensors
#ifndef WUP_PS5_INPUT_H
#define WUP_PS5_INPUT_H
#include "config.h"
#include "motion.h"
#include "platform.h"
#include "wupstream.h"

typedef struct {
    motion_t motion;
    int touch_down;
    uint8_t touch_id;
    uint16_t last_seq;
    double last_report_t;
    float accel[3], gyro[3];   // the last report's, in g and rad/s
    double pwm_t0;
    int rumble_on;
} input_map;

void input_init(input_map *m);
// One reading of the GamePad. now: seconds (plat_now). Returns 1 when it was a new input report.
int input_translate(input_map *m, const wup_config *cfg, const wupstream_input_t *in, double now, vpad_state *out);
// The game's motor level (0..255) to the GamePad's one-speed motor, now: on or off.
int input_rumble(input_map *m, const wup_config *cfg, int level, double now);

#endif
