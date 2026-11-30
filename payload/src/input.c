// SPDX-License-Identifier: GPL-3.0-or-later
#include "input.h"
#include <math.h>
#include <string.h>

#define WUPSTREAM_STICK_MAX 1100                       /* full tilt, measured (wupstream.h) */

void input_init(input_map *m)
{
    memset(m, 0, sizeof *m);
    motion_init(&m->motion);
}

// GamePad stick units (0 at rest, about +-1100 at full tilt, up positive) to the DualSense's 0..255 (down positive)
static uint8_t stick(int v, int invert, const wup_config *cfg)
{
    if (v > -cfg->stick_deadzone && v < cfg->stick_deadzone) return 128;
    float f = (float)(v - (v > 0 ? cfg->stick_deadzone : -cfg->stick_deadzone)) / (float)(WUPSTREAM_STICK_MAX - cfg->stick_deadzone);
    f *= cfg->stick_gain;
    if (invert) f = -f;
    int out = 128 + (int)lroundf(f * 127.0f);
    return (uint8_t)(out < 0 ? 0 : out > 255 ? 255 : out);
}

int input_translate(input_map *m, const wup_config *cfg, const wupstream_input_t *in, double now, vpad_state *out)
{
    memset(out, 0, sizeof *out);
    const uint32_t b = in->buttons;
    uint32_t o = 0;
    const int label = cfg->layout == LAYOUT_LABEL;
    if (b & WUPSTREAM_A) o |= label ? VP_CROSS : VP_CIRCLE;
    if (b & WUPSTREAM_B) o |= label ? VP_CIRCLE : VP_CROSS;
    if (b & WUPSTREAM_X) o |= label ? VP_SQUARE : VP_TRIANGLE;
    if (b & WUPSTREAM_Y) o |= label ? VP_TRIANGLE : VP_SQUARE;
    if (b & WUPSTREAM_UP) o |= VP_UP;
    if (b & WUPSTREAM_DOWN) o |= VP_DOWN;
    if (b & WUPSTREAM_LEFT) o |= VP_LEFT;
    if (b & WUPSTREAM_RIGHT) o |= VP_RIGHT;
    if (b & WUPSTREAM_L) o |= VP_L1;
    if (b & WUPSTREAM_R) o |= VP_R1;
    if (b & WUPSTREAM_ZL) { o |= VP_L2; out->l2 = 255; }
    if (b & WUPSTREAM_ZR) { o |= VP_R2; out->r2 = 255; }
    if (b & WUPSTREAM_PLUS) o |= VP_OPTIONS;
    if (b & WUPSTREAM_MINUS) o |= VP_CREATE;
    if (b & WUPSTREAM_HOME) o |= VP_PS;
    if (b & WUPSTREAM_TV) o |= VP_TOUCHPAD;
    if (b & WUPSTREAM_L3) o |= VP_L3;
    if (b & WUPSTREAM_R3) o |= VP_R3;
    out->buttons = o;
    out->lx = stick(in->lx, 0, cfg); out->ly = stick(in->ly, 1, cfg);
    out->rx = stick(in->rx, 0, cfg); out->ry = stick(in->ry, 1, cfg);

    // the touch screen as the touchpad, at the same place in the picture; one finger (the GamePad's screen is resistive)
    if (cfg->touch && in->touched) {
        if (!m->touch_down) { m->touch_down = 1; m->touch_id = (uint8_t)((m->touch_id + 1) & 0x7f); }
        out->touches = 1;
        out->touch[0].id = m->touch_id;
        out->touch[0].x = (uint16_t)(in->tx * 1920 / WUPSTREAM_W);
        out->touch[0].y = (uint16_t)(in->ty * 1080 / WUPSTREAM_H);
    } else m->touch_down = 0;

    // motion, once per input report (the report's first two bytes count them)
    const uint16_t seq = (uint16_t)(in->report[0] | in->report[1] << 8);
    const int fresh = seq != m->last_seq;
    if (fresh) {
        const float dt = m->last_report_t > 0 ? (float)(now - m->last_report_t) : 0.0f;
        m->last_seq = seq; m->last_report_t = now;
        motion_feed(&m->motion, in->accel, in->gyro, dt, m->accel, m->gyro);
    }
    memcpy(out->accel, m->accel, sizeof out->accel);   // (the last report's reading stays in effect until the next)
    memcpy(out->gyro, m->gyro, sizeof out->gyro);
    out->motion = cfg->motion;
    if (!cfg->motion) { memset(out->accel, 0, sizeof out->accel); out->accel[1] = 1.0f; memset(out->gyro, 0, sizeof out->gyro); }
    return fresh;
}

// The GamePad has one motor at one speed. pwm: the strength becomes how much of each 50 ms it runs (a light rumble
// is a buzz now and then, a strong one constant); on: it runs above the threshold.
int input_rumble(input_map *m, const wup_config *cfg, int level, double now)
{
    if (cfg->rumble == RUMBLE_OFF || level <= 0) return 0;
    if (cfg->rumble == RUMBLE_ON) return level >= cfg->rumble_threshold;
    if (level >= 200) return 1;
    if (level < 12) return 0;
    const double period = 0.050;
    if (now - m->pwm_t0 >= period) m->pwm_t0 = now - fmod(now - m->pwm_t0, period);
    const double duty = 0.25 + 0.75 * (level - 12) / (200.0 - 12);   // (below a quarter the motor never spins up)
    return now - m->pwm_t0 < period * duty;
}
