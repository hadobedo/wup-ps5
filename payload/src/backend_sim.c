// SPDX-License-Identifier: GPL-3.0-or-later
// Linux stand-in for the console, to try the GamePad side and the whole pipeline without a PS5:
//   capture: an H.264 Annex B file (sim_video), played at 60 fps and looped, through the same decoder, scaler and
//            GamePad encoder as on the console; or sim_pattern = on for a test picture (no decoder)
//   pad:     what the console would get, printed: buttons as they change, sticks, touch, motion twice a second
//   loops back so the GamePad's side can be checked by hand: holding Circle plays a tone on the GamePad, holding
//   Square rumbles at full strength and Triangle at half (rumble = pwm pulses it).
// Make a file:  ffmpeg -i any.mp4 -vf scale=960:540 -r 60 -c:v libx264 -bf 0 -g 120 -an clip.h264
#include "platform.h"
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static atomic_uint held;                                      // the buttons the "console" sees now (the loop-backs)

const char *plat_data_dir(void) { return "sim-data"; }

double plat_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + t.tv_nsec / 1e9;
}

int plat_boost_thread(const char *name) { (void)name; return 0; }   /* (Linux: left as it is) */
void plat_set_boost(int prio) { (void)prio; }

void plat_sleep_ms(int ms)
{
    struct timespec t = {ms / 1000, (long)(ms % 1000) * 1000000L};
    nanosleep(&t, NULL);
}

void plat_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[%9.3f] ", plat_now());
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

void plat_notify(const char *fmt, ...)
{
    char m[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(m, sizeof m, fmt, ap);
    va_end(ap);
    plat_log("NOTIFY: %s\n", m);
}

int plat_init(const char *argv0)
{
    (void)argv0;
    mkdir("sim-data", 0755);
    return 0;
}

// ---- capture: an H.264 file

struct cap {
    uint8_t *data;
    size_t size, pos;
    double next_t, tone_phase;
    int frame, need_key;
    char name[256];
};

int cap_open(cap **out, const wup_config *cfg)
{
    *out = NULL;
    if (!cfg->sim_video[0]) return -ENOENT;
    FILE *f = fopen(cfg->sim_video, "rb");
    if (!f) { plat_log("sim: cannot open %s\n", cfg->sim_video); return -errno; }
    cap *c = calloc(1, sizeof *c);
    fseek(f, 0, SEEK_END);
    c->size = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    c->data = malloc(c->size + 4);
    if (!c->data || fread(c->data, 1, c->size, f) != c->size) { fclose(f); free(c->data); free(c); return -EIO; }
    fclose(f);
    snprintf(c->name, sizeof c->name, "%s", cfg->sim_video);
    c->next_t = plat_now();
    *out = c;
    return 0;
}

// the next start code at or after i (its offset), or size
static size_t next_start(const cap *c, size_t i)
{
    for (; i + 3 <= c->size; i++)
        if (c->data[i] == 0 && c->data[i + 1] == 0 && (c->data[i + 2] == 1 || (i + 3 < c->size && c->data[i + 2] == 0 && c->data[i + 3] == 1)))
            return i;
    return c->size;
}
static int nal_at(const cap *c, size_t i, int *first_mb_zero)
{
    size_t h = i + (c->data[i + 2] == 1 ? 3 : 4);
    if (h + 1 >= c->size) return -1;
    *first_mb_zero = (c->data[h + 1] & 0x80) != 0;            // first_mb_in_slice ue(v) == 0 is a single 1 bit
    return c->data[h] & 0x1f;
}

int cap_read_video(cap *c, uint8_t *dst, size_t capacity, int *idr)
{
    const double now = plat_now();
    if (now < c->next_t) return 0;
    c->next_t = (now - c->next_t > 0.1 ? now : c->next_t) + 1.0 / 60;
    if (c->pos >= c->size) c->pos = 0;                         // (looped)
    // one access unit: NAL units up to the second slice that starts a picture (first_mb_in_slice 0), or an AUD
    size_t start = next_start(c, c->pos), i = start, end = c->size;
    int slices = 0;
    *idr = 0;
    while (i < c->size) {
        int first = 0;
        const int t = nal_at(c, i, &first);
        if (t < 0) break;
        if ((t == 1 || t == 5) && first && slices) { end = i; break; }
        if ((t == 9 || t == 7) && slices) { end = i; break; }
        if (t == 1 || t == 5) slices++;
        if (t == 5) *idr = 1;
        i = next_start(c, i + 3);
    }
    c->pos = end;
    size_t n = end - start;
    if (n > capacity) return 0;
    memcpy(dst, c->data + start, n);
    c->frame++;
    return (int)n;
}

int cap_read_audio(cap *c, float *lr, int max_frames)
{
    // 10 ms blocks in step with the clock: a 440 Hz tone while Circle is held, silence otherwise
    static double next = 0;
    const double now = plat_now();
    if (next == 0) next = now;
    if (now < next) return 0;
    next += 0.010;
    int n = 480 < max_frames ? 480 : max_frames;
    const int tone = (atomic_load(&held) & VP_CIRCLE) != 0;
    for (int i = 0; i < n; i++) {
        const float v = tone ? 0.2f * (float)sin(c->tone_phase) : 0.0f;
        c->tone_phase += 2 * M_PI * 440 / 48000;
        lr[2 * i] = lr[2 * i + 1] = v;
    }
    return n;
}

void cap_request_keyframe(cap *c) { (void)c; }
int cap_haptic_level(cap *c) { (void)c; return -1; }   // (a file's keyframes are where they are: decoding resumes at the next)

void cap_describe(cap *c, char *out, size_t n) { snprintf(out, n, "file %s", c->name); }

void cap_close(cap *c)
{
    if (!c) return;
    free(c->data);
    free(c);
}

// ---- the pad: printed

struct vpad {
    vpad_state last;
    double last_motion_log;
};

int vpad_open(vpad **out)
{
    *out = calloc(1, sizeof **out);
    plat_log("sim pad: opened (holding Circle: tone, Square: full rumble, Triangle: half rumble)\n");
    return *out ? 0 : -ENOMEM;
}

static void names(uint32_t b, char *out, size_t n)
{
    static const struct { uint32_t bit; const char *name; } t[] = {
        {VP_CROSS, "Cross"}, {VP_CIRCLE, "Circle"}, {VP_SQUARE, "Square"}, {VP_TRIANGLE, "Triangle"},
        {VP_L1, "L1"}, {VP_R1, "R1"}, {VP_L2, "L2"}, {VP_R2, "R2"}, {VP_L3, "L3"}, {VP_R3, "R3"},
        {VP_UP, "Up"}, {VP_DOWN, "Down"}, {VP_LEFT, "Left"}, {VP_RIGHT, "Right"},
        {VP_OPTIONS, "Options"}, {VP_CREATE, "Create"}, {VP_PS, "PS"}, {VP_TOUCHPAD, "Touchpad"}};
    out[0] = 0;
    for (size_t i = 0; i < sizeof t / sizeof *t; i++)
        if (b & t[i].bit) { strncat(out, t[i].name, n - strlen(out) - 1); strncat(out, " ", n - strlen(out) - 1); }
    if (!out[0]) snprintf(out, n, "(none)");
}

int vpad_send(vpad *p, const vpad_state *s)
{
    atomic_store(&held, s->buttons);
    if (s->buttons != p->last.buttons) { char b[256]; names(s->buttons, b, sizeof b); plat_log("pad: buttons %s\n", b); }
    if (s->lx != p->last.lx || s->ly != p->last.ly || s->rx != p->last.rx || s->ry != p->last.ry)
        if (abs(s->lx - p->last.lx) + abs(s->ly - p->last.ly) + abs(s->rx - p->last.rx) + abs(s->ry - p->last.ry) > 6)
            plat_log("pad: sticks L %3d,%3d  R %3d,%3d\n", s->lx, s->ly, s->rx, s->ry);
    if (s->touches && (!p->last.touches || abs(s->touch[0].x - p->last.touch[0].x) + abs(s->touch[0].y - p->last.touch[0].y) > 20))
        plat_log("pad: touch id %d at %d,%d\n", s->touch[0].id, s->touch[0].x, s->touch[0].y);
    const double now = plat_now();
    if (s->motion && now - p->last_motion_log > 0.5) {
        plat_log("pad: accel %+.2f %+.2f %+.2f g   gyro %+.2f %+.2f %+.2f rad/s\n", s->accel[0], s->accel[1], s->accel[2],
                 s->gyro[0], s->gyro[1], s->gyro[2]);
        p->last_motion_log = now;
    }
    p->last = *s;
    return 0;
}

int vpad_rumble(vpad *p)
{
    const uint32_t b = p->last.buttons;
    return b & VP_SQUARE ? 255 : b & VP_TRIANGLE ? 110 : 0;
}

void vpad_close(vpad *p)
{
    free(p);
    plat_log("sim pad: closed\n");
}
