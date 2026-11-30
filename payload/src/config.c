// SPDX-License-Identifier: GPL-3.0-or-later
#include "config.h"
#include "platform.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void config_defaults(wup_config *c)
{
    memset(c, 0, sizeof *c);
    c->capture_height = 540;
    c->capture_kbps = 20000;
    c->scaler = SCALER_LANCZOS;
    c->pad_kbps = 16000;
    c->pad_crf = 15;
    c->pad_sync = 1;
    c->pad_buffer = 1;
    c->pad_lead_us = 3000;
    c->latency = LATENCY_SMOOTH;
    c->thread_priority = 400;
    c->layout = LAYOUT_POSITION;
    c->touch = 1;
    c->motion = 1;
    c->rumble = RUMBLE_PWM;
    c->rumble_threshold = 40;
    c->stick_deadzone = 40;
    c->stick_gain = 1.15f;
    c->audio = 1;
}

static int as_bool(const char *v) { return !strcmp(v, "1") || !strcmp(v, "yes") || !strcmp(v, "on") || !strcmp(v, "true"); }
static void copy(char *dst, size_t n, const char *v) { snprintf(dst, n, "%s", v); }

int config_set(wup_config *c, const char *k, const char *v)
{
    if (!strcmp(k, "capture_height")) {
        int h = atoi(v);
        c->capture_height = h <= 360 ? 360 : h <= 540 ? 540 : h <= 720 ? 720 : 1080;
    } else if (!strcmp(k, "capture_kbps")) c->capture_kbps = atoi(v);
    else if (!strcmp(k, "scaler")) c->scaler = !strcmp(v, "bilinear") ? SCALER_BILINEAR : !strcmp(v, "bicubic") ? SCALER_BICUBIC : SCALER_LANCZOS;
    else if (!strcmp(k, "pad_kbps")) c->pad_kbps = atoi(v);
    else if (!strcmp(k, "pad_crf")) c->pad_crf = (float)atof(v);
    else if (!strcmp(k, "pad_ip")) copy(c->pad_ip, sizeof c->pad_ip, v);
    else if (!strcmp(k, "pad_sync")) c->pad_sync = as_bool(v);
    else if (!strcmp(k, "latency")) { c->latency = !strcmp(v, "lowest") ? LATENCY_LOWEST : !strcmp(v, "smooth") ? LATENCY_SMOOTH : !strcmp(v, "sharp") ? LATENCY_SHARP : LATENCY_CUSTOM; config_latency_preset(c, c->latency); }
    else if (!strcmp(k, "thread_priority")) { int p = atoi(v); c->thread_priority = !strcmp(v, "off") ? 0 : p >= 256 && p <= 767 ? p : 400; }
    else if (!strcmp(k, "pad_encoder")) c->pad_encoder = !strcmp(v, "quality") ? 1 : !strcmp(v, "fastest") ? 2 : 0;
    else if (!strcmp(k, "pad_buffer")) { int b = atoi(v); c->pad_buffer = b < 0 ? 0 : b > 2 ? 2 : b; }
    else if (!strcmp(k, "pad_lead_us")) { int l = atoi(v); c->pad_lead_us = l < 500 ? 500 : l > 12000 ? 12000 : l; }
    else if (!strcmp(k, "layout")) c->layout = !strcmp(v, "label") || !strcmp(v, "nintendo") ? LAYOUT_LABEL : LAYOUT_POSITION;
    else if (!strcmp(k, "touch")) c->touch = as_bool(v);
    else if (!strcmp(k, "motion")) c->motion = as_bool(v);
    else if (!strcmp(k, "rumble")) c->rumble = !strcmp(v, "pwm") ? RUMBLE_PWM : as_bool(v) ? RUMBLE_ON : RUMBLE_OFF;
    else if (!strcmp(k, "rumble_threshold")) c->rumble_threshold = atoi(v);
    else if (!strcmp(k, "stick_deadzone")) c->stick_deadzone = atoi(v);
    else if (!strcmp(k, "stick_gain")) c->stick_gain = (float)atof(v);
    else if (!strcmp(k, "audio")) c->audio = as_bool(v);
    else if (!strcmp(k, "sim_pattern")) c->sim_pattern = as_bool(v);
    else if (!strcmp(k, "sim_slow_ms")) c->sim_slow_ms = atoi(v);
    else if (!strcmp(k, "sim_video")) copy(c->sim_video, sizeof c->sim_video, v);
    else if (!strcmp(k, "x264_extra")) copy(c->x264_extra, sizeof c->x264_extra, v);
    else return -1;
    return 0;
}

static const char default_file[] =
    "# wup-ps5 settings. Lines are \"key = value\"; delete this file to get the defaults back.\n"
    "\n"
    "# What the console's encoder captures: 360, 540, 720 or 1080. It is decoded and scaled to the GamePad's 854x480:\n"
    "# 540 fits busy games; 720 is sharper but busy scenes can be too much to decode; 1080 is. Some firmwares only take\n"
    "# 1080 (it falls back).\n"
    "capture_height = 540\n"
    "# The console's encoder. Its picture is only decoded here, so a high rate costs no Wi-Fi: below firmware 11 it sets\n"
    "# the quality (20000 and up: the finest the capture takes, QP 21/25; 8000: 27/31, blockier).\n"
    "capture_kbps = 20000\n"
    "# Down to the GamePad's 854x480: lanczos (sharpest), bicubic, bilinear (softest, cheapest)\n"
    "scaler = lanczos\n"
    "\n"
    "# The stream to the GamePad (up to 20000 kbit/s; a good link took 20000 without a loss). Lower crf = sharper.\n"
    "pad_kbps = 16000\n"
    "pad_crf = 15\n"
    "# Fixed GamePad address, if broadcast discovery does not work on your network (e.g. 192.168.x.y)\n"
    "pad_ip =\n"
    "\n"
    "# Latency. pad_sync moves the GamePad's own screen refresh into step with the console's frames (as a Wii U does with\n"
    "# its pad), so a frame waits no longer than pad_lead_us before it is shown. pad_buffer: frames kept waiting on the\n"
    "# pad as a cushion against Wi-Fi hiccups: 0 is the quickest (a late frame then costs a keyframe and a short stutter),\n"
    "# 1 adds 16.7 ms and rides most hiccups out, 2 is how it ran without pad_sync. Raise pad_lead_us (e.g. 5000) if\n"
    "# the status shows many repeats or fills.\n"
    "# latency (a preset of capture_height, pad_buffer, pad_lead_us, pad_kbps, pad_crf and pad_encoder, all Fast):\n"
    "#   smooth: 540p, 1 frame waiting on the pad, 16 Mbit/s, CRF 15\n"
    "#   lowest: 540p, none waiting, 7 ms lead, 14 Mbit/s, CRF 15 (a late frame shows the last picture once more\n"
    "#           instead of tearing: ~14 ms quicker)\n"
    "#   sharp:  720p (console quality 12000), 1 frame waiting, 18 Mbit/s, CRF 13: crisper, for lighter games; fast\n"
    "#           panning in a busy one can be too much to decode\n"
    "#   custom: the values in this file as they are.\n"
    "latency = smooth\n"
    "pad_sync = on\n"
    "pad_buffer = 1\n"
    "pad_lead_us = 3000\n"
    "\n"
    "# position: A=Circle B=Cross X=Triangle Y=Square (where they sit). label: A=Cross B=Circle X=Square Y=Triangle\n"
    "layout = position\n"
    "touch = on\n"
    "motion = on\n"
    "# off, on (motor on above rumble_threshold) or pwm (strength by pulsing the one-speed motor)\n"
    "rumble = pwm\n"
    "rumble_threshold = 40\n"
    "stick_deadzone = 40\n"
    "stick_gain = 1.15\n"
    "audio = on\n"
    "\n"
    "# The console's side: its video and sending threads' priority (256 highest .. 767 lowest, 700 normal; off: leave\n"
    "# them), and the GamePad encoder: fast (x264 superfast), quality (veryfast, ~1/3 slower) or fastest (no adaptive\n"
    "# quantisation: ~15% quicker, but gradients and dark areas band).\n"
    "thread_priority = 400\n"
    "pad_encoder = fast\n"
    "# More x264 settings for the GamePad stream, \"key=value:key=value\" (empty: none)\n"
    "x264_extra =\n";

void config_load(wup_config *c, const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        if ((f = fopen(path, "w"))) { fputs(default_file, f); fclose(f); plat_log("config: wrote defaults to %s\n", path); }
        return;
    }
    c->latency = LATENCY_CUSTOM;                          // (a file from before the presets keeps its own values)
    char line[768];
    while (fgets(line, sizeof line, f)) {
        char *s = line;
        while (isspace((unsigned char)*s)) s++;
        if (!*s || *s == '#') continue;
        char *eq = strchr(s, '=');
        if (!eq) continue;
        *eq = 0;
        char *k = s, *v = eq + 1, *e;
        for (e = eq - 1; e >= k && isspace((unsigned char)*e); e--) *e = 0;
        while (isspace((unsigned char)*v)) v++;
        for (e = v + strlen(v) - 1; e >= v && isspace((unsigned char)*e); e--) *e = 0;
        if (config_set(c, k, v)) plat_log("config: unknown key '%s' ignored\n", k);
    }
    fclose(f);
    config_latency_preset(c, c->latency);                 // (a preset wins over the lines it covers, wherever they are)
}

void config_latency_preset(wup_config *c, int preset)
{
    // (0.2.0: with the GamePad encoder on its own thread, decoding and encoding each have a refresh to themselves, so
    //  720p fits on 4.51 at busy scenes (decode + scale ~8 ms, encode ~5-8 ms on Fast). Not with room for sustained
    //  heavy ones at 20 Mbit/s on the Quality encoder: decode 13/25 ms, encode 15/19 ms (avg/worst), the decoder behind
    //  and the delay at its cap (measured on 4.51). Panning in a busy game, the console's 720p frames ran up to 268 KB
    //  (4.51 holds a QP, no rate: QP 21/25) and decoded in 16/30 ms: the decoder fell behind 29 times in 109 s on Fast;
    //  at QP 24/28 (capture_kbps 12000) still 12/23 ms. 540p at QP 21/25: 5.6/7.1 ms, locked, ~2% late. So: the Fast
    //  encoder, the GamePad stream a notch below its 20 Mbit/s, 540p, and only Sharp at 720p, at QP 24/28, for
    //  lighter games)
    if (preset != LATENCY_CUSTOM) { c->scaler = SCALER_LANCZOS; c->capture_kbps = 20000; c->pad_encoder = 0; }
    if (preset == LATENCY_SHARP) { c->capture_height = 720; c->capture_kbps = 12000; c->pad_buffer = 1; c->pad_lead_us = 3000; c->pad_kbps = 18000; c->pad_crf = 13; }
    if (preset == LATENCY_SMOOTH) { c->capture_height = 540; c->pad_buffer = 1; c->pad_lead_us = 3000; c->pad_kbps = 16000; c->pad_crf = 15; }
    if (preset == LATENCY_LOWEST) { c->capture_height = 540; c->pad_buffer = 0; c->pad_lead_us = 7000; c->pad_kbps = 14000; c->pad_crf = 15; }   /* (7 ms:
                                                         late frames 0.42/s against 0.86 at 5 and 0.36 at 9, measured on 4.51) */
}

int config_save(const wup_config *c, const char *path)
{
    static const char *const rumble[] = {"off", "on", "pwm"}, *const scaler[] = {"bilinear", "bicubic", "lanczos"};
    static const char *const latency[] = {"custom", "smooth", "lowest", "sharp"};
    char v[16][40];
    static const char *const encoders[] = {"fast", "quality", "fastest"};
    const char *keys[16] = {"capture_height", "capture_kbps", "scaler", "pad_kbps", "pad_crf", "pad_sync", "pad_buffer",
                            "pad_lead_us", "layout", "touch", "motion", "rumble", "stick_deadzone", "stick_gain", "latency",
                            "pad_encoder"};
    snprintf(v[0], 40, "%d", c->capture_height); snprintf(v[1], 40, "%d", c->capture_kbps);
    snprintf(v[2], 40, "%s", scaler[c->scaler % 3]); snprintf(v[3], 40, "%d", c->pad_kbps);
    snprintf(v[4], 40, "%g", c->pad_crf); snprintf(v[5], 40, "%s", c->pad_sync ? "on" : "off");
    snprintf(v[6], 40, "%d", c->pad_buffer); snprintf(v[7], 40, "%d", c->pad_lead_us);
    snprintf(v[8], 40, "%s", c->layout == LAYOUT_LABEL ? "label" : "position"); snprintf(v[9], 40, "%s", c->touch ? "on" : "off");
    snprintf(v[10], 40, "%s", c->motion ? "on" : "off"); snprintf(v[11], 40, "%s", rumble[c->rumble % 3]);
    snprintf(v[12], 40, "%d", c->stick_deadzone); snprintf(v[13], 40, "%.2f", c->stick_gain);
    snprintf(v[14], 40, "%s", latency[c->latency % 4]);
    snprintf(v[15], 40, "%s", encoders[c->pad_encoder % 3]);

    char *old = NULL; size_t len = 0;
    FILE *f = fopen(path, "r");
    if (f) {
        fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
        if (n > 0 && n < (1 << 20) && (old = malloc((size_t)n + 1))) { len = fread(old, 1, (size_t)n, f); old[len] = 0; }
        fclose(f);
    }
    char tmp[600];
    snprintf(tmp, sizeof tmp, "%s.new", path);
    FILE *o = fopen(tmp, "w");
    if (!o) { free(old); return -1; }
    int done[16] = {0};
    for (char *line = old, *next; line; line = next) {
        next = strchr(line, '\n');
        if (next) *next++ = 0; else if (!*line) break;            /* (blank lines kept; nothing after the last newline) */
        const char *s = line; while (isspace((unsigned char)*s)) s++;
        int k = -1;
        for (int i = 0; i < 16 && *s != '#'; i++) {
            size_t kl = strlen(keys[i]);
            if (!strncmp(s, keys[i], kl)) { const char *e = s + kl; while (*e == ' ' || *e == '\t') e++; if (*e == '=') { k = i; break; } }
        }
        if (k >= 0) { fprintf(o, "%s = %s\n", keys[k], v[k]); done[k] = 1; } else fprintf(o, "%s\n", line);
    }
    for (int i = 0; i < 16; i++) if (!done[i]) fprintf(o, "%s = %s\n", keys[i], v[i]);
    free(old);
    if (fclose(o)) return -1;
    return rename(tmp, path) ? -1 : 0;
}
