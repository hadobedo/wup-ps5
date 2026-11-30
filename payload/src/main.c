// SPDX-License-Identifier: GPL-3.0-or-later
// wup-ps5: the Wii U GamePad as the PS5's screen and controller.
//
// Runs on the console as a payload (send wup-ps5.elf to the ELF loader, port 9021) and stays resident: it waits for a
// GamePad running the wup-ps5 app (wup-homebrew), and while one is connected:
//   picture + sound  console capture -> GamePad (stream.c)
//   controls         GamePad -> a virtual DualSense on the console, with touchpad and motion (input.c)
//   rumble           the game's motors -> the GamePad's motor
// When the GamePad goes (Home held on it, out of range, switched off) the virtual controller is removed and it waits
// for the next one.
//
// TCP port 50002 (the console's address): "status" prints what it is doing, "quit" ends the payload. A second copy
// sent while one runs finds the port taken and ends at once.
#include "config.h"
#include "input.h"
#include "platform.h"
#include "stream.h"
#include "overlay.h"
#include "wupstream.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define APP_TAG "PS5M"            // the GamePad app's tag (gamepad/app.h): it and this program stream only to each other
#define CONTROL_PORT 50002
#define VERSION WUP_PS5_VERSION

static atomic_int quit_all;
static wup_config cfg;
static pthread_mutex_t status_mu = PTHREAD_MUTEX_INITIALIZER;
static char status_line[1600] = "starting";

static void set_status(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void set_status(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    pthread_mutex_lock(&status_mu);
    vsnprintf(status_line, sizeof status_line, fmt, ap);
    pthread_mutex_unlock(&status_mu);
    va_end(ap);
}

// ---- the control port (and the "one copy only" lock)
#include "build_id.h"                                  // (BUILD_HASH: of every source the payload is built from)
#define BUILD_ID WUP_PS5_VERSION " " BUILD_HASH               // (tells a copy sent again from a new build)
static int control_sock = -1;
// a command to the copy that already runs (on this console), its reply in out; 0, or < 0: none answers
static int control_ask(const char *cmd, char *out, size_t n)
{
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET; a.sin_port = htons(CONTROL_PORT); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(s, (struct sockaddr *)&a, sizeof a)) { close(s); return -1; }
    send(s, cmd, strlen(cmd), 0);
    const ssize_t r = recv(s, out, n - 1, 0);
    close(s);
    out[r > 0 ? r : 0] = 0;
    return r > 0 ? 0 : -1;
}
static int control_bind(void)
{
    control_sock = socket(AF_INET, SOCK_STREAM, 0);
    if (control_sock < 0) return -1;
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_port = htons(CONTROL_PORT);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    int one = 1;
    setsockopt(control_sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (bind(control_sock, (struct sockaddr *)&a, sizeof a) || listen(control_sock, 2)) { close(control_sock); control_sock = -1; return -1; }
    return 0;
}
// "set <key> <value>" (pad_crf, pad_kbps, capture_kbps, pad_lead_us, pad_buffer, capture_height, scaler 0-2): applied by
// the running session (for trying settings
// without a restart; config.ini is not changed)
static atomic_int set_crf_x100, set_pad_kbps, set_capture_kbps, set_lead, set_buffer, set_height, set_scaler, set_encoder;
static void *control_main(void *arg)
{
    (void)arg;
    while (!atomic_load(&quit_all)) {
        int c = accept(control_sock, NULL, NULL);
        if (c < 0) { plat_sleep_ms(100); continue; }
        char cmd[64] = {0};
        const ssize_t n = recv(c, cmd, sizeof cmd - 1, 0);
        char reply[1800];
        pthread_mutex_lock(&status_mu);
        char key[32] = {0}; double val = 0;
        if (n > 0 && !strncmp(cmd, "quit", 4)) { atomic_store(&quit_all, 1); snprintf(reply, sizeof reply, "wup-ps5: quitting\n"); }
        else if (n > 0 && !strncmp(cmd, "build", 5)) snprintf(reply, sizeof reply, "%s\n", BUILD_ID);
        else if (n > 0 && sscanf(cmd, "set %31s %lf", key, &val) == 2 && val >= 0) {
            if (!strcmp(key, "pad_crf")) atomic_store(&set_crf_x100, (int)(val * 100));
            else if (!strcmp(key, "pad_kbps")) atomic_store(&set_pad_kbps, (int)val);
            else if (!strcmp(key, "capture_kbps")) atomic_store(&set_capture_kbps, (int)val);
            else if (!strcmp(key, "pad_lead_us")) atomic_store(&set_lead, (int)val);
            else if (!strcmp(key, "pad_buffer")) atomic_store(&set_buffer, (int)val + 1);   /* (+1: 0 is a value) */
            else if (!strcmp(key, "capture_height")) atomic_store(&set_height, (int)val);
            else if (!strcmp(key, "scaler")) atomic_store(&set_scaler, (int)val + 1);       /* 0 bilinear, 1 bicubic, 2 lanczos */
            else if (!strcmp(key, "pad_encoder")) atomic_store(&set_encoder, (int)val + 1); /* 0 fast, 1 quality, 2 fastest */
            else key[0] = 0;
            snprintf(reply, sizeof reply, key[0] ? "wup-ps5: %s = %g from now on (config.ini unchanged)\n" : "wup-ps5: unknown setting\n", key, val);
            if (key[0]) plat_log("control: set %s %g\n", key, val);
        }
        else snprintf(reply, sizeof reply, "wup-ps5 " VERSION ": %s\n", status_line);
        pthread_mutex_unlock(&status_mu);
        send(c, reply, strlen(reply), 0);
        close(c);
    }
    return NULL;
}

// ---- one GamePad session
static void session(wupstream *w)
{
    char path[600];
    input_map map;
    input_init(&map);
    snprintf(path, sizeof path, "%s/gyro.cal", plat_data_dir());
    // (no calibration yet: it calibrates itself from the motion of normal play; the overlay's Gyro row starts it anew)
    const int calibrated = motion_cal_load(&map.motion, path) == 0;
    plat_log(calibrated ? "motion: gyro calibration loaded\n" : "motion: no gyro calibration yet: it calibrates itself while playing\n");
    overlay_set_gyro(calibrated);

    vpad *pad = NULL;
    if (vpad_open(&pad)) plat_notify("wup-ps5: no virtual controller (see %s/log.txt)", plat_data_dir());

    cap *c = NULL;
    double next_capture_try = 0;
    stream *st = NULL;
    char what[128] = "no picture";
    if (!cfg.sim_pattern) {
        if (cap_open(&c, &cfg) == 0) cap_describe(c, what, sizeof what);
        else { plat_notify("wup-ps5: no picture from the console (a PS VR or another stream may hold it); controller only"); next_capture_try = plat_now() + 5; }
    }
    if (stream_start(&st, c, w, &cfg)) { plat_log("session: stream did not start\n"); cap_close(c); vpad_close(pad); return; }
    plat_notify("wup-ps5: GamePad connected (%s)", what);

    double last_rumble_read = 0, last_status = 0, last_logged = 0, start = plat_now(), guard_until = 0;
    int last_trouble = -1, applied_buffer = cfg.pad_buffer;
    int rumble_level = 0, motor = 0;
    while (!atomic_load(&quit_all)) {
        wupstream_input_t in;
        if (wupstream_input(w, &in) < 0) break;                       // the GamePad is gone
        const double now = plat_now();
        vpad_state s;
        input_translate(&map, &cfg, &in, now, &s);
        if (overlay_input(in.buttons, now)) {                         // the settings overlay has the buttons: a controller at rest
            s.buttons = 0; s.lx = s.ly = s.rx = s.ry = 128; s.l2 = s.r2 = 0; s.touches = 0;
            if (s.motion) { memset(s.gyro, 0, sizeof s.gyro); }
        }
        if (pad) vpad_send(pad, &s);

        if (now - last_rumble_read >= 0.010) {                        // (Remote Play reads the motors every 10 ms too)
            const int r = pad ? vpad_rumble(pad) : 0;                 // the classic motors
            const int h = c ? cap_haptic_level(c) : 0;                // the DualSense haptics most PS5 games use instead
            rumble_level = r > h ? r : h;
            if (rumble_level < 0) rumble_level = 0;
            last_rumble_read = now;
        }
        const int on = input_rumble(&map, &cfg, rumble_level, now);
        if (on != motor) { wupstream_rumble(w, on); motor = on; }

        if (map.motion.cal_changed) {
            map.motion.cal_changed = 0;
            motion_cal_save(&map.motion, path);
            plat_notify("wup-ps5: GamePad gyro calibrated");
            overlay_set_gyro(1);
        }

        // the capture lost (a title switching the output mode, rest mode...): the still frame, and a new capture
        {   // the control port's "set", and what the settings overlay changed
            const int crf = atomic_exchange(&set_crf_x100, 0), kb = atomic_exchange(&set_pad_kbps, 0), ck = atomic_exchange(&set_capture_kbps, 0);
            if (crf) cfg.pad_crf = crf / 100.0f;
            if (kb) cfg.pad_kbps = kb;
            if (ck) cfg.capture_kbps = ck;
            const int ld = atomic_exchange(&set_lead, 0), bf = atomic_exchange(&set_buffer, 0), ht = atomic_exchange(&set_height, 0),
                      sc = atomic_exchange(&set_scaler, 0);
            if (ld) cfg.pad_lead_us = ld < 500 ? 500 : ld > 12000 ? 12000 : ld;
            if (bf) cfg.pad_buffer = bf - 1 > 2 ? 2 : bf - 1;
            if (sc) cfg.scaler = (sc - 1) % 3;
            if (ld || bf) { cfg.latency = LATENCY_CUSTOM; applied_buffer = -1; }   /* (applied just below) */
            if (ht || sc || crf || kb || ck) cfg.latency = LATENCY_CUSTOM;
            if (ht) cfg.capture_height = ht <= 360 ? 360 : ht <= 540 ? 540 : ht <= 720 ? 720 : 1080;
            overlay_changes oc;
            overlay_take_changes(&oc, now);
            if (oc.gyro) { motion_init(&map.motion); plat_log("motion: recalibrating the gyro (overlay)\n"); }
            const int en = atomic_exchange(&set_encoder, 0);
            if (en) { cfg.pad_encoder = (en - 1) % 3; oc.encoder = 1; }
            if (oc.encoder) {                                         // (a new x264 with that preset: one keyframe)
                const double t0 = plat_now();
                const int rc = wupstream_set_encoder(w, cfg.pad_encoder == 1 ? "veryfast" : "superfast", cfg.pad_encoder != 2);
                plat_log("encoder: %s%s (%.0f ms)\n", cfg.pad_encoder == 1 ? "quality" : cfg.pad_encoder == 2 ? "fastest" : "fast",
                         rc ? " (refused: kept the old one)" : "", (plat_now() - t0) * 1000);
            }
            if (crf || kb || oc.quality) wupstream_set_quality(w, cfg.pad_crf, cfg.pad_kbps);
            // "lowest" (no frame waiting on the pad): when the pad reports a decoder stall or a lost frame, a frame waits
            // there for the next 15 s, then none again (a busy stretch, a Wi-Fi hiccup)
            // (the pad's counts are looked at with the status, once a second, below)
            if (!(cfg.pad_buffer == 0 && cfg.pad_sync)) guard_until = 0;   // (the safety net: any preset with no frame waiting)
            if (guard_until && now >= guard_until) guard_until = 0;
            const int buffer = guard_until ? (cfg.pad_buffer > 1 ? cfg.pad_buffer : 1) : cfg.pad_buffer;
            if (oc.sync || ld || buffer != applied_buffer) { wupstream_set_sync(w, cfg.pad_sync, buffer, cfg.pad_lead_us); applied_buffer = buffer; }
            if ((ck || ht || oc.capture) && !cfg.sim_pattern) {             // (the console's encoder: opened again with it)
                stream_stop(st); st = NULL; cap_close(c); c = NULL; next_capture_try = now;
                if (stream_start(&st, NULL, w, &cfg)) break;
            }
        }
        if (st && c && stream_capture_lost(st)) {
            stream_stop(st); st = NULL;
            cap_close(c); c = NULL;
            next_capture_try = now + 1;
            if (stream_start(&st, NULL, w, &cfg)) break;
        }
        if (!c && !cfg.sim_pattern && next_capture_try && now >= next_capture_try) {
            cap *nc = NULL;
            if (cap_open(&nc, &cfg) == 0) {
                stream_stop(st); st = NULL;
                c = nc;
                cap_describe(c, what, sizeof what);
                plat_log("session: capture back (%s)\n", what);
                if (stream_start(&st, c, w, &cfg)) break;
                next_capture_try = 0;
            } else next_capture_try = now + 5;
        }

        if (now - last_status >= 1.0) {
            stream_stats ss = {0};
            if (st) stream_get_stats(st, &ss);
            wupstream_sync_t sy;
            wupstream_sync_info(w, &sy);
            if (cfg.pad_buffer == 0 && cfg.pad_sync) {                  // (no frame waiting on the pad: did it stumble? above)
                const int trouble = sy.pad[0] + sy.pad[1] + (sy.pad[4] > 1 ? sy.pad[4] - 1 : 0);   // (keyframes after the first: the
                                                                                                     // pad's decoder ran dry and stopped)
                if (trouble > last_trouble && last_trouble >= 0) {
                    if (!guard_until) plat_log("latency: the pad stumbled: a frame waits there for 15 s\n");
                    guard_until = now + 15;
                }
                last_trouble = trouble;
            }
            char sync[400];
            if (!cfg.pad_sync) snprintf(sync, sizeof sync, "off");
            else if (!sy.pad_sync) snprintf(sync, sizeof sync, "not supported by the GamePad app (an older ps5.wup?)");
            else snprintf(sync, sizeof sync, "%s, late frames %+d us from the aim, pad line %d, source %.3f Hz, buffer %d; "
                          "sent %lu dropped %lu filled %lu keyframes %lu; even sending %.1f ms after capture, %lu late",
                          sy.locked ? "locked" : "locking", sy.err_us, sy.field, sy.source_hz, cfg.pad_buffer, sy.sent, sy.dropped,
                          sy.filled, sy.keyframes, sy.pace_ms, sy.paced_late);
            set_status("GamePad connected %.0f s; capture %s; frames in %lu decoded %lu (%.1f ms) skipped %lu (fell behind %lu x, "
                       "queue peak %lu, biggest %.0f KB) errors %lu keyframes asked %lu; "
                       "audio packets %lu; rumble %d; gyro %s; screen sync %s; frames to the pad %.1f KB avg, %.1f max; "
                       "times (avg/worst ms): decode %.1f/%.1f, scale %.1f/%.1f, encode %.1f/%.1f; "
                       "pad: lost %d, decoder stalls %d, packets asked again %d, too big %d, keyframes %d, spare frames %d",
                       
                       now - start, c ? what : "none", ss.frames_in, ss.frames_decoded, ss.decode_ms, ss.frames_skipped, ss.overflows,
                       ss.queue_max, ss.au_max / 1024.0, ss.decode_errors,
                       ss.keyframes_asked, ss.audio_packets, rumble_level, map.motion.cal.valid ? "calibrated" : "default", sync,
                       sy.frame_kb_avg, sy.frame_kb_max, ss.dec_avg, ss.dec_max, ss.scale_avg, ss.scale_max, sy.enc_ms_avg, sy.enc_ms_max,
                       sy.pad[0], sy.pad[1], sy.pad[2], sy.pad[3], sy.pad[4], sy.pad[5]);
            {   char l1[96], l2[96];                                  // (the overlay's two status lines)
                char size[24] = "no picture";                         // (the capture's size: the first word of `what`)
                if (c) { snprintf(size, sizeof size, "%s", what); size[strcspn(size, " ")] = 0; }
                snprintf(l1, sizeof l1, "%s capture, %s%s", size, !cfg.pad_sync ? "screen sync off" : !sy.pad_sync ? "no screen sync" : sy.locked ? "screen in sync" : "syncing",
                         guard_until ? ", +1 frame" : "");
                snprintf(l2, sizeof l2, "delay %.1f ms, repeats %d, keyframes %d", sy.pace_ms, sy.pad[5], sy.pad[4]);
                overlay_set_info(l1, l2);
            }
            if (now - last_logged >= 30) {                            // (in the log too: what was going on before a problem)
                pthread_mutex_lock(&status_mu); plat_log("status: %s\n", status_line); pthread_mutex_unlock(&status_mu);
                last_logged = now;
            }
            last_status = now;
        }
        plat_sleep_ms(4);                                             // ~250 Hz; the GamePad reports ~180 times a second
    }
    if (motor) wupstream_rumble(w, 0);
    pthread_mutex_lock(&status_mu); plat_log("session end: %s\n", status_line); pthread_mutex_unlock(&status_mu);
    stream_stop(st);
    cap_close(c);
    vpad_close(pad);
    plat_notify("wup-ps5: GamePad disconnected");
}

static void boost(const char *name) { plat_boost_thread(name); }

int main(int argc, char **argv)
{
    if (plat_init(argv[0])) return 1;
    config_defaults(&cfg);
    char path[600];
    snprintf(path, sizeof path, "%s/config.ini", plat_data_dir());
    config_load(&cfg, path);
    for (int i = 1; i < argc; i++) {                                  // (the simulator: key=value on the command line)
        char kv[600];
        snprintf(kv, sizeof kv, "%s", argv[i]);
        char *eq = strchr(kv, '=');
        if (eq) { *eq = 0; if (config_set(&cfg, kv, eq + 1)) plat_log("unknown option %s\n", kv); }
    }
    // Sent while a copy runs: the same build stops it (send it once more to start it again); another build replaces it
    if (control_bind()) {
        char build[128] = "";
        control_ask("build\n", build, sizeof build);
        build[strcspn(build, "\n")] = 0;
        char bye[64];
        control_ask("quit\n", bye, sizeof bye);
        if (!strcmp(build, BUILD_ID)) { plat_notify("wup-ps5 stopped (send it again to start it)"); plat_log("sent again: stopped the running copy\n"); return 0; }
        plat_log("another build (%s) runs: replacing it\n", build[0] ? build : "unknown");
        int bound = 0;
        for (int i = 0; i < 100 && !(bound = !control_bind()); i++) plat_sleep_ms(100);   // (it lets go of the port within ~2 s)
        if (!bound) { plat_notify("wup-ps5: the running copy did not stop; try again"); return 0; }
        plat_notify("wup-ps5 " VERSION ": updated");
    }
    overlay_init(&cfg, path);
    plat_set_boost(cfg.thread_priority);
    pthread_t ct;
    pthread_create(&ct, NULL, control_main, NULL);
    pthread_detach(ct);

    plat_notify("wup-ps5 " VERSION ": open the PS5 app on the Wii U GamePad");
    wupstream_opts o = {cfg.pad_crf, cfg.pad_kbps, cfg.x264_extra, 0, cfg.pad_sync, cfg.pad_buffer, cfg.pad_lead_us,
                        cfg.thread_priority ? boost : NULL, cfg.pad_encoder == 1 ? "veryfast" : "superfast", cfg.pad_encoder != 2};
    while (!atomic_load(&quit_all)) {
        set_status("waiting for a GamePad");
        wupstream *w = wupstream_open_opts(cfg.pad_ip[0] ? cfg.pad_ip : NULL, 2000, APP_TAG, &o);
        if (!w) continue;
        session(w);
        wupstream_close(w);
    }
    plat_log("quit\n");
    shutdown(control_sock, SHUT_RDWR);
    close(control_sock);
    return 0;
}
