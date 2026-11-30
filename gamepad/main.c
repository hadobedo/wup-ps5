/* SPDX-License-Identifier: MPL-2.0
 * wup-ps5: wup-cemu's gamepad/main.c (github.com/ravensclawx/wup-cemu, MPL-2.0) with wup-ps5's tag (app.h) and changes
 * marked "wup-ps5": while a stream runs Home is the console's PS button, so leaving the app is Home and TV pressed
 * together (or B while nothing streams, as before); the screen kept in step with the console's frames (sync.h); its
 * own counts in the input reports; Minus on the waiting screen for the app's settings.
 *
 * wupstream: a computer's picture, sound and controls on the GamePad. The other side is libwupstream
 * (this repository's host/): a program there draws, the library encodes it for the pad's hardware
 * H.264 decoder and sends it here. This is wupstream's receiver (its pad/stream/stream.c) as a libwup app.
 *
 * Protocol (UDP, little endian). The pad listens on port 50000.
 *   pad -> broadcast:50001  'B' 2 0 0, then the app's tag (4 bytes)   every second while no computer is connected
 *   PC  -> pad   'H' 2 flags(1 = the microphone, 2 = the camera) light, then the tag  hello / keepalive (every 250 ms);
 *                light: the backlight 1..6 (0 = leave it), bit 6 = off, bit 7 = keep it
 *   The tag pairs a GamePad app with its own computer program: the melonDS app ("MLDS") streams only from wup-melonds,
 *   and wup-melonds connects only to it. WUP Stream itself is "WUPS", and takes version 1 too (no tag: 'B' 1 0 0,
 *   'H' 1 flags light).
 *                'V' flags(1 = keyframe) 0 0, u32 frame, u32 offset, u32 total, then <= 1400 bytes
 *                'A' 0 0 0, u32 seq, then 48 kHz 16-bit stereo PCM (a multiple of 16 bytes)
 *                'R' on(1)/off(0)                                 the rumble motor (said again with every frame while on)
 *                'Q'                                             the computer is done
 *                'K'                                             the camera's encoder again (a frame was lost)
 *   pad -> PC    'M' 0 0 0, u32 sample number, then the microphone: 16-bit mono 48 kHz
 *   pad -> PC    'C' run part parts, u32 frame, then <= 1024 bytes: the camera, encoded (640 x 480 H.264 slice data); run
 *                counts the encoder's starts, frame is the number within the run (0: a keyframe; every frame the
 *                encoder made is counted, sent or not: a gap is a lost frame, and only a new run repairs it)
 *   pad -> PC    'N' count 0 0, then count x {u32 frame, u16 packet (0xffff: all of it), u16 0}: send these again
 *   pad -> PC    'I' flags(1 = send a keyframe; bits 1-3: frames waiting for the decoder), u16 clock ticks (~1 us)
 *                since the screen's last refresh, u8 backlight (1..6, 0 = off), 0 0 0, the 128-byte input report
 *   wup-ps5's screen sync (sync.h): the hello's flags bit 2 asks for it, and the hello goes on with u32 the frames'
 *                period (ns; its class, 60 or 50 a second; 0 not known) and u16 the lead to keep (us); the pad then
 *                sets 'I' flags bit 4 (it syncs) and bit 5 (in step), and its 0 0 0 become s16 the late frames' lead
 *                against the aim (us, + later) and u8 its screen's last-line length / 5
 * Video is each frame's raw CABAC slice data, put together here from its packets and handed whole to the hardware
 * decoder (libwup's wup_video_*: the kernel's driver). While video plays the screen's memory is the decoder's: the
 * waiting screen is drawn again from scratch when a stream ends. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include "wup.h"
#include "wup_hw.h"                                   /* (hw_backlight_percent: the table's levels) */
#include "wupk.h"                                     /* (wup-ps5: the kernel's refresh count, for the spare frame) */

/* the app's tag and its words: a GamePad app for one emulator is this receiver with its own app.h beside it */
#if __has_include("app.h")
#include "app.h"
#endif
#ifndef STREAM_TAG
#define STREAM_TAG "WUPS"
#endif
#ifndef STREAM_WAIT
#define STREAM_WAIT "Waiting for a Stream"
#endif
#ifndef STREAM_HINT
#define STREAM_HINT "Start a wupstream program on a computer on this network"
#endif
#ifndef STREAM_APP
#define STREAM_APP "wupstream"
#endif
WUP_APP(STREAM_APP);
static int tag_ok(const unsigned char *h, unsigned len) {   /* a hello for this app: its tag, or (WUP Stream) version 1 */
    if (len >= 8 && h[1] >= 2) return !memcmp(h + 4, STREAM_TAG, 4);
    return !memcmp(STREAM_TAG, "WUPS", 4);
}
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32;
#define CLOCK   (*(volatile u32 *)0xf0000408u)                /* free-running, ~997.3 kHz */

static u32 ms_, last_clk, frac;
static u32 clock_ms(void) { u32 c = CLOCK; frac += c - last_clk; last_clk = c; ms_ += frac / 997; frac %= 997; return ms_; }

/* ---- the computer */
static int sock = -1;
static struct sockaddr_in peer_sa;
static u32 peer_on, last_ms, quiet_until, beacon_ms, in_ms, stat_ms;
static u16 in_seq;
static void send_to(const struct sockaddr_in *to, const void *d, u32 n) { sendto(sock, d, n, 0, (const struct sockaddr *)to, sizeof *to); }
static void send_peer(const void *d, u32 n) { if (peer_on) send_to(&peer_sa, d, n); }
static int send_peer_ok(const void *d, u32 n) {           /* 0, or < 0: not taken now (no room): try again later */
    return peer_on && sendto(sock, d, n, MSG_DONTWAIT, (const struct sockaddr *)&peer_sa, sizeof peer_sa) == (int)n ? 0 : -1;
}

#include "sync.h"                                      /* wup-ps5: the screen in step with the console's frames */

/* ---- video: whole frames to the hardware decoder (wup_video_frame). Every keyframe restarts it; after a lost or late
   frame only a keyframe goes on (wup_video_need_key); the kernel watches it for stalls. The screen stays dark until
   the decoder has taken 3 frames (no stale picture shown), then lights up. */
static u32 von, need_idr = 1, frames, shown, lit_at, lit_ms;
/* wup-ps5: the frames the decoder still has to show, counted here: +1 for each handed to it, -1 at each refresh (it
   takes exactly one then). Its own queue count reads empty near the end of a scan while it already holds the next frame,
   so it cannot say whether a spare is needed (one too many each time: a repeat and a picture left out, in a loop). */
static u32 q_frames, q_vb;
static void q_refreshes(void) {
    const u32 vb = *WUPK->vblanks;
    while (q_vb != vb) { if (q_frames) q_frames--; q_vb++; }
}
static u32 keys, lost, stalls, gap_max, poll_ms, full, t_start;   /* (counters, logged every 5 s) */
static int frame_done(const u8 *data, u32 len, int idr, u32 now) {   /* 0, or < 0: dropped */
    if (!idr && (need_idr || wup_video_need_key())) { need_idr = 1; return -1; }
    if (!shown) { gfx_brightness(0); if (wup_video_open()) return -1; shown = 1; lit_at = 0; }
    if (wup_video_frame(data, len, idr)) { need_idr = 1; if (von) stalls++; von = 0; return -1; }
    von = 1; need_idr = 0; frames++; if (idr) keys++;
    sync_frame(idr);
    q_refreshes();                                          /* (wup-ps5: one more for the decoder; a keyframe starts it afresh) */
    q_frames = idr ? 1 : q_frames + 1;
    if (shown == 1 && ++lit_at == 3) { shown = 2; lit_ms = now; }
    return 0;
}
static u32 waiting(void) { return von ? (u32)wup_video_waiting() : 0; }

/* wup-ps5: the spare frame. The computer sends ('S') a frame that shows the last picture again, exactly (every macroblock
   skipped). With no frame waiting (the quickest setting) a frame that is not in by its refresh would leave the decoder
   with nothing: it stops until a keyframe (garbage meanwhile), or starts the late frame in the middle of the screen's
   scan (a torn, rolling picture: it decodes only a few rows ahead of the scan). So when the refresh is 1.6 ms off and
   no frame has come in during this refresh, the spare goes in: the screen shows the last picture once more, and the
   late frame a refresh later. (The computer then leaves out a picture to come back to no delay.) Once per refresh at
   most. Whether the decoder has a frame for the coming refresh is this app's own count (q_frames, above): the
   decoder's queue count reads empty near the end of a scan while it already holds the next frame, and spares put in
   on that (a repeat, a picture left out by the computer, a refresh without a frame, another spare...) ran up to 5 a
   second (measured 2026-11-30). */
static u8 spare[1200];
static u32 spare_len, spares, spare_armed = 1;
static void spare_tick(void) {
    if (!spare_len || !von || need_idr || !sync_on) return;
    const u32 period = (u32)((P_STOCK + (sync_field - F_STOCK) * P_UNIT) / 100000);
    const u32 since = wup_us_since_vblank() % period;
    if (since < period / 2) { spare_armed = 1; return; }       /* (a new refresh: one spare allowed again) */
    if (!spare_armed || period - since > 1600) return;      /* (1.6 ms: this loop runs every 1-2 ms) */
    q_refreshes();
    if (q_frames) return;                                     /* (the decoder has its frame for this refresh) */
    spare_armed = 0;
    if (!wup_video_frame(spare, spare_len, 0)) { spares++; q_frames++; }
}

/* Frames come in packets of 1400 bytes, and Wi-Fi loses some. The frames waiting for the decoder (the cushion) give the
   time to get a lost packet again: up to 4 frames are put together at once, each at its place in the ring, and go to
   the decoder in order as they become whole. What is missing is asked for again ('N'): when later packets show the
   gap, or nothing came for 6 ms. A frame still not whole after 45 ms is given up: a keyframe then. */
#define NASM 4
#define FRAME_MAX (128 * 1400u)                               /* (a frame of up to 128 packets) */
static struct { u32 len, npk, have, got[4], t_rx, t_nack, t_head; u8 known, idr; u8 *data; } as[NASM];
static u32 next_f, seen_f, sync, resent;
static void nack(u32 now);
static void as_clear(int i) { u8 *d = as[i].data; memset(&as[i], 0, sizeof as[i]); as[i].data = d; }
static void as_reset(u32 f) { for (int i = 0; i < NASM; i++) as_clear(i); next_f = seen_f = f; sync = 1; }
static void video(const u8 *d16, u32 len, const u8 *h, u32 now) {      /* d16: the data after the 16-byte header */
    u32 fno = *(u32 *)(h + 4), off = *(u32 *)(h + 8), total = *(u32 *)(h + 12), n = len - 16u, idr = h[1] & 1;
    if (idr && (!sync || fno != next_f || !as[0].idr)) {       /* a keyframe: the decoder starts again with it, at the ring's start */
        if (sync && (int)(fno - next_f) < 0) return;           /* (an old one, again) */
        as_reset(fno); as[0].idr = 1; as[0].t_head = now;
    }
    if (!sync || (need_idr && !as[0].idr)) return;             /* waiting for a keyframe */
    int d = (int)(fno - next_f);
    if (d < 0) return;                                         /* (already whole: a packet sent twice) */
    if (d >= NASM) { lost++; need_idr = 1; sync = 0; return; } /* too far ahead: we lost the thread */
    if ((int)(fno - seen_f) > 0) seen_f = fno;
    if (!as[d].known) {
        if (!total || total > FRAME_MAX) { full++; need_idr = 1; sync = 0; return; }
        as[d].known = 1; as[d].len = total; as[d].npk = (total + 1399) / 1400; as[d].have = 0; as[d].idr = (u8)idr;
        memset(as[d].got, 0, sizeof as[d].got);
    }
    u32 k = off / 1400;
    if (off % 1400 || k >= as[d].npk || off + n > as[d].len || (n != 1400 && off + n != as[d].len)) return;
    if (!(as[d].got[k / 32] >> (k % 32) & 1)) {
        memcpy(as[d].data + off, d16, n);
        as[d].got[k / 32] |= 1u << (k % 32); as[d].have++;
    }
    as[d].t_rx = now;
    if (d > 0 && as[d - 1].have != as[d - 1].npk) nack(now);   /* a later frame has begun: what the earlier lacks is lost */
    while (as[0].known && as[0].have == as[0].npk) {           /* whole frames, in order, to the decoder */
        if (frame_done(as[0].data, as[0].len, as[0].idr, now) && !as[0].idr) { sync = 0; return; }
        u8 *d0 = as[0].data;
        for (int i = 0; i < NASM - 1; i++) as[i] = as[i + 1];
        as[NASM - 1].data = d0; as_clear(NASM - 1);
        next_f++; as[0].t_head = now;
    }
}
/* the screen lit once the decoder has had its first 3 frames a moment (its stalls: the kernel's) */
static void watchdog(u32 now) {
    if (shown == 2 && now - lit_ms > 50) { gfx_brightness(256); shown = 3; }
}
/* ask for what is missing of the frames being put together: 'N' count 0 0, then per packet u32 frame, u16 index
   (0xffff: the whole frame: none of it came), u16 0. A frame at most every 8 ms. */
static void nack(u32 now) {
    u8 m[4 + 8 * 40] = { 'N' }; u32 c = 0;
    for (int i = 0; i < NASM && (int)(next_f + i - seen_f) <= 0 && c < 40; i++) {
        int newest = next_f + i == seen_f;
        if (as[i].known && as[i].have == as[i].npk) continue;
        if (now - as[i].t_nack < 8 && as[i].t_nack) continue;
        if (newest && as[i].known && now - as[i].t_rx < 6) continue;   /* (still coming) */
        u32 f = next_f + i;
        if (!as[i].known) { memcpy(m + 4 + 8 * c, &f, 4); m[8 + 8 * c] = m[9 + 8 * c] = 0xff; m[10 + 8 * c] = m[11 + 8 * c] = 0; c++; }
        else for (u32 k = 0; k < as[i].npk && c < 40; k++)
            if (!(as[i].got[k / 32] >> (k % 32) & 1)) { memcpy(m + 4 + 8 * c, &f, 4); m[8 + 8 * c] = (u8)k; m[9 + 8 * c] = (u8)(k >> 8); m[10 + 8 * c] = m[11 + 8 * c] = 0; c++; }
        as[i].t_nack = now ? now : 1;
    }
    if (!c || !peer_on) return;
    m[1] = (u8)c; resent += c;
    send_peer(m, 4 + 8 * c);
}

/* ---- sound: libwup's speaker ring, at most 128 ms queued */
static void audio(const u8 *d8, u32 len) {
    u32 n = (len - 8u) & ~15u;
    if (n && wup_audio_queued() < 48000 * 128 / 1000) wup_audio_queue((const int16_t *)d8, (int)(n / 4));
}
/* ---- the motor: on while the computer keeps saying so (with every frame), off 100 ms after the last "on" */
static u32 motor_ms, motor_on;
static void motor(int on, u32 now) {
    if (on) { if (!motor_on) wup_rumble(1); motor_on = 1; motor_ms = now; } else if (motor_on) { wup_rumble(0); motor_on = 0; }
}
/* ---- the microphone */
static u32 mic_on, mic_seq;
static void mic(int on) { if (on == (int)mic_on) return; if (on) wup_mic_open(); else wup_mic_close(); mic_on = (u32)on; }
static void mic_poll(u32 now) {                      /* in packets of 512 samples (or what came in 15 ms): read as it
                                                         comes, a few samples a time, it was ~1000 small packets a second,
                                                         which with the camera's brought the radio down (2026-11-26) */
    static u8 m[8 + 1024] __attribute__((aligned(4))) = { 'M' };
    static u32 have, first_ms;
    while (have < 512) {
        int n = wup_mic_read((int16_t *)(m + 8) + have, (int)(512 - have));
        if (n <= 0) break;
        if (!have) first_ms = now;
        have += (u32)n;
    }
    if (have == 512 || (have && now - first_ms >= 15)) {
        memcpy(m + 4, &mic_seq, 4); mic_seq += have;
        send_peer(m, 8 + 2 * have);
        have = 0;
    }
}
/* ---- the camera, through the hardware encoder (while video is open): a frame goes out in parts of 1024 bytes while
   the radio's send queue keeps 6 of its 16 places free, so the input and the requests for lost video ('N') always
   find room (measured in wup-os: sent as fast as the queue took them, the parts crowded those out). At most 4 parts a
   pass (~4 MB/s, a frame is ~50 KB at most): the queue's room shows only once lwIP's thread has passed them on, and a
   whole frame at once overran lwIP's buffers, losing parts in every frame (2026-11-26). A part not taken is sent
   again next pass. A frame that comes while the last is still going out is dropped; the computer asks for a new run
   ('K') when it sees a gap. */
#define CAMF 0x10000
static u8 *cam_f, *cam_new;
static u32 cam_on, cam_want, cam_len, cam_pos, cam_no, cam_sent, cam_drop, cam_idx, cam_asked, cam_busy, cam_restarts;
static u8 cam_run, cam_seen;
static void cam(int on) {
    cam_want = (u32)on;
    if (on == (int)cam_on || (on && !von)) return;     /* (the encoder needs the decoder running: started with it) */
    if (on) { if (wup_camera_encode_open()) return; cam_len = cam_pos = 0; cam_seen = 0xff; }
    else wup_camera_encode_close();
    cam_on = (u32)on;
}
static void cam_poll(void) {
    for (;;) {
        int n = wup_camera_encode_read(cam_len ? cam_new : cam_f, CAMF);
        if (n <= 0) break;
        u8 run = (u8)wup_camera_encode_starts();
        if (run != cam_seen) { cam_seen = run; cam_idx = 0; }      /* (a new run: its frames from 0) */
        if (cam_len) cam_drop++; else { cam_len = (u32)n; cam_pos = 0; cam_no = cam_idx; cam_run = run; }
        cam_idx++;
    }
    for (int parts = 0; cam_len && parts < 4 && wup_net_tx_room() > 6; parts++) {
        static u8 m[8 + 1024] __attribute__((aligned(4))) = { 'C' };
        u32 k = cam_len - cam_pos < 1024 ? cam_len - cam_pos : 1024;
        m[1] = cam_run; m[2] = (u8)(cam_pos / 1024); m[3] = (u8)((cam_len + 1023) / 1024);
        memcpy(m + 4, &cam_no, 4); memcpy(m + 8, cam_f + cam_pos, k);
        if (send_peer_ok(m, 8 + k)) { cam_busy++; break; }
        cam_pos += k;
        if (cam_pos == cam_len) { cam_len = 0; cam_sent++; }
    }
}

/* ---- the backlight: the computer's level while it streams (1..6: the pad's own table, as wupstream counts them; libwup
   takes a percentage), off and on. Told back to the computer as a level (1..6), the menu's own taken to the nearest. */
static u32 light_now, light_off;
static int level_now(void) {
    if (light_now & 7) return (int)(light_now & 7) > 6 ? 6 : (int)(light_now & 7);
    int p = wup_backlight_level(), best = 1;
    for (int l = 2; l <= 6; l++) if (abs(hw_backlight_percent(l) - p) < abs(hw_backlight_percent(best) - p)) best = l;
    return best;
}
static void light(u32 v) {                                /* (from every hello) */
    if (v == light_now) return;
    light_now = v;
    if (v & 0x40) { if (!light_off) wup_backlight(0); light_off = 1; return; }
    light_off = 0; wup_backlight(light_now & 7 ? hw_backlight_percent(level_now()) : wup_backlight_level());
}

/* ---- wup-ps5: the GamePad's own settings (Minus on the waiting screen), kept in /save/ps5.cfg. What is set on the
   console (picture, latency, controls) is in its overlay instead: L3 + R3 + ZL + ZR held while streaming. */
static int opt_sync = 1, opt_light, menu_open, menu_sel;   /* opt_light: 0 the Homebrew Menu's brightness, 1..6 */
static void opts_load(void) {
    FILE *f = fopen("/save/ps5.cfg", "r");
    if (!f) return;
    char l[64];
    while (fgets(l, sizeof l, f)) {
        if (!strncmp(l, "sync=", 5)) opt_sync = l[5] != '0';
        if (!strncmp(l, "light=", 6)) { opt_light = l[6] - '0'; if (opt_light < 0 || opt_light > 6) opt_light = 0; }
    }
    fclose(f);
}
static void opts_save(void) {
    FILE *f = fopen("/save/ps5.cfg", "w");
    if (!f) return;
    fprintf(f, "sync=%d\nlight=%d\n", opt_sync, opt_light);
    fclose(f);
}
static void draw_menu(void) {
    const int x = GFX_W - 400, w = 380, y = 20, h = GFX_H - 40;
    gfx_shadow(x, y, w, h, 14, 18, 160);
    gfx_rrect(x, y, w, h, 14, RGB(16, 20, 34), 240);
    gfx_text(&font_big, x + 24, y + 46, "PS5 settings", RGB(255, 255, 255));
    static const char *const names[2] = { "Screen sync", "Brightness in a stream" };
    char v[2][32];
    snprintf(v[0], 32, "%s", opt_sync ? "Allowed" : "Off");
    if (opt_light) snprintf(v[1], 32, "%d", opt_light); else snprintf(v[1], 32, "As in the menu");
    for (int i = 0; i < 2; i++) {
        const int ry = y + 80 + i * 44;
        if (i == menu_sel) gfx_rrect(x + 12, ry - 28, w - 24, 40, 8, RGB(40, 100, 210), 230);
        gfx_text(&font_body, x + 28, ry, names[i], RGB(255, 255, 255));
        char sv[40]; snprintf(sv, sizeof sv, i == menu_sel ? "< %s >" : "%s", v[i]);
        gfx_text(&font_body, x + w - 28 - gfx_text_w(&font_body, sv), ry, sv, RGB(220, 228, 245));
    }
    static const char *const help[] = {
        "While streaming:", "  Home: the PS button", "  Home + TV: leave the stream", "  TV: touchpad click",
        "  L3 + R3 + ZL + ZR (hold): the console's", "  settings (picture, latency, controls)",
        "Screen sync keeps this screen in step with", "the PS5 (lowest delay). Off: as before." };
    for (unsigned i = 0; i < sizeof help / sizeof *help; i++)
        gfx_text(&font_body, x + 24, y + 200 + (int)i * 26, help[i], i == 0 || i == 6 ? RGB(150, 170, 210) : RGB(200, 208, 228));
    gfx_text(&font_body, x + 24, y + h - 18, "Left/Right: change   Minus or B: close", RGB(140, 150, 180));
}
static void menu_input(unsigned pressed) {
    if (pressed & (WUP_UP | WUP_DOWN)) menu_sel = !menu_sel;
    const int d = pressed & (WUP_RIGHT | WUP_A) ? 1 : pressed & WUP_LEFT ? -1 : 0;
    if (d && menu_sel == 0) opt_sync = !opt_sync;
    if (d && menu_sel == 1) opt_light = (opt_light + d + 7) % 7;
}

/* ---- the screen while no computer streams */
static int net_ok;
#if __has_include("waiting.h")              /* (an app's own waiting screen: app_draw_waiting) */
#include "waiting.h"
#define APP_WAITING 1
#endif
static void draw_waiting(void) {
#ifdef APP_WAITING
    app_draw_waiting(net_ok); return;
#endif
    wup_screen();
    gfx_vgrad24(0, 0, GFX_W, GFX_H, C24(24, 44, 96), C24(6, 10, 30));
    if (!net_ok) {
        gfx_text_c(&font_big, GFX_W / 2, 220, "No Wi-Fi", RGB(255, 255, 255));
        gfx_text_c(&font_body, GFX_W / 2, 270, "Connect to Wi-Fi in the Homebrew Menu's Settings", RGB(190, 200, 225));
    } else {
        gfx_text_c(&font_big, GFX_W / 2, 200, STREAM_WAIT, RGB(255, 255, 255));
        gfx_text_c(&font_body, GFX_W / 2, 250, STREAM_HINT, RGB(190, 200, 225));
        gfx_text_c(&font_body, GFX_W / 2, 290, wup_net_ip_str(), RGB(150, 165, 200));
    }
    gfx_text_c(&font_body, GFX_W / 2, 440, "Minus: settings.  B: back to the menu.  In a stream: Home + TV leaves", RGB(150, 165, 200));
    if (menu_open) draw_menu();
    gfx_present_all();
}
static void end_session(void) {
    cam(0); cam_want = 0;                                  /* (the encoder first: it runs beside the decoder) */
    if (shown) { gfx_brightness(0); wup_video_close(); draw_waiting(); }   /* (the screen was the decoder's: drawn again, dark) */
    motor(0, 0); mic(0);
    if (light_off) light_off = 0;
    if (light_now) { light_now = 0; wup_backlight(wup_backlight_level()); }
    peer_on = von = sync = 0; need_idr = 1;
    sync_stop();
    if (shown) gfx_fade(0, 256);
    shown = 0;
    wup_log("wupstream: stream ended\n");
}
static void packet(const u8 *d, u32 len, const struct sockaddr_in *from, u32 now) {
    u8 h[16] __attribute__((aligned(4)));
    u32 n = len < 16 ? len : 16;
    memcpy(h, d, n);
    if (n < 4 || (int)(now - quiet_until) < 0) return;
    if (!peer_on && h[0] == 'H' && tag_ok(h, n)) {
        menu_open = 0;                                     /* (wup-ps5: the stream takes the screen) */
        spare_len = 0; spares = 0; q_frames = 0; q_vb = *WUPK->vblanks;
        peer_sa = *from; peer_on = 1; need_idr = 1; frames = keys = lost = resent = stalls = full = gap_max = 0; stat_ms = t_start = now;
        wup_log("wupstream: stream started\n");
    }
    if (!peer_on || from->sin_addr.s_addr != peer_sa.sin_addr.s_addr || from->sin_port != peer_sa.sin_port) return;
    last_ms = now;
    if (h[0] == 'H') {
        mic(h[2] & 1); cam(h[2] >> 1 & 1);
        light((h[3] & 0x47) || !opt_light ? h[3] : (u32)(h[3] | opt_light));   /* (the pad's own level when the computer leaves it) */
        /* wup-ps5: bit 2, the screen in step: then u32 the console's frame period (ns), u16 the lead (us) */
        u32 ns = 0, lead = 0;
        if (n >= 14) { memcpy(&ns, h + 8, 4); lead = (u32)(h[12] | h[13] << 8); }
        sync_hello(opt_sync && n >= 14 && (h[2] & 4), ns, lead);
    }   /* (hello: byte 2 bit 0 = the microphone, bit 1 =
                                                           the camera; byte 3 = the backlight) */
    if (h[0] == 'V' && n == 16) video(d + 16, len, h, now);
    else if (h[0] == 'S' && len > 4 && len - 4 <= sizeof spare) { memcpy(spare, d + 4, len - 4); spare_len = len - 4; }   /* (wup-ps5) */
    else if (h[0] == 'A' && len > 8) audio(d + 8, len);
    else if (h[0] == 'R') motor(h[1] & 1, now);
    else if (h[0] == 'K' && cam_on && now - cam_asked > 200) { wup_camera_encode_restart(); cam_asked = now; cam_len = 0; cam_restarts++; }
    else if (h[0] == 'Q') { end_session(); quiet_until = now + 1000; }
}
static void tick(u32 now) {                               /* every 1-2 ms */
    if (now - poll_ms > gap_max && poll_ms) gap_max = now - poll_ms;
    poll_ms = now;
    if (peer_on && now - last_ms > 1500) end_session();  /* the computer is gone */
    if (!peer_on) {
        if (now - beacon_ms >= 1000) {
            u8 b[8] = { 'B', 2 };
            memcpy(b + 4, STREAM_TAG, 4);
            struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(50001), .sin_addr.s_addr = 0xffffffffu };
            send_to(&to, b, 8); beacon_ms = now;
        }
        return;
    }
    if (sync && (int)(seen_f - next_f) >= 0 && as[0].t_head) {
        if (now - as[0].t_head > 45 && (as[0].known ? as[0].have != as[0].npk : seen_f != next_f)) { lost++; need_idr = 1; sync = 0; }   /* given up */
        else nack(now);
    }
    watchdog(now);
    spare_tick();
    if (motor_on && now - motor_ms > 100) motor(0, now);
    if (mic_on) mic_poll(now);
    if (cam_want && !cam_on && von) cam(1);               /* (asked for before the first frame: now) */
    if (cam_on) cam_poll();
    if (now - stat_ms >= 5000) {                             /* every 5 s: what the stream did (tools/padlog.py) */
        static const char *const name[] = { "frames ", " keyframes ", " lost ", " resent ", " stalls ", " full ", " gap-ms ", " camera ", " camera-dropped ", " camera-busy ", " camera-restarts ", " sync-line ", " sync-locked ", " sync-late-us+20000 " };
        int le = sync_err + 20000;
        u32 v[] = { frames, keys, lost, resent, stalls, full, gap_max, cam_sent, cam_drop, cam_busy, cam_restarts, (u32)sync_field, sync_locked, le < 0 ? 0u : (u32)le };
        char l[400], *e = l;
        for (int i = 0; i < 14; i++) {
            for (const char *q = name[i]; *q; q++) *e++ = *q;
            char t[12]; int k = 0; u32 x = v[i];
            do t[k++] = (char)('0' + x % 10); while (x /= 10);
            while (k) *e++ = t[--k];
        }
        *e++ = '\n'; *e = 0; wup_log(l); stat_ms = now; gap_max = 0;
    }
    const volatile u8 *report = wup_input_report();
    u16 seq = (u16)(report[0] | report[1] << 8);
    if (seq != in_seq || now - in_ms > 50) {
        /* wup-ps5: after the report, what the stream did here (u16 each, since it started): frames lost (not whole in
           time, or out of step), the decoder's stalls (a frame it refused: late, or no room), packets asked for again,
           frames too big to take, keyframes taken. The computer logs them; older ones read only the first 136 bytes */
        u8 m[8 + 128 + 12] = { 'I', (u8)(need_idr | waiting() << 1 | (sync_on ? 0x10 : 0) | (sync_locked ? 0x20 : 0)) };
        const u32 cnt[6] = { lost, stalls, resent, full, keys, spares };
        for (int i = 0; i < 6; i++) { m[136 + 2 * i] = (u8)cnt[i]; m[137 + 2 * i] = (u8)(cnt[i] >> 8); }
        u32 since = wup_us_since_vblank();                   /* since the screen's last refresh (the computer times frames to it) */
        m[2] = (u8)since; m[3] = (u8)(since >> 8); m[4] = (u8)(light_off ? 0 : level_now());
        if (sync_on) {                                        /* wup-ps5: the late frames' lead against the aim, the line */
            int e = sync_err * 10027 / 10000;                  /* (us) */
            if (e > 32767) e = 32767;
            if (e < -32768) e = -32768;
            m[5] = (u8)e; m[6] = (u8)((u32)e >> 8); m[7] = (u8)(sync_field / 5);
        }
        for (int i = 0; i < 128; i++) m[8 + i] = report[i];
        send_peer(m, sizeof m); in_seq = seq; in_ms = now;
    }
}

int main(void) {
    last_clk = CLOCK;
    for (int i = 0; i < NASM; i++) if (!(as[i].data = malloc(FRAME_MAX))) return 1;   /* (frames put together: 700 KB) */
    if (!(cam_f = malloc(CAMF)) || !(cam_new = malloc(CAMF))) return 1;
    net_ok = wup_net_init() == 0;
    if (net_ok) {
        sock = socket(AF_INET, SOCK_DGRAM, 0);
        int one = 1;
        setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &one, sizeof one);
        struct sockaddr_in me = { .sin_family = AF_INET, .sin_port = htons(50000), .sin_addr.s_addr = INADDR_ANY };
        if (sock < 0 || bind(sock, (struct sockaddr *)&me, sizeof me)) net_ok = 0;
    }
    wup_audio_open();
    opts_load();
    draw_waiting();
    unsigned held = wup_buttons();
    static u8 buf[1536] __attribute__((aligned(4)));
    for (;;) {
        wup_sleep(peer_on ? 1 : 16);                         /* (the network runs in its own threads) */
        u32 now = clock_ms();
        if (net_ok) {
            for (;;) {
                struct sockaddr_in from; socklen_t fl = sizeof from;
                int n = (int)recvfrom(sock, buf, sizeof buf, MSG_DONTWAIT, (struct sockaddr *)&from, &fl);
                if (n <= 0) break;
                packet(buf, (u32)n, &from, clock_ms());
            }
            tick(clock_ms());
        }
        unsigned b = wup_buttons(), pressed = b & ~held; held = b;
        /* wup-ps5: Home is the PS button while the console streams; Home + TV together leave (always), Home or B alone
           leave while nothing streams */
        if ((b & WUP_HOME) && (b & WUP_TV) && (pressed & (WUP_HOME | WUP_TV))) break;
        if (!peer_on && menu_open && pressed) {               /* wup-ps5: the settings (Minus) */
            if (pressed & (WUP_MINUS | WUP_B)) { menu_open = 0; opts_save(); }
            else menu_input(pressed);
            draw_waiting();
            continue;
        }
        if (!peer_on && (pressed & WUP_MINUS)) { menu_open = 1; menu_sel = 0; draw_waiting(); continue; }
        if (!peer_on && (pressed & (WUP_HOME | WUP_B))) break;
        (void)now;
    }
    if (peer_on) end_session();
    sync_stop();                                           /* (the stock refresh back for the menu) */
    return 0;
}
