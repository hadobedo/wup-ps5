// SPDX-License-Identifier: GPL-3.0-or-later
#include "overlay.h"
#include "font_data.h"
#include "platform.h"
#include "wupstream.h"
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#define W WUPSTREAM_W
#define H WUPSTREAM_H
#define PANEL 330                       // its width
#define PAD 16
#define LH 22                           // a line
#define SLIDE 0.15                      // s, in and out
#define COMBO (WUPSTREAM_L3 | WUPSTREAM_R3 | WUPSTREAM_ZL | WUPSTREAM_ZR)

enum { I_SIZE, I_CQ, I_PKBPS, I_CRF, I_SCALER, I_SYNC, I_BUF, I_LEAD, I_LAYOUT, I_DZ, I_GAIN, I_RUMBLE, I_MOTION, I_TOUCH,
       I_SAVE, I_CLOSE, I_PRESET, I_GYRO, I_ENC };
static const struct { int id; const char *text; } rows[] = {
    {-1, "Picture"}, {I_SIZE, "Capture size"}, {I_CQ, "Console quality"}, {I_PKBPS, "GamePad bitrate"},
    {I_CRF, "GamePad quality"}, {I_ENC, "Encoder"}, {I_SCALER, "Scaling"},
    {-1, "Latency"}, {I_PRESET, "Preset"}, {I_BUF, "Buffer"}, {I_LEAD, "Frame lead"},   /* (screen sync: config.ini only,
                                                         pad_sync; off it undoes everything here, and a stray toggle did) */
    {-1, "Controls"}, {I_LAYOUT, "Face buttons"}, {I_DZ, "Stick deadzone"}, {I_GAIN, "Stick reach"}, {I_RUMBLE, "Rumble"},
    {I_MOTION, "Motion"}, {I_GYRO, "Gyro"}, {I_TOUCH, "Touch screen"},
    {-1, ""}, {I_SAVE, "Save as default"}, {I_CLOSE, "Close"},
};
#define NROWS (int)(sizeof rows / sizeof rows[0])

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static wup_config *cfg;
static char path[600], info[2][96], note[64];
static int open_, sel = 1, top, swallow, combo_done, chg_quality, chg_sync, chg_capture, chg_gyro, chg_encoder, gyro_state;
static double t_toggle = -1, combo_since, repeat_at, note_until, capture_due;
static uint32_t prev;

void overlay_init(wup_config *c, const char *p)
{
    pthread_mutex_lock(&mu);
    cfg = c;
    snprintf(path, sizeof path, "%s", p);
    pthread_mutex_unlock(&mu);
}

void overlay_set_gyro(int state) { pthread_mutex_lock(&mu); gyro_state = state; pthread_mutex_unlock(&mu); }

void overlay_set_info(const char *a, const char *b)
{
    pthread_mutex_lock(&mu);
    snprintf(info[0], sizeof info[0], "%s", a ? a : "");
    snprintf(info[1], sizeof info[1], "%s", b ? b : "");
    pthread_mutex_unlock(&mu);
}

// how far it is out: 0 hidden .. 1 fully shown (eased)
static double shown(double now)
{
    if (t_toggle < 0) return 0;
    double f = (now - t_toggle) / SLIDE;
    f = f < 0 ? 0 : f > 1 ? 1 : f;
    if (!open_) f = 1 - f;
    return 1 - (1 - f) * (1 - f) * (1 - f);
}
int overlay_visible(double now) { pthread_mutex_lock(&mu); int v = shown(now) > 0; pthread_mutex_unlock(&mu); return v; }

static int step_list(int v, const int *list, int n, int dir)
{
    int i = 0;
    for (int k = 0; k < n; k++) if (list[k] == v) i = k;
    i += dir;
    return list[i < 0 ? 0 : i >= n ? n - 1 : i];
}
static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static void change_value(int id, int dir, double now);
// A press that leaves the value as it was (held against the end of a row) changes nothing: before, each repeat of a held
// press opened the GamePad encoder again (a keyframe every 80 ms, 22 in a row on 2026-11-30, and the pad went down)
static void change(int id, int dir, double now)
{
    wup_config before; memcpy(&before, cfg, sizeof before);
    const int q = chg_quality, sy = chg_sync, ca = chg_capture, en = chg_encoder; const double due = capture_due;
    change_value(id, dir, now);
    if (id != I_GYRO && !memcmp(&before, cfg, sizeof before)) {
        chg_quality = q; chg_sync = sy; chg_capture = ca; chg_encoder = en; capture_due = due;
    }
}
static void change_value(int id, int dir, double now)
{
    static const int sizes[] = {360, 540, 720, 1080}, cq[] = {8000, 12000, 20000}, scalers[] = {SCALER_LANCZOS, SCALER_BICUBIC, SCALER_BILINEAR};
    switch (id) {
    case I_SIZE: cfg->capture_height = step_list(cfg->capture_height, sizes, 4, dir); chg_capture = 1; capture_due = now + 0.8; cfg->latency = LATENCY_CUSTOM; break;
    case I_CQ: cfg->capture_kbps = step_list(cfg->capture_kbps, cq, 3, dir); chg_capture = 1; capture_due = now + 0.8; cfg->latency = LATENCY_CUSTOM; break;
    case I_PRESET:                                          // (smooth <-> lowest; custom comes from changing the values)
        {   // (smooth -> lowest -> sharp; custom comes from changing the values)
            static const int order[] = {LATENCY_SMOOTH, LATENCY_LOWEST, LATENCY_SHARP};
            int i = 0;
            for (int k = 0; k < 3; k++) if (order[k] == cfg->latency) i = k;
            cfg->latency = order[(i + (dir > 0 ? 1 : 2)) % 3];
        }
        {   const int enc = cfg->pad_encoder;
            config_latency_preset(cfg, cfg->latency); chg_sync = chg_quality = 1; chg_capture = 1; capture_due = now + 0.8;
            if (cfg->pad_encoder != enc) chg_encoder = 1;     // (the presets set the encoder too: Fast)
        }
        break;
    case I_PKBPS: cfg->pad_kbps = clampi(cfg->pad_kbps / 1000 * 1000 + 1000 * dir, 4000, 20000); chg_quality = 1; cfg->latency = LATENCY_CUSTOM; break;
    case I_CRF: cfg->pad_crf = (float)clampi((int)(cfg->pad_crf + 0.5f) - dir, 10, 28); chg_quality = 1; cfg->latency = LATENCY_CUSTOM; break;   // (right: sharper)
    case I_SCALER: cfg->scaler = step_list(cfg->scaler, scalers, 3, dir); cfg->latency = LATENCY_CUSTOM; break;
    case I_ENC: { static const int order[] = {2, 0, 1};        // (fastest, fast, quality: left to right)
        cfg->pad_encoder = step_list(cfg->pad_encoder, order, 3, dir); chg_encoder = 1; cfg->latency = LATENCY_CUSTOM; break; }
    case I_SYNC: cfg->pad_sync = !cfg->pad_sync; chg_sync = 1; break;
    case I_BUF: cfg->pad_buffer = clampi(cfg->pad_buffer + dir, 0, 2); chg_sync = 1; cfg->latency = LATENCY_CUSTOM; break;
    case I_LEAD: cfg->pad_lead_us = clampi(cfg->pad_lead_us + 500 * dir, 1000, 8000); chg_sync = 1; cfg->latency = LATENCY_CUSTOM; break;
    case I_LAYOUT: cfg->layout = cfg->layout == LAYOUT_LABEL ? LAYOUT_POSITION : LAYOUT_LABEL; break;
    case I_DZ: cfg->stick_deadzone = clampi(cfg->stick_deadzone + 10 * dir, 0, 200); break;
    case I_GAIN: { int g = (int)(cfg->stick_gain * 100 + 0.5f) + 5 * dir; cfg->stick_gain = clampi(g, 100, 140) / 100.0f; break; }
    case I_RUMBLE: cfg->rumble = clampi(cfg->rumble + dir, RUMBLE_OFF, RUMBLE_PWM); break;
    case I_MOTION: cfg->motion = !cfg->motion; break;
    case I_TOUCH: cfg->touch = !cfg->touch; break;
    case I_GYRO:                                            // (start a new calibration: turn the GamePad around)
        chg_gyro = 1; gyro_state = 2;
        snprintf(note, sizeof note, "Turn the GamePad around in all directions");
        note_until = now + 8;
        break;
    default: break;
    }
}

static void value(int id, char *out, size_t n)
{
    static const char *const rumble[] = {"Off", "On", "Pulsed"}, *const scaler[] = {"Bilinear", "Bicubic", "Lanczos"};
    switch (id) {
    case I_SIZE: snprintf(out, n, "%dp", cfg->capture_height); break;
    case I_CQ: snprintf(out, n, "%s", cfg->capture_kbps >= 20000 ? "Best" : cfg->capture_kbps >= 12000 ? "High" : "Standard"); break;
    case I_PKBPS: snprintf(out, n, "%d Mbit/s", cfg->pad_kbps / 1000); break;
    case I_CRF: snprintf(out, n, "CRF %d", (int)(cfg->pad_crf + 0.5f)); break;   // (right: lower, sharper)
    case I_SCALER: snprintf(out, n, "%s", scaler[cfg->scaler % 3]); break;
    case I_ENC: snprintf(out, n, "%s", cfg->pad_encoder == 1 ? "Quality" : cfg->pad_encoder == 2 ? "Fastest" : "Fast"); break;
    case I_PRESET: snprintf(out, n, "%s", cfg->latency == LATENCY_LOWEST ? "Lowest latency" : cfg->latency == LATENCY_SMOOTH ? "Smooth"
                                         : cfg->latency == LATENCY_SHARP ? "Sharp" : "Custom"); break;
    case I_SYNC: snprintf(out, n, "%s", cfg->pad_sync ? "On" : "Off"); break;
    case I_BUF: snprintf(out, n, "%d frame%s", cfg->pad_buffer, cfg->pad_buffer == 1 ? "" : "s"); break;
    case I_LEAD: snprintf(out, n, "%.1f ms", cfg->pad_lead_us / 1000.0); break;
    case I_LAYOUT: snprintf(out, n, "%s", cfg->layout == LAYOUT_LABEL ? "By label" : "By position"); break;
    case I_DZ: snprintf(out, n, "%d", cfg->stick_deadzone); break;
    case I_GAIN: snprintf(out, n, "%.2fx", cfg->stick_gain); break;
    case I_RUMBLE: snprintf(out, n, "%s", rumble[cfg->rumble % 3]); break;
    case I_MOTION: snprintf(out, n, "%s", cfg->motion ? "On" : "Off"); break;
    case I_TOUCH: snprintf(out, n, "%s", cfg->touch ? "On" : "Off"); break;
    case I_GYRO: snprintf(out, n, "%s", gyro_state == 2 ? "Calibrating..." : gyro_state ? "Calibrated (A: redo)" : "Default (A: calibrate)"); break;
    default: out[0] = 0;
    }
}

static void toggle(double now)
{
    const double f = shown(now);
    open_ = !open_;
    t_toggle = now - (1 - f) * SLIDE;                         // (turning round mid-slide goes on from where it is)
    if (!open_) swallow = 1;
}

static void move(int dir)
{
    int s = sel;
    do { s += dir; } while (s >= 0 && s < NROWS && rows[s].id < 0);
    if (s >= 0 && s < NROWS) sel = s;
}

int overlay_input(uint32_t b, double now)
{
    pthread_mutex_lock(&mu);
    if (!cfg) { pthread_mutex_unlock(&mu); return 0; }
    if ((b & COMBO) == COMBO) {
        if (!combo_since) combo_since = now;
        else if (!combo_done && now - combo_since >= 0.5) { toggle(now); combo_done = 1; }
    } else combo_since = 0, combo_done = 0;
    const uint32_t pressed = b & ~prev, dirs = WUPSTREAM_UP | WUPSTREAM_DOWN | WUPSTREAM_LEFT | WUPSTREAM_RIGHT;
    if (open_ && !combo_done) {
        uint32_t act = pressed;
        if (pressed & dirs) repeat_at = now + 0.35;           // a direction held: again after 0.35 s, then every 0.08 s
        else if ((b & dirs) && now >= repeat_at) { act |= b & dirs; repeat_at = now + 0.08; }
        if (act & WUPSTREAM_UP) move(-1);
        if (act & WUPSTREAM_DOWN) move(1);
        if (act & (WUPSTREAM_LEFT | WUPSTREAM_RIGHT)) change(rows[sel].id, act & WUPSTREAM_RIGHT ? 1 : -1, now);
        if (pressed & WUPSTREAM_A) {
            if (rows[sel].id == I_SAVE) {
                const int rc = config_save(cfg, path);
                snprintf(note, sizeof note, rc ? "Could not save config.ini" : "Saved as the default");
                note_until = now + 2.5;
                plat_log("overlay: settings %s\n", rc ? "not saved" : "saved to config.ini");
            } else if (rows[sel].id == I_CLOSE) toggle(now);
            else change(rows[sel].id, 1, now);
        }
        if (pressed & WUPSTREAM_B) toggle(now);
    }
    prev = b;
    if (!open_ && swallow && !b) swallow = 0;                 // (after closing: nothing to the console until all are let go)
    const int mine = open_ || swallow;
    pthread_mutex_unlock(&mu);
    return mine;
}

void overlay_take_changes(overlay_changes *out, double now)
{
    pthread_mutex_lock(&mu);
    out->quality = chg_quality; out->sync = chg_sync; out->gyro = chg_gyro; chg_gyro = 0;
    out->encoder = chg_encoder; chg_encoder = 0;
    out->capture = chg_capture && now >= capture_due;        // (a capture reopens: only once the choice has settled)
    chg_quality = chg_sync = 0;
    if (out->capture) chg_capture = 0;
    pthread_mutex_unlock(&mu);
}

// ---- drawing into the I420 picture

typedef struct { uint8_t *y, *u, *v; int sy, su, sv, x0; } canvas;
static void rgb(int r, int g, int b, int *Y, int *U, int *V)
{
    *Y = 16 + ((66 * r + 129 * g + 25 * b + 128) >> 8);
    *U = 128 + ((-38 * r - 74 * g + 112 * b + 128) >> 8);
    *V = 128 + ((112 * r - 94 * g - 18 * b + 128) >> 8);
}
// a rectangle of colour r,g,b at alpha 0..256 (chroma at half resolution)
static void fill(canvas *c, int x, int y, int w, int h, int r, int g, int b, int a)
{
    int Y, U, V; rgb(r, g, b, &Y, &U, &V);
    if (x < c->x0) { w -= c->x0 - x; x = c->x0; }
    if (x + w > W) w = W - x;
    if (y < 0) { h += y; y = 0; }
    if (y + h > H) h = H - y;
    if (w <= 0 || h <= 0) return;
    for (int j = y; j < y + h; j++) {
        uint8_t *p = c->y + j * c->sy + x;
        for (int i = 0; i < w; i++) p[i] = (uint8_t)(p[i] + (((Y - p[i]) * a) >> 8));
    }
    for (int j = y / 2; j < (y + h + 1) / 2; j++) {
        uint8_t *pu = c->u + j * c->su + x / 2, *pv = c->v + j * c->sv + x / 2;
        for (int i = 0; i < (w + 1) / 2 && x / 2 + i < W / 2; i++) {
            pu[i] = (uint8_t)(pu[i] + (((U - pu[i]) * a) >> 8));
            pv[i] = (uint8_t)(pv[i] + (((V - pv[i]) * a) >> 8));
        }
    }
}
static int text_w(const char *s)
{
    int w = 0;
    for (; *s; s++) if (*s >= 32 && *s < 127) w += font_glyph[*s - 32].adv;
    return w;
}
// s cut to fit `width` px ("..." at its end when cut)
static const char *fitted(const char *s, int width, char *buf, size_t n)
{
    if (text_w(s) <= width) return s;
    size_t k = strlen(s);
    if (k >= n) k = n - 1;
    memcpy(buf, s, k); buf[k] = 0;
    while (k > 0 && text_w(buf) + text_w("...") > width) buf[--k] = 0;
    snprintf(buf + k, n - k, "...");
    return buf;
}
// text in luma Y (235 white), its line's top at `top`
static void text(canvas *c, int x, int top, const char *s, int Y)
{
    for (; *s; s++) {
        if (*s < 32 || *s >= 127) continue;
        const int k = *s - 32;
        const unsigned char *g = font_bits + font_glyph[k].off;
        for (int j = 0; j < font_glyph[k].h; j++) {
            const int py = top + font_glyph[k].y + j;
            if (py < 0 || py >= H) continue;
            uint8_t *row = c->y + py * c->sy;
            for (int i = 0; i < font_glyph[k].w; i++) {
                const int px = x + font_glyph[k].x + i, a = g[j * font_glyph[k].w + i];
                if (px < c->x0 || px >= W || !a) continue;
                row[px] = (uint8_t)(row[px] + (((Y - row[px]) * a) >> 8));
            }
        }
        x += font_glyph[k].adv;
    }
}

void overlay_draw(uint8_t *const planes[3], const int strides[3], double now)
{
    pthread_mutex_lock(&mu);
    const double f = cfg ? shown(now) : 0;
    if (f <= 0) { pthread_mutex_unlock(&mu); return; }
    canvas c = {planes[0], planes[1], planes[2], strides[0], strides[1], strides[2], 0};
    const int x = W - (int)(PANEL * f + 0.5);
    c.x0 = x;
    fill(&c, x, 0, PANEL, H, 10, 12, 20, 238);                // the panel: the picture behind it only just showing
    fill(&c, x, 0, 2, H, 70, 120, 230, 256);                  // (its edge)
    const int L = x + PAD, R = W - PAD;
    text(&c, L, 8, "Settings", 235);
    text(&c, R - text_w("wup-ps5 " WUP_PS5_VERSION), 8, "wup-ps5 " WUP_PS5_VERSION, 150);
    char fit[96];
    text(&c, L, 8 + LH, fitted(info[0], R - L, fit, sizeof fit), 170);
    text(&c, L, 8 + 2 * LH, fitted(info[1], R - L, fit, sizeof fit), 170);
    fill(&c, L, 8 + 3 * LH + 2, R - L, 1, 120, 130, 160, 140);
    const int list_y = 8 + 3 * LH + 8, footer_y = H - LH - 8, visible = (footer_y - list_y) / LH;
    if (sel < top + 1) top = sel - 1 < 0 ? 0 : sel - 1;       // (the selection kept in view, its section above it)
    if (sel >= top + visible) top = sel - visible + 1;
    for (int i = top; i < NROWS && i < top + visible; i++) {
        const int y = list_y + (i - top) * LH;
        if (rows[i].id < 0) { text(&c, L, y, rows[i].text, 120); continue; }
        if (i == sel) fill(&c, x + 6, y, PANEL - 12, LH, 40, 100, 210, 220);
        text(&c, L + 10, y, rows[i].text, 235);
        char v[48], shownv[56];
        value(rows[i].id, v, sizeof v);
        if (v[0]) {
            snprintf(shownv, sizeof shownv, i == sel ? "< %s >" : "%s", v);
            text(&c, R - text_w(shownv), y, shownv, i == sel ? 235 : 190);
        }
    }
    text(&c, L, footer_y, now < note_until ? note : "D-pad: choose, change   A   B: close", now < note_until ? 235 : 140);
    pthread_mutex_unlock(&mu);
}
