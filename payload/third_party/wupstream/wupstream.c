/* SPDX-License-Identifier: GPL-3.0-or-later
 * (libwupstream: wup-homebrew's wupstream host library, GPL-3.0-or-later, as carried in wup-cemu's dependencies/,
 * whose files keep their original licences) */
/* wup-ps5: libwupstream from wup-cemu (dependencies/wupstream), with two additions marked "wup-ps5" (settings without
 * the environment, I420 pictures) so that it runs inside a PS5 payload as well as on a PC.
 *
 * libwupstream: the PC side of wupstream's stream (protocol: pad/stream/stream.c). Video is x264 with the GamePad patch
 * (x264-drh-mode.patch: no slice headers, no planar prediction), set up as Sunshine for the GamePad did it, which
 * played on the real pad; each frame's slice data, without start code, NAL header and emulation prevention bytes,
 * goes in UDP packets straight into the pad's decoder ring. */
#include "wupstream.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <x264.h>
#include <pthread.h>
#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#include <mmsystem.h>                              /* (timeBeginPeriod: windows.h leaves it out with WIN32_LEAN_AND_MEAN) */
typedef int socklen_t;
static double now(void) { LARGE_INTEGER f, c; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c); return (double)c.QuadPart / f.QuadPart; }
static void nap(void) { Sleep(1); }
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#define closesocket close
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static void nap(void) { struct timespec t = { 0, 1000000 }; nanosleep(&t, 0); }
#endif

struct wupstream {
    char tag[4];                                                     /* the GamePad app it streams to ("WUPS": WUP Stream) */
    int sock;
    struct sockaddr_in pad;
    x264_t *enc;
    x264_picture_t pic;
    uint32_t frame, aseq;
    int keyframe, gone, have;
    double last_in, last_hello, last_key, next;
    uint8_t report[128], *slices, apart[16];
    int napart, center[4];                                /* (the sticks at rest) */
    /* the pad's screen refresh, as it reports it: a recent refresh in our time, the period; a window of measurements */
    double vbase, vper, win_min, win_t0, phase, wait_t;
    int win_n, locked, wait_cur, wait_prev, skips, extra;
    /* wup-ps5: the screen sync (opts.sync): the pad's answer and state, the program's frame rate, our counts */
    int sync, cushion, sync_cushion, lead_us, pad_sync, pad_locked, pad_err, pad_field;
    double src_t, src_sum, src_per, last_send, over_since; int src_n; unsigned long filled, dropped, keys_sent;
    /* wup-ps5: even sending (sync): the picture's capture time, the 60 Hz grid fitted to those, the delay after it each
       frame goes out at, its source (capture -> encoded, the last 120), the frames that missed it */
    double pic_t, send_at, grid_t, pace_d, pace_t, lat[120]; int lat_n, lat_i, pacing, pace_set;
    double pace_peak[4]; int pace_peak_i;                 /* (wup-ps5: the target of each of the last 4 checks, 20 s) */ unsigned long paced_late, pace_late0, pace_sent0;
    int pad_cnt[6];                                       /* (wup-ps5: the pad's own counts, from its input reports) */
    uint8_t skip[1200]; int skip_len;                     /* (wup-ps5: the spare frame, for the pad: make_skip) */
    char x264_extra[512];                                 /* (wup-ps5: kept for wupstream_set_encoder) */
    int spares_seen;                                      /* (wup-ps5: the pad's spare frames already answered) */
    double enc_sum, enc_max; unsigned long enc_n; void (*on_thread)(const char *);
    unsigned long frame_bytes_max, frame_bytes_sum, frame_bytes_n;   /* (wup-ps5: the frames' sizes, since asked last) */
    pthread_t thread; pthread_mutex_t mu; pthread_cond_t cv;  /* the sender; mu guards everything here */
    /* wup-ps5: the encoder runs on its own copy of the picture (epic) under enc_mu, not mu: the program hands over its
       next picture while this one encodes (under mu, its decoding waited for the encoding: the two in series, over a
       refresh at busy scenes, so its queue overran and it dropped frames to the next keyframe: hitches, 2026-11-30) */
    x264_picture_t epic; pthread_mutex_t enc_mu;
    /* wup-ps5: and on its own thread, as each picture comes: the sender takes the frame ready (enc_ready) and only sends.
       While the sender encoded, each frame's wait for its sending time held up the next one's encoding, which made the
       even sending's delay longer, which held up the next one longer still: up to 30 ms with a fifth of the frames late
       at busy scenes (2026-11-30). A refresh with no new frame gets the spare frame (all skip: the last picture again). */
    pthread_t enc_thread; int enc_started, enc_ready, enc_busy, enc_len, enc_idr, drop_req; double enc_pic_t, enc_done_t; int64_t enc_pts;
    int fresh, took, have_pic, quit, started, sent, repeats;
    struct { uint32_t frame; int len, idr; uint8_t *data; } kept[8];   /* the last frames, to send lost packets again */
    int resent, drop, rumble, rumble_sent, mic, light, light_pad;   /* light: the backlight, 1..6 | keep << 7 (in every hello) */
    int16_t micbuf[48000]; int mic_w, mic_n;                 /* the last second of the microphone */
    /* the camera: the frame being put together from its parts, then up to CAMQ whole ones waiting to be read */
    #define CAMQ 16
    int cam, cam_parts, cam_len, cam_r, cam_n, cam_fn, cam_lost, cam_run, cam_run_out;   /* run: the encoder's start (-1: none yet) */
    int cam_cur, cam_ok, cam_restarts, cam_dropn, cam_idr; uint32_t cam_next; double cam_asked;       /* the run being followed: in step? */
    uint32_t cam_frame; uint64_t cam_got;
    uint8_t cam_asm[65536]; struct { int len, run; uint8_t d[65536]; } camq[CAMQ];            /* frames waiting on the pad: this refresh, the last */
};

static void put(wupstream *w, const void *d, int n) { sendto(w->sock, (const char *)d, n, 0, (struct sockaddr *)&w->pad, sizeof w->pad); }
/* The pad's screen refreshes every 16.683 ms on its own clock (59.94 Hz), and its decoder wants exactly one frame per
   refresh, at a steady point of it: frames that drift through the refresh tear at the top, and one that comes after a
   refresh went without stops the decoder (measured on the pad; Nintendo's driver locks the pad's screen to the console's
   frames instead: LVC 0x17cac). So every input packet says how long ago the pad's screen refreshed, and frames are sent
   in step with that. The network's delay only ever makes a measurement late: the earliest of each 64 counts. */
#define PERIOD 0.0166833
#define CUSHION 2                                             /* frames kept waiting on the pad (each: 16.7 ms later on screen) */
static void refresh_seen(wupstream *w, double t) {
    if (!w->vper) { w->vper = PERIOD; w->vbase = t; w->win_n = 0; }
    double e = fmod(t - w->vbase, w->vper);
    if (e > w->vper / 2) e -= w->vper;
    if (e < -w->vper / 2) e += w->vper;
    if (!w->win_n) { w->win_min = e; w->win_t0 = t; } else if (e < w->win_min) w->win_min = e;
    if (++w->win_n < 64) return;
    double periods = (t - w->win_t0) / w->vper;
    if (w->locked && periods > 4) w->vper += 0.1 * w->win_min / periods;      /* (its clock against ours) */
    if (w->vper < PERIOD * 0.998 || w->vper > PERIOD * 1.002) w->vper = PERIOD;
    w->vbase += w->win_min;
    w->vbase += floor((t - w->vbase) / w->vper) * w->vper;                     /* (kept near now) */
    w->win_n = 0; w->locked = 1;
}
static void send_packet(wupstream *w, int j, int q) {            /* packet q of kept frame j */
    uint8_t pkt[16 + 1400] = { 'V', (uint8_t)w->kept[j].idr };
    int off = q * 1400, n = w->kept[j].len - off < 1400 ? w->kept[j].len - off : 1400;
    memcpy(pkt + 4, &w->kept[j].frame, 4); memcpy(pkt + 8, &off, 4); memcpy(pkt + 12, &w->kept[j].len, 4);
    memcpy(pkt + 16, w->kept[j].data + off, n);
    put(w, pkt, 16 + n);
}
static void pump(wupstream *w) {                               /* what the pad sent; a hello now and then */
    uint8_t b[1500];
    struct sockaddr_in from; socklen_t fl = sizeof from;
    int n;
    while ((n = recvfrom(w->sock, (char *)b, sizeof b, 0, (struct sockaddr *)&from, &fl)) > 0) {
        if (from.sin_addr.s_addr != w->pad.sin_addr.s_addr) continue;
        if (b[0] == 'N' && n >= 4 + 8 * b[1]) {                      /* the pad lacks these packets: again, at once */
            for (int i = 0; i < b[1]; i++) {
                uint32_t f; memcpy(&f, b + 4 + 8 * i, 4);
                int k = b[8 + 8 * i] | b[9 + 8 * i] << 8, j = f % 8;
                if (w->kept[j].frame != f || !w->kept[j].data) continue;
                int npk = (w->kept[j].len + 1399) / 1400;
                for (int q = k == 0xffff ? 0 : k; q < (k == 0xffff ? npk : k + 1) && q < npk; q++) send_packet(w, j, q), w->resent++;
            }
        }
        if (b[0] == 'M' && n > 8) for (int i = 8; i + 1 < n; i += 2) {   /* the microphone: 16-bit mono, 48 kHz */
            w->micbuf[w->mic_w] = (int16_t)(b[i] | b[i + 1] << 8); w->mic_w = (w->mic_w + 1) % 48000;
            if (w->mic_n < 48000) w->mic_n++;
        }
        if (b[0] == 'C' && n > 8 && n <= 8 + 1024 && b[3] && b[3] <= 64 && b[2] < b[3] && !(w->cam_dropn && rand() % w->cam_dropn == 0)) {
            /* the camera: part b[2] of b[3] of frame f of run b[1] */
            uint32_t f; memcpy(&f, b + 4, 4);
            if (f != w->cam_frame || b[3] != w->cam_parts) {              /* a new frame (the last, if not whole: lost) */
                if (w->cam_got) w->cam_lost++;
                w->cam_frame = f; w->cam_parts = b[3]; w->cam_got = 0; w->cam_len = 0; w->cam_run = b[1];
            }
            memcpy(w->cam_asm + 1024 * b[2], b + 8, (size_t)n - 8);
            w->cam_got |= 1ull << b[2];
            if (b[2] == b[3] - 1) w->cam_len = 1024 * b[2] + n - 8;
            if (w->cam_got == (b[3] == 64 ? ~0ull : (1ull << b[3]) - 1) && w->cam_len) {
                /* A whole frame. A run's first frame is a keyframe, each later one needs all before it, and nothing
                   repairs a lost one: only frames in step are passed on (a run from its frame 0, then each in turn);
                   out of step (a frame lost, or not read here in time), the pad is asked to start its encoder again
                   ('K') and the reader gets nothing until the new run's first frame: its picture stands still. */
                if (w->cam_run != w->cam_cur) { w->cam_cur = w->cam_run; w->cam_next = 0; w->cam_ok = 1; }
                if (f != w->cam_next || w->cam_n == CAMQ) w->cam_ok = 0;
                if (w->cam_ok) {
                    int q = (w->cam_r + w->cam_n++) % CAMQ;
                    w->camq[q].len = w->cam_len; w->camq[q].run = w->cam_run; memcpy(w->camq[q].d, w->cam_asm, (size_t)w->cam_len);
                    w->cam_next = f + 1;
                } else w->cam_lost++;
                w->cam_got = 0; w->cam_parts = 0;
            }
        }
        if (b[0] == 'I' && n >= 136) {
            if (n >= 146) for (int i = 0; i < 5; i++) w->pad_cnt[i] = b[136 + 2 * i] | b[137 + 2 * i] << 8;   /* (wup-ps5) */
            if (n >= 148) w->pad_cnt[5] = b[146] | b[147] << 8;      /* (the spare frames it put in) */
            memcpy(w->report, b + 8, 128); w->have = 1; w->last_in = now(); w->light_pad = b[4];
            refresh_seen(w, w->last_in - (b[2] | b[3] << 8) / 997300.0);   /* (ticks since its refresh: ~997.3 kHz) */
            if (b[1] & 1 && now() - w->last_key > 0.1) w->keyframe = 1;   /* (not the requests already on their way) */
            /* the fewest frames waiting on the pad during each whole refresh (wait_prev: the last whole one, -1: none yet) */
            if (w->last_in - w->wait_t > PERIOD) { w->wait_prev = w->wait_cur; w->wait_cur = 7; w->wait_t = w->last_in; }
            if ((b[1] >> 1 & 7) < w->wait_cur) w->wait_cur = b[1] >> 1 & 7;
            /* wup-ps5: bit 4 the pad keeps its screen in step, bit 5 it is; bytes 5-6 the late frames' lead against its
               aim (us, + later), byte 7 its last-line length / 5 */
            w->pad_sync = b[1] >> 4 & 1; w->pad_locked = b[1] >> 5 & 1;
            w->cushion = w->sync && w->pad_sync ? w->sync_cushion : 2;   /* (a pad that does not sync: as before) */
            w->pad_err = (int16_t)(b[5] | b[6] << 8); w->pad_field = b[7] * 5;
        }
    }
    double t = now();
    if (w->cam && !w->cam_ok && w->cam_cur >= 0 && t - w->cam_asked > 0.3) { put(w, "K\0\0", 4); w->cam_asked = t; w->cam_restarts++; }
    if (t - w->last_hello > 0.25) {                                  /* (version 2: the app's tag after it) */
        char h[16] = { 'H', 2, (char)(w->mic | w->cam << 1), (char)w->light };
        memcpy(h + 4, w->tag, 4);
        if (w->sync) {                                               /* wup-ps5: bit 2 = keep your screen in step; then the
                                                                        program's frame period (ns, 0: not known yet) and the
                                                                        lead to keep (us). Older pads read 8 bytes */
            /* the rate's class only (60 or 50 a second): a measured rate is too rough to steer by (0.1 % of rate is
               ~500 units of the pad's last line; this side's clock reading jitters far more than that over seconds), and
               the pad finds the exact rate itself; this only starts it near */
            double per = w->src_per;
            /* (60 and 59.94 told apart: a console on a 59.94 Hz output measured 59.93 here, and a pad started at 60 had
               ~500 units of its last line to climb before it could lock) */
            uint32_t ns = per > 1 / 59.97 && per < 1 / 59.4 ? 16683367u : per > 1 / 60.6 && per <= 1 / 59.97 ? 16666667u
                        : per > 1 / 50.5 && per < 1 / 49.5 ? 20000000u : 0;
            uint16_t lead = (uint16_t)w->lead_us;
            h[2] |= 4; memcpy(h + 8, &ns, 4); memcpy(h + 12, &lead, 2);
        }
        put(w, h, w->sync ? 16 : 8); w->last_hello = t;
        if (w->sync && w->skip_len) {                                /* wup-ps5: 'S' 0 0 0, then the spare frame (tiny) */
            uint8_t sp[4 + 1200] = { 'S' };
            memcpy(sp + 4, w->skip, (size_t)w->skip_len); put(w, sp, 4 + w->skip_len);
        }
    }
    if (w->have && t - w->last_in > 2 && !w->gone) { w->gone = 1; if (w->started) pthread_cond_broadcast(&w->cv); }     /* the pad stopped answering (or left the stream) */
}

static void *sender(void *arg);
static void *enc_main(void *arg);
/* the GamePad decoder's profile on top of an x264 preset (wup-ps5: shared by the open and wupstream_set_encoder) */
static void pad_params(x264_param_t *p, const char *preset, int aq) {
    x264_param_default_preset(p, preset, "zerolatency");
    if (!aq) p->rc.i_aq_mode = X264_AQ_NONE;                         /* (wup-ps5: ~15% quicker, but flat areas band) */
    static const char *drc[][2] = { { "drh-mode", "1" }, { "ref", "1" }, { "bframes", "0" }, { "cabac", "1" },
        { "constrained-intra", "1" }, { "intra-refresh", "0" }, { "weightp", "0" }, { "8x8dct", "0" },
        { "chroma-qp-offset", "0" }, { "mvrange", "64" }, { "partitions", "i4x4" }, { "scenecut", "0" },
        { "keyint", "infinite" }, { "slices", "1" }, { "sliced-threads", "0" }, { "threads", "1" }, { "aud", "0" },
        { "ipratio", "1.0" } };
    for (unsigned i = 0; i < sizeof drc / sizeof *drc; i++) x264_param_parse(p, drc[i][0], drc[i][1]);
}
static void extra_params(x264_param_t *p, const char *extra) {   /* more x264 settings, "key=value:key=value" */
    if (!extra || !*extra) return;
    char b[512]; snprintf(b, sizeof b, "%s", extra);
    for (char *t = strtok(b, ":"); t; t = strtok(NULL, ":")) { char *v = strchr(t, '='); if (v) *v++ = 0; x264_param_parse(p, t, v ? v : "1"); }
}
static int make_skip(x264_param_t p, uint8_t *out, int max);   /* (wup-ps5: below) */
/* a GamePad's announcement for this tag: version 2 with it, or (WUP Stream's "WUPS") version 1 */
static int beacon_ok(const uint8_t *b, int n, const char *tag) {
    if (n >= 8 && b[1] >= 2) return !memcmp(b + 4, tag, 4);
    return !memcmp(tag, "WUPS", 4);
}
wupstream *wupstream_open(const char *ip, int timeout_ms) { return wupstream_open_app(ip, timeout_ms, "WUPS"); }
wupstream *wupstream_open_app(const char *ip, int timeout_ms, const char *tag) { return wupstream_open_opts(ip, timeout_ms, tag, NULL); }
wupstream *wupstream_open_opts(const char *ip, int timeout_ms, const char *tag, const wupstream_opts *opts) {
#ifdef _WIN32
    WSADATA wd; WSAStartup(MAKEWORD(2, 2), &wd); timeBeginPeriod(1);
#endif
    wupstream *w = calloc(1, sizeof *w); if (w) { w->cam_run_out = w->cam_cur = -1; w->cam_ok = 1; if (getenv("WUPSTREAM_CAMDROP")) w->cam_dropn = atoi(getenv("WUPSTREAM_CAMDROP")); }
    if (!w || !tag || strlen(tag) != 4) { free(w); return 0; }
    memcpy(w->tag, tag, 4);
    w->sock = (int)socket(AF_INET, SOCK_DGRAM, 0);                   /* (its own port: several GamePads, several programs) */
    struct sockaddr_in me = { 0 };
    me.sin_family = AF_INET;
    if (bind(w->sock, (struct sockaddr *)&me, sizeof me)) { closesocket(w->sock); free(w); return 0; }
#ifdef _WIN32
    u_long nb = 1; ioctlsocket(w->sock, FIONBIO, &nb);
#else
    fcntl(w->sock, F_SETFL, fcntl(w->sock, F_GETFL) | O_NONBLOCK);
#endif
    w->pad.sin_family = AF_INET; w->pad.sin_port = htons(50000);
    double end = now() + timeout_ms / 1000.0;
    if (ip) w->pad.sin_addr.s_addr = inet_addr(ip);
    else {                                                           /* the first GamePad that announces itself ('B', to port 50001) */
        int find = (int)socket(AF_INET, SOCK_DGRAM, 0), one = 1;
        setsockopt(find, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof one);
#ifdef SO_REUSEPORT
        setsockopt(find, SOL_SOCKET, SO_REUSEPORT, (const char *)&one, sizeof one);   /* (other programs looking too) */
#endif
        me.sin_port = htons(50001);
#ifdef _WIN32
        ioctlsocket(find, FIONBIO, &nb);
#else
        fcntl(find, F_SETFL, fcntl(find, F_GETFL) | O_NONBLOCK);
#endif
        int ok = !bind(find, (struct sockaddr *)&me, sizeof me);
        while (ok && !w->pad.sin_addr.s_addr) {
            uint8_t b[16]; struct sockaddr_in from; socklen_t fl = sizeof from;
            int got = (int)recvfrom(find, (char *)b, sizeof b, 0, (struct sockaddr *)&from, &fl);
            if (got >= 1 && b[0] == 'B' && beacon_ok(b, got, w->tag)) w->pad.sin_addr = from.sin_addr;   /* (its app's pads alone) */
            else if (now() > end) ok = 0;
            else nap();
        }
        closesocket(find);
        if (!ok) { wupstream_close(w); return 0; }
    }
    while (!w->have || !w->locked) {                                 /* hello until it answers, and we know where its screen's refresh is */
        pump(w);
        if (now() > end) { wupstream_close(w); return 0; }
        nap();
    }
    x264_param_t p;
    pad_params(&p, opts && opts->preset ? opts->preset : "veryfast", !(opts && opts->preset && !opts->aq));
    /* constant quality (CRF), capped at 10 Mbps: above that frames get lost over the pad's Wi-Fi and its decoder falls
       behind (measured); a busy frame may borrow 3 frames' worth */
    int kbps = opts && opts->kbps > 0 ? opts->kbps : getenv("WUPSTREAM_KBPS") ? atoi(getenv("WUPSTREAM_KBPS")) : 10000;
    p.i_width = WUPSTREAM_W; p.i_height = WUPSTREAM_H; p.i_csp = X264_CSP_I420; p.i_fps_num = 60; p.i_fps_den = 1;
    p.rc.i_rc_method = X264_RC_CRF; p.rc.f_rf_constant = opts && opts->crf > 0 ? opts->crf : getenv("WUPSTREAM_CRF") ? (float)atof(getenv("WUPSTREAM_CRF")) : 18;
    p.rc.i_vbv_max_bitrate = kbps; p.rc.i_vbv_buffer_size = kbps / 60;
    p.i_log_level = getenv("WUPSTREAM_DEBUG") || (opts && opts->debug) ? X264_LOG_INFO : X264_LOG_ERROR;
    const char *extra = opts && opts->x264_extra && *opts->x264_extra ? opts->x264_extra : getenv("WUPSTREAM_X264");
    if (extra) snprintf(w->x264_extra, sizeof w->x264_extra, "%s", extra);
    extra_params(&p, w->x264_extra);
    x264_param_apply_profile(&p, "high");
    if (!(w->enc = x264_encoder_open(&p)) || x264_picture_alloc(&w->pic, X264_CSP_I420, WUPSTREAM_W, WUPSTREAM_H)
        || x264_picture_alloc(&w->epic, X264_CSP_I420, WUPSTREAM_W, WUPSTREAM_H)) { wupstream_close(w); return 0; }
    w->skip_len = make_skip(p, w->skip, (int)sizeof w->skip);         /* (wup-ps5: the pad's spare frame) */
    w->slices = malloc(WUPSTREAM_W * WUPSTREAM_H * 2);
    w->keyframe = 1;
    w->drop = getenv("WUPSTREAM_DROP") ? atoi(getenv("WUPSTREAM_DROP")) : 0;
    w->phase = (getenv("WUPSTREAM_PHASE_MS") ? atof(getenv("WUPSTREAM_PHASE_MS")) : 3) / 1000;
    w->cushion = 2;
    if (opts) w->on_thread = opts->on_thread;
    if (opts && opts->sync) {
        w->sync = 1;
        w->sync_cushion = opts->cushion < 0 ? 0 : opts->cushion > 2 ? 2 : opts->cushion;
        w->lead_us = opts->lead_us > 0 ? opts->lead_us : 3000;
        if (w->lead_us > 12000) w->lead_us = 12000;
    }
    for (int i = 0; i < 4; i++) {                                    /* the sticks at rest (each pad is a little off) */
        int v = (w->report[6 + 2 * i] | w->report[7 + 2 * i] << 8) - 0x800;
        w->center[i] = v > -300 && v < 300 ? v : 0;
    }
    pthread_mutex_init(&w->mu, NULL); pthread_cond_init(&w->cv, NULL); pthread_mutex_init(&w->enc_mu, NULL);
    w->enc_started = !pthread_create(&w->enc_thread, NULL, enc_main, w);
    w->started = w->enc_started && !pthread_create(&w->thread, NULL, sender, w);
    if (!w->started) { wupstream_close(w); return 0; }
    return w;
}

int wupstream_input(wupstream *w, wupstream_input_t *in) {
    pthread_mutex_lock(&w->mu); pump(w); pthread_mutex_unlock(&w->mu);
    const uint8_t *r = w->report;
    memset(in, 0, sizeof *in);
    memcpy(in->report, r, 128);
    in->buttons = (r[2] << 8 | r[3]) & ~1u;                          /* (bit 0 is SYNC: the pad's, not ours) */
    if (r[0x50] & 0x80) in->buttons |= WUPSTREAM_L3;
    if (r[0x50] & 0x40) in->buttons |= WUPSTREAM_R3;
    if (r[0x50] & 0x20) in->buttons |= WUPSTREAM_TV;
    int *st[4] = { &in->lx, &in->ly, &in->rx, &in->ry };
    for (int i = 0; i < 4; i++) *st[i] = (r[6 + 2 * i] | r[7 + 2 * i] << 8) - 0x800 - w->center[i];
    for (int i = 0; i < 3; i++) {
        in->accel[i] = (int16_t)(r[15 + 2 * i] | r[16 + 2 * i] << 8);
        in->gyro[i] = (int32_t)((uint32_t)(r[21 + 3 * i] | r[22 + 3 * i] << 8 | r[23 + 3 * i] << 16) << 8) >> 8;
    }
    in->volume = r[14];
    in->backlight = w->light_pad;
    /* The battery: the report's byte 5 is the pad's own continuous reading, byte 4 its power flags (bit 0: plugged in, bit
       6: charging); the console draws its battery symbol from these (the pad's firmware only passes them on). The scale is
       from the thresholds in the pad's power controller firmware (UMI_ section: 9 sets of 5, the lowest steps at 136-141,
       the highest at 147-158); a full battery read 166 on the pad, and 12 more while charging. */
    int raw = r[5] - (r[4] & 0x40 ? 12 : 0);
    in->battery = !r[5] ? -1 : raw <= 136 ? 0 : raw >= 158 ? 100 : (raw - 136) * 100 / 22;
    in->charging = r[4] >> 6 & 1; in->plugged = r[4] & 1;
    int n = 0, sx = 0, sy = 0;                                       /* ten touch samples: x, y (bit 15 = valid) */
    for (int i = 0; i < 10; i++) {
        int x = r[36 + 4 * i] | r[37 + 4 * i] << 8, y = r[38 + 4 * i] | r[39 + 4 * i] << 8;
        if (x & y & 0x8000) { sx += x & 0xfff; sy += y & 0xfff; n++; }
    }
    if (n) {                                                         /* (calibration measured on the pad) */
        int x = (sx / n - 107) * WUPSTREAM_W / (3980 - 107), y = (3895 - sy / n) * WUPSTREAM_H / (3895 - 155);
        in->touched = 1; in->tx = x < 0 ? 0 : x >= WUPSTREAM_W ? WUPSTREAM_W - 1 : x; in->ty = y < 0 ? 0 : y >= WUPSTREAM_H ? WUPSTREAM_H - 1 : y;
    }
    return w->gone ? -1 : 0;
}

/* encode the picture in w->pic and send it: at the next refresh slot, or at once (the cushion's repeats) */
/* each frame's slice data as the pad takes it: the payload after start code and NAL header, emulation prevention out */
static int slice_data(const x264_nal_t *nal, int nn, uint8_t *out, int *idr) {
    int len = 0;
    for (int i = 0; i < nn; i++) {
        if (nal[i].i_type != NAL_SLICE && nal[i].i_type != NAL_SLICE_IDR) continue;
        if (idr) *idr |= nal[i].i_type == NAL_SLICE_IDR;
        const uint8_t *d = nal[i].p_payload;
        int n = nal[i].i_payload, s = d[2] == 1 ? 3 : 4, zeros = 0;
        for (int k = s + 1; k < n; k++) {
            if (zeros >= 2 && d[k] == 3) { zeros = 0; continue; }
            zeros = d[k] ? 0 : zeros + 1;
            out[len++] = d[k];
        }
    }
    return len;
}
/* wup-ps5: a frame that shows the last picture again, exactly: every macroblock P_Skip (no residual, the predicted
   motion zero, as every neighbour is a skip: a copy, which the deblocking leaves alone). Without slice headers its bytes
   are the same whatever the pictures (the slice QP and CABAC start are fixed in the pad's profile), so it is made once,
   here, by a second encoder with the same settings: a keyframe, then the same picture at QP 51 (nothing left to code).
   The pad puts it in when a frame is not in by its refresh, so that its decoder never runs dry (it would stop until a
   keyframe, or start the late frame in the middle of the screen's scan: a torn, rolled picture). */
static int make_skip(x264_param_t p, uint8_t *out, int max) {
    p.i_log_level = X264_LOG_NONE;
    x264_t *e = x264_encoder_open(&p);
    x264_picture_t pic, o;
    if (!e || x264_picture_alloc(&pic, X264_CSP_I420, WUPSTREAM_W, WUPSTREAM_H)) { if (e) x264_encoder_close(e); return 0; }
    memset(pic.img.plane[0], 110, (size_t)pic.img.i_stride[0] * WUPSTREAM_H);
    memset(pic.img.plane[1], 128, (size_t)pic.img.i_stride[1] * WUPSTREAM_H / 2);
    memset(pic.img.plane[2], 128, (size_t)pic.img.i_stride[2] * WUPSTREAM_H / 2);
    x264_nal_t *nal; int nn, len = 0;
    static FILE *dump;                                               /* (WUPSTREAM_SKIP_DUMP: both frames, Annex B, to check) */
    if (!dump && getenv("WUPSTREAM_SKIP_DUMP")) dump = fopen(getenv("WUPSTREAM_SKIP_DUMP"), "wb");
    for (int f = 0; f < 2; f++) {
        pic.i_type = f ? X264_TYPE_P : X264_TYPE_IDR; pic.i_qpplus1 = f ? 52 : 0; pic.i_pts = f;
        if (x264_encoder_encode(e, &nal, &nn, &pic, &o) < 0) { len = 0; break; }
        for (int i = 0; dump && i < nn; i++) fwrite(nal[i].p_payload, 1, nal[i].i_payload, dump);
        if (f) { static uint8_t buf[65536]; len = slice_data(nal, nn, buf, NULL); if (len > max) len = 0; else memcpy(out, buf, (size_t)len); }
    }
    if (dump) { fclose(dump); dump = NULL; }
    x264_picture_clean(&pic); x264_encoder_close(e);
    return len;
}
static int cmp_dbl(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }
static void send_picture(wupstream *w, int at_once) {
    /* one frame per refresh of the pad's screen, sent from a fixed point of it */
    double t2 = now();
    if (at_once) w->next = w->send_at > t2 ? w->send_at : t2;      /* (wup-ps5: send_at, the even sending's time) */
    else {
        double k = ceil((t2 + 0.004 - w->vbase - w->phase) / w->vper), slot = w->vbase + w->phase + k * w->vper;
        if (slot - w->next < w->vper * 0.5) slot += w->vper;         /* (never two in one refresh) */
        /* The pad's decoder starts at most one frame per refresh, so it never catches up by itself: when more than the
           cushion waited there through a whole refresh (a big frame took longer than one to decode), let a refresh pass.
           Never on older readings: that empties its queue. */
        if (w->wait_prev > w->cushion) { slot += w->vper; w->skips++; w->wait_prev = -1; w->wait_cur = 7; w->wait_t = slot; }
        w->next = slot;
        /* the encoder has until 1 ms before then to have the next frame ready; else the last picture again */
        while ((t2 = now()) < w->next - 0.001 && !w->quit) {
            pump(w);                                                     /* (what the pad says, as it comes: the timing is in it) */
            pthread_mutex_unlock(&w->mu);
            if (w->next - 0.001 - t2 > 0.002) nap();
            pthread_mutex_lock(&w->mu);
        }
    }
    /* wup-ps5: the frame the encoder has ready, or (none, or a repeat asked for: at_once 2) the spare frame */
    w->took = at_once != 2 && w->enc_ready;
    if (!w->took && (!w->skip_len || !w->frame)) return;            /* (nothing to repeat yet) */
    const uint8_t *src = w->took ? w->slices : w->skip;
    const int len = w->took ? w->enc_len : w->skip_len, idr = w->took ? w->enc_idr : 0;
    if (w->took) { w->frame_bytes_sum += (unsigned long)len; w->frame_bytes_n++; if ((unsigned long)len > w->frame_bytes_max) w->frame_bytes_max = (unsigned long)len; }
    { int j = w->frame % 8;                                           /* kept, for packets the pad asks for again */
      uint8_t *d = realloc(w->kept[j].data, len ? len : 1);
      if (d) { memcpy(d, src, len); w->kept[j].data = d; w->kept[j].frame = w->frame; w->kept[j].len = len; w->kept[j].idr = idr; } }
    if (w->took && w->pacing) {                                      /* wup-ps5: capture -> encoded, for the delay */
        double l = w->enc_done_t - w->enc_pic_t;
        if (l >= 0 && l < 0.1) { w->lat[w->lat_i] = l; w->lat_i = (w->lat_i + 1) % 120; if (w->lat_n < 120) w->lat_n++; }
        if (w->send_at && now() > w->send_at + 0.0005) w->paced_late++;
    }
    if (w->took) { w->enc_ready = 0; pthread_cond_broadcast(&w->cv); }   /* (the encoder goes on with the next) */
    if (w->took) w->sent++; else if (!at_once) w->repeats++;   /* (fresh was cleared when the picture was taken) */   /* (the program goes on) */
    pthread_mutex_unlock(&w->mu);
    while ((t2 = now()) < w->next) if (w->next - t2 > 0.002) nap();
    if (w->rumble || w->rumble_sent) { char r[4] = { 'R', (char)w->rumble, 0, 0 }; put(w, r, 4); w->rumble_sent = w->rumble; }   /* (the motor stops 100 ms after the last "on") */
    /* spread over up to 4 ms: the pad's radio talks at 54 Mbit/s */
    double t0 = now(), span = 0.004 * (len + 1399) / 1400 / ((len + 1399) / 1400 + 1);
    int npk = (len + 1399) / 1400, j = w->frame % 8;
    for (int k = 0; k < npk; k++) {
        while (now() < t0 + span * k / npk) ;                       /* (sub-millisecond waits: sleeping is too coarse) */
        if (w->drop && rand() % w->drop == 0) continue;              /* (WUPSTREAM_DROP: a test of the pad asking again) */
        send_packet(w, j, k);
    }
    pthread_mutex_lock(&w->mu);
    w->frame++;
    if (idr) { w->extra = w->cushion; w->keys_sent++; }
}
/* The sender. The pad's decoder stops for good when a refresh comes and it has no frame queued (measured: every second
   or third time). So (1) a cushion of frames is kept waiting on the pad: after every keyframe the same picture goes
   CUSHION more times at once (each almost empty), and (2) every refresh gets a frame: the program's new picture, or,
   when it has none in time (it hitched, or runs at 30 a second), the last one again. */
/* wup-ps5: the pad keeps its screen in step with our frames, so each goes out the moment the program hands it over (no
   refresh slot to wait for: the pad moves its refresh to the frames instead). No new picture by the time the pad's
   queue would run dry (a refresh and a quarter, plus one per cushion frame: the program hitched), the last one again,
   so its decoder never stops; sooner would only make a picture too many, to be dropped again. Its queue is kept at the
   cushion. Fewer waiting through a whole refresh (a picture came after the refresh it was for): the picture goes twice,
   at once, or the next late one stops the decoder. More (two came within one refresh): the next picture is not sent,
   but only once it has stayed so for half a second, as a late one soon after evens it out by itself (each correction
   shows: a picture twice, or one left out). */
static void send_synced(wupstream *w) {
    /* (wup-ps5: a picture still being encoded is coming: up to 20 ms more for it) */
    while (!w->quit && !w->gone && !w->enc_ready
           && now() - w->last_send < w->vper * (1.25 + w->cushion) + (w->fresh || w->enc_busy ? 0.020 : 0)) {
        pump(w);
        pthread_mutex_unlock(&w->mu);
#ifdef _WIN32
        nap();
#else
        struct timespec t = { 0, 500000 }; nanosleep(&t, 0);     /* (half a millisecond: this is the frame's wait) */
#endif
        pthread_mutex_lock(&w->mu);
    }
    if (w->quit || w->gone) return;
    double t = now();
    if (w->wait_prev >= 0 && w->wait_prev <= w->cushion) w->over_since = 0;
    else if (w->wait_prev > w->cushion && !w->over_since) w->over_since = t;
    /* With none waiting on the pad, its spare frame (the last picture again, for a late frame) always leaves one frame
       too many queued there: the next picture is left out at once, so the repeat and the catch-up come together as one
       short hitch instead of two half a second apart */
    int answer_spare = 0;
    if (w->pad_cnt[5] != w->spares_seen) { answer_spare = w->cushion == 0 && w->pad_cnt[5] > w->spares_seen; w->spares_seen = w->pad_cnt[5]; }
    /* (wup-ps5: the frame ready is a reference for the next, so the encoder leaves out the picture after it instead) */
    if (w->enc_ready && !w->keyframe && !w->drop_req && (answer_spare || (w->over_since && t - w->over_since > 0.5))) {
        w->drop_req = 1;
        w->wait_prev = -1; w->wait_cur = 7; w->wait_t = t; w->over_since = 0;
    }
    /* Even sending: the decoding and encoding before this take 8 to 13 ms and more on the console, varying from frame
       to frame, and the pad's screen sync locks to when frames arrive: so a frame goes out at a fixed delay after its
       capture, on a 60 Hz grid fitted to the capture times (they come from 1 ms polling), the delay covering all but
       the slowest fiftieth of the frames (measured: capture -> encoded, the last 120). A slower one goes at once. */
    w->send_at = 0;
    if (w->enc_ready && w->enc_pic_t > 0) {
        double per = w->src_per > 0 ? w->src_per : 1 / 60.0, want = w->grid_t + per;
        if (!w->grid_t || fabs(w->enc_pic_t - want) > per / 2) w->grid_t = w->enc_pic_t;    /* (a start, or the source jumped) */
        else w->grid_t = want + (w->enc_pic_t - want) / 16;
        /* The delay starts generous and comes down slowly: every change moves every frame's arrival on the pad, and its
           screen sync follows easily when frames come earlier (its refresh gets shorter: room to spare) but only
           ~0.2 ms a second when they come later (its last line is near its longest at 59.94 Hz). Late frames, sent at
           once, are what its sync aims at, so a delay too short had it chasing them out of lock (a third of the frames
           late at 9.7 ms, measured on 4.51), and one that rose to catch up did the same. So: 16 ms; after 5 s the
           slowest of the last 120 plus 2 ms; then down (toward the target, up to 2 ms every 5 s) while under 0.5% are late, up 0.5 ms (rare)
           over 2%. A frame later than that goes at once (the pad's spare frame covers it). */
        if (!w->pace_d) { w->pace_d = 0.016; w->pace_t = t; }
        /* With a frame buffered on the pad (cushion 1+) a late frame still has a refresh to spare, so the delay need
           not cover the slowest: ~93% plus 1 ms (under the tenth the pad's sync leaves out, so it doesn't chase the late
           ones), 8-10 ms less at 720p (measured on 4.51). With none buffered, the slowest plus 2 ms. */
        const int buffered = w->cushion > 0;
        if (!w->pace_set && w->lat_n >= 120 && t - w->pace_t > 5) {
            double s[120]; memcpy(s, w->lat, sizeof s); qsort(s, 120, sizeof *s, cmp_dbl);
            const double d = buffered ? s[111] + 0.001 : s[119] + 0.002;
            w->pace_d = d < 0.006 ? 0.006 : d > 0.030 ? 0.030 : d;
            w->pace_set = 1; w->pace_t = t; w->pace_late0 = w->paced_late; w->pace_sent0 = w->sent;
        } else if (w->pace_set && t - w->pace_t > 5) {
            const unsigned long late = w->paced_late - w->pace_late0, sent = (unsigned long)w->sent - w->pace_sent0;
            /* The frames got slower (a heavier scene): straight up to the measured target in one step, as creeping up
               left 80% of the frames late at 720p (measured on 4.51), which threw the pad's sync off for good */
            double s[120]; memcpy(s, w->lat, sizeof s); qsort(s, 120, sizeof *s, cmp_dbl);
            double target = buffered ? s[111] + 0.001 : s[119] + 0.002;
            target = target > 0.030 ? 0.030 : target;
            /* down no further than the second highest target of the last 20 s: the last 2 s alone (120 frames) let a calm
               moment take it down and the next burst of action come late (6% late at 720p, 2026-11-30) */
            w->pace_peak[w->pace_peak_i] = target; w->pace_peak_i = (w->pace_peak_i + 1) % 4;
            double pk[4]; memcpy(pk, w->pace_peak, sizeof pk); qsort(pk, 4, sizeof *pk, cmp_dbl);
            const double floor_d = pk[2];                            /* (the second highest: one stray frame doesn't hold it up) */
            if (target > w->pace_d + 0.001) { w->pace_d = target; w->pace_t = t; w->pace_late0 = w->paced_late; w->pace_sent0 = w->sent; }
            else {
            const unsigned long up = buffered ? 12 : 50, down = buffered ? 33 : 200;   /* (over 8% / 2% late: up; under 3% / 0.5%: down) */
            if (sent > 100 && late * up > sent && w->pace_d < 0.030) w->pace_d += 0.0005;
            /* Down: toward the measured target (the second highest of the last 20 s) at up to 2 ms every 5 s (the pad's sync follows frames that come earlier
               easily: its refresh gets shorter), then on by 0.25 ms. (0.25 ms only took ~3 minutes to come back from
               a busy scene's 30 ms to 20, all of it input lag: 720p, 2026-11-30) */
            else if (sent > 100 && late * down < sent && w->pace_d > 0.006) {
                const double d = w->pace_d - floor_d > 0.002 ? 0.002 : w->pace_d - floor_d > 0.00025 ? w->pace_d - floor_d : 0.00025;
                w->pace_d -= d;
            }
            w->pace_t = t; w->pace_late0 = w->paced_late; w->pace_sent0 = w->sent;
            }
        }
        w->send_at = w->grid_t + w->pace_d;
        w->pacing = 1;
    }
    send_picture(w, 1);
    w->send_at = 0;
    w->last_send = now();
    if (w->wait_prev >= 0 && w->wait_prev < w->cushion && !w->keyframe && w->extra == 0) {
        send_picture(w, 2); w->filled++;
        w->wait_prev = -1; w->wait_cur = 7; w->wait_t = now();
    }
}
/* wup-ps5: the encoder: each picture as it comes, into w->slices for the sender (one at a time: it waits until the
   sender has taken the last). A picture the sender asked to leave out (drop_req) is not encoded. */
static void *enc_main(void *arg) {
    wupstream *w = arg;
    if (w->on_thread) w->on_thread("encoder");
    static FILE *dump;
    if (!dump && getenv("WUPSTREAM_DUMP")) dump = fopen(getenv("WUPSTREAM_DUMP"), "wb");
    pthread_mutex_lock(&w->mu);
    while (!w->quit) {
        if (!w->fresh || w->enc_ready || w->gone) { pthread_cond_wait(&w->cv, &w->mu); continue; }
        if (w->drop_req && !w->keyframe) {
            w->drop_req = 0; w->fresh = 0; w->dropped++; w->last_send = now(); pthread_cond_broadcast(&w->cv);
            continue;
        }
        const double t = now();
        const int key = w->keyframe && t - w->last_key > 0.25;      /* (asked for at 200 Hz while one is on its way) */
        if (key) { w->keyframe = 0; w->last_key = t; }
        for (int p = 0; p < 3; p++)                                  /* the picture taken: the program may hand over the next */
            memcpy(w->epic.img.plane[p], w->pic.img.plane[p], (size_t)w->pic.img.i_stride[p] * (p ? WUPSTREAM_H / 2 : WUPSTREAM_H));
        w->epic.i_type = key ? X264_TYPE_IDR : X264_TYPE_AUTO; w->epic.i_pts = w->enc_pts++;
        const double pic_t = w->pic_t;
        w->fresh = 0; w->enc_busy = 1; pthread_cond_broadcast(&w->cv);
        pthread_mutex_lock(&w->enc_mu);
        pthread_mutex_unlock(&w->mu);
        x264_nal_t *nal; int nn; x264_picture_t out;
        const double te = now();
        const int enc_ok = x264_encoder_encode(w->enc, &nal, &nn, &w->epic, &out) >= 0;
        {   /* (WUPSTREAM_ENC_SLOW_MS: a slower encoder, as the console's at busy scenes, to test the sending against) */
            static double slow = -1; if (slow < 0) slow = getenv("WUPSTREAM_ENC_SLOW_MS") ? atof(getenv("WUPSTREAM_ENC_SLOW_MS")) / 1000 : 0;
            if (slow > 0) { double u = te + slow * (0.8 + 0.4 * rand() / RAND_MAX); while (now() < u) ; }
        }
        const double done = now();
        int idr = 0;
        const int len = enc_ok ? slice_data(nal, nn, w->slices, &idr) : 0;   /* slices: payload only, unescaped */
        for (int i = 0; enc_ok && dump && i < nn; i++) fwrite(nal[i].p_payload, 1, nal[i].i_payload, dump);
        pthread_mutex_unlock(&w->enc_mu);
        pthread_mutex_lock(&w->mu);
        w->enc_busy = 0;
        if (enc_ok && len > 0) {
            const double d = (done - te) * 1000; w->enc_sum += d; w->enc_n++; if (d > w->enc_max) w->enc_max = d;
            w->enc_len = len; w->enc_idr = idr; w->enc_pic_t = pic_t; w->enc_done_t = done; w->enc_ready = 1;
        } else if (key) w->keyframe = 1;                             /* (again with the next picture) */
        pthread_cond_broadcast(&w->cv);
    }
    pthread_mutex_unlock(&w->mu);
    return NULL;
}
static void *sender(void *arg) {
    wupstream *w = arg;
    if (w->on_thread) w->on_thread("sender");
    pthread_mutex_lock(&w->mu);
    while (!w->quit) {
        pump(w);
        if (!w->have_pic || w->gone || (!w->frame && !w->enc_ready)) { pthread_mutex_unlock(&w->mu); nap(); pthread_mutex_lock(&w->mu); continue; }
        if (w->sync && w->pad_sync) send_synced(w);
        else send_picture(w, 0);
        while (w->extra > 0 && !w->quit) { w->extra--; send_picture(w, 2); }
    }
    pthread_mutex_unlock(&w->mu);
    return NULL;
}

int wupstream_frame(wupstream *w, const void *pixels, int stride, int format) {
    pthread_mutex_lock(&w->mu);
    while (w->fresh && !w->gone) pthread_cond_wait(&w->cv, &w->mu);  /* (the one before is on its way: one per refresh) */
    if (w->gone) { pthread_mutex_unlock(&w->mu); return -1; }
    const uint8_t *px = pixels;
    int ri = format == WUPSTREAM_BGRA ? 2 : 0, bi = 2 - ri;
    uint8_t *Y = w->pic.img.plane[0], *U = w->pic.img.plane[1], *V = w->pic.img.plane[2];
    for (int y = 0; y < WUPSTREAM_H; y++)                                 /* RGB -> I420 (BT.601, limited range) */
        for (int x = 0; x < WUPSTREAM_W; x++) {
            const uint8_t *p = px + y * stride + x * 4;
            int r = p[ri], g = p[1], b = p[bi];
            Y[y * w->pic.img.i_stride[0] + x] = (uint8_t)(((66 * r + 129 * g + 25 * b + 128) >> 8) + 16);
            if (!(x & 1) && !(y & 1)) {
                U[y / 2 * w->pic.img.i_stride[1] + x / 2] = (uint8_t)(((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128);
                V[y / 2 * w->pic.img.i_stride[2] + x / 2] = (uint8_t)(((112 * r - 94 * g - 18 * b + 128) >> 8) + 128);
            }
        }
    w->fresh = w->have_pic = 1; pthread_cond_broadcast(&w->cv);   /* (wup-ps5: the encoder) */
    while (w->fresh && !w->gone) pthread_cond_wait(&w->cv, &w->mu);  /* until it has gone out: this paces the program */
    int r = w->gone ? -1 : 0;
    pthread_mutex_unlock(&w->mu);
    return r;
}

/* wup-ps5 */
int wupstream_frame_i420(wupstream *w, const uint8_t *const planes[3], const int strides[3], int wait) {
    return wupstream_frame_i420_at(w, planes, strides, wait, 0);
}
int wupstream_frame_i420_at(wupstream *w, const uint8_t *const planes[3], const int strides[3], int wait, double captured) {
    pthread_mutex_lock(&w->mu);
    if (wait) while (w->fresh && !w->gone) pthread_cond_wait(&w->cv, &w->mu);
    if (w->gone) { pthread_mutex_unlock(&w->mu); return -1; }
    for (int p = 0; p < 3; p++) {                                    /* (the encoder takes w->pic under this lock) */
        int rows = p ? WUPSTREAM_H / 2 : WUPSTREAM_H, cols = p ? WUPSTREAM_W / 2 : WUPSTREAM_W;
        for (int y = 0; y < rows; y++) memcpy(w->pic.img.plane[p] + y * w->pic.img.i_stride[p], planes[p] + y * strides[p], (size_t)cols);
    }
    w->fresh = w->have_pic = 1; pthread_cond_broadcast(&w->cv);   /* (the encoder) */
    w->pic_t = captured > 0 ? captured : now();
    {   /* the program's frame rate: the steady intervals between pictures (a hitch's gap left out), averaged over 2 s */
        double t = w->pic_t, d = t - w->src_t;
        if (w->src_t && d > 0.012 && d < 0.021) { w->src_sum += d; w->src_n++; }
        w->src_t = t;
        if (w->src_n >= 120) { w->src_per = w->src_sum / w->src_n; w->src_sum = 0; w->src_n = 0; }
    }
    if (wait) while (w->fresh && !w->gone) pthread_cond_wait(&w->cv, &w->mu);
    int r = w->gone ? -1 : 0;
    pthread_mutex_unlock(&w->mu);
    return r;
}

int wupstream_audio(wupstream *w, const int16_t *lr, int frames) {
    pthread_mutex_lock(&w->mu); pump(w); pthread_mutex_unlock(&w->mu);
    if (w->gone) return -1;
    const uint8_t *src = (const uint8_t *)lr;
    int n = frames * 4;
    uint8_t pkt[8 + 1408] = { 'A' };
    while (w->napart + n >= 16) {                                    /* whole 16-byte blocks, up to 1408 bytes each */
        int take = (w->napart + n) / 16 * 16;
        if (take > 1408) take = 1408;
        memcpy(pkt + 4, &w->aseq, 4); w->aseq++;
        memcpy(pkt + 8, w->apart, w->napart);
        memcpy(pkt + 8 + w->napart, src, take - w->napart);
        src += take - w->napart; n -= take - w->napart; w->napart = 0;
        put(w, pkt, 8 + take);
    }
    memcpy(w->apart + w->napart, src, n); w->napart += n;
    return 0;
}

int wupstream_mic(wupstream *w, int16_t *samples, int max) {
    pthread_mutex_lock(&w->mu);
    if (!w->mic) { w->mic = 1; w->last_hello = 0; }                  /* (asked for with the next hello) */
    pump(w);
    int n = w->mic_n < max ? w->mic_n : max;
    for (int i = 0; i < n; i++) samples[i] = w->micbuf[(w->mic_w + 48000 - w->mic_n + i) % 48000];
    w->mic_n -= n;
    pthread_mutex_unlock(&w->mu);
    return n;
}

/* The GamePad's encoder sends bare slice data (as its decoder takes it): here each frame becomes an access unit of an
   ordinary H.264 stream: the parameter sets (640 x 480, Main, CABAC, one reference, constrained intra prediction), a
   slice header (QP 32, the deblocking filter on, no offsets), then the data with emulation prevention. The first frame
   of every run of the encoder is a keyframe (an I slice, written as an IDR); the rest are P slices. These settings
   are the encoder's own: with them a decoder's picture equals the encoder's reference picture (pulled from the pad's
   memory and compared, 2026-11-24); with constrained intra prediction or the filter off it decodes without an error
   but drifts: flat patches, colours washing out. */
typedef struct { uint8_t b[8]; int n; } bits_t;
static void put_bits(bits_t *w, int count, unsigned v) { for (int i = count - 1; i >= 0; i--, w->n++) if (v >> i & 1) w->b[w->n / 8] |= 0x80 >> w->n % 8; }
static void put_ue(bits_t *w, unsigned v) { int len = 0; for (unsigned t = v + 1; t > 1; t >>= 1) len++; put_bits(w, len, 0); put_bits(w, len + 1, v + 1); }
int wupstream_camera(wupstream *w, uint8_t *h264, int max) {
    static const uint8_t sets[] = { 0, 0, 0, 1, 0x67, 0x4d, 0x00, 0x1f, 0xda, 0x02, 0x80, 0xf6, 0x40, 0, 0, 0, 1, 0x68, 0xee, 0x06, 0x7a };
    pthread_mutex_lock(&w->mu);
    if (!w->cam) { w->cam = 1; w->last_hello = 0; }                  /* (asked for with the next hello) */
    pump(w);
    int n = 0;
    while (w->cam_n && !n) {
        const uint8_t *d = w->camq[w->cam_r].d; int len = w->camq[w->cam_r].len, z = 0;
        if (w->camq[w->cam_r].run != w->cam_run_out) { w->cam_run_out = w->camq[w->cam_r].run; w->cam_fn = 0; w->cam_idr++; }   /* a run's first frame */
        if (max >= (int)sizeof sets + 5 + (len + 8) * 3 / 2) {       /* (room for every byte escaped) */
            int key = !w->cam_fn;
            bits_t hd = { { 0 }, 0 };
            put_ue(&hd, 0); put_ue(&hd, key ? 7 : 5); put_ue(&hd, 0); put_bits(&hd, 4, (unsigned)w->cam_fn & 15);   /* first macroblock, I or P, the set, frame_num */
            if (key) { put_ue(&hd, (unsigned)w->cam_idr & 1); put_bits(&hd, 2, 0); }   /* idr_pic_id (two in a row must differ); no marking */
            else put_bits(&hd, 3, 0), put_ue(&hd, 0);                /* (one reference, in order, no marking; cabac_init_idc 0) */
            put_ue(&hd, 0); put_ue(&hd, 0); put_ue(&hd, 0); put_ue(&hd, 0);   /* slice_qp_delta 0; the filter on, both offsets 0 */
            while (hd.n % 8) put_bits(&hd, 1, 1);                    /* (cabac alignment) */
            memcpy(h264, sets, sizeof sets); n = sizeof sets;
            h264[n++] = 0; h264[n++] = 0; h264[n++] = 0; h264[n++] = 1; h264[n++] = key ? 0x65 : 0x61;
            for (int i = 0; i < hd.n / 8 + len; i++) {
                uint8_t c = i < hd.n / 8 ? hd.b[i] : d[i - hd.n / 8];
                if (z >= 2 && c <= 3) { h264[n++] = 3; z = 0; }
                h264[n++] = c; z = c ? 0 : z + 1;
            }
            w->cam_fn++;
        }
        w->cam_r = (w->cam_r + 1) % CAMQ; w->cam_n--;                /* (too big for the caller's buffer: dropped) */
    }
    pthread_mutex_unlock(&w->mu);
    return n;
}

void wupstream_backlight(wupstream *w, int level, int keep) {
    if (level > 6) level = 6;
    pthread_mutex_lock(&w->mu); w->light = level < 1 ? 0x40 : level | (keep ? 0x80 : 0); w->last_hello = 0; pthread_mutex_unlock(&w->mu);
}

void wupstream_rumble(wupstream *w, int on) {
    pthread_mutex_lock(&w->mu);
    if (w->rumble != (on != 0)) { char r[4] = { 'R', (char)(on != 0), 0, 0 }; put(w, r, 4); }   /* at once; the sender says it again with every frame */
    w->rumble = on != 0;
    pthread_mutex_unlock(&w->mu);
}

void wupstream_close(wupstream *w) {
    if (!w) return;
    if (w->started) {
        pthread_mutex_lock(&w->mu); w->quit = 1; pthread_cond_broadcast(&w->cv); pthread_mutex_unlock(&w->mu);
        pthread_join(w->thread, NULL);
    }
    if (w->enc_started) {
        pthread_mutex_lock(&w->mu); w->quit = 1; pthread_cond_broadcast(&w->cv); pthread_mutex_unlock(&w->mu);
        pthread_join(w->enc_thread, NULL);
    }
    if (w->pad.sin_addr.s_addr) for (int i = 0; i < 3; i++) put(w, "Q", 1);
    if (getenv("WUPSTREAM_DEBUG") && w->cam) fprintf(stderr, "wupstream: camera: %d frames not in step (not passed on), %d restarts asked for\n", w->cam_lost, w->cam_restarts);
    if (getenv("WUPSTREAM_DEBUG")) fprintf(stderr, "wupstream: %u frames, %d refreshes skipped for the pad's decoder, refresh %.3f ms, %d refreshes filled with the last picture again, %d packets sent again\n", w->frame, w->skips, w->vper * 1000, w->repeats, w->resent);
    if (w->enc) { x264_picture_clean(&w->pic); x264_picture_clean(&w->epic); x264_encoder_close(w->enc); }
    for (int i = 0; i < 8; i++) free(w->kept[i].data);
    closesocket(w->sock); free(w->slices); free(w);
}

/* wup-ps5 */
void wupstream_sync_info(wupstream *w, wupstream_sync_t *out) {
    memset(out, 0, sizeof *out);
    pthread_mutex_lock(&w->mu);
    out->pad_sync = w->sync && w->pad_sync; out->locked = out->pad_sync && w->pad_locked;
    out->err_us = w->pad_err; out->field = w->pad_field;
    out->source_hz = w->src_per > 0 ? 1 / w->src_per : 0;
    out->sent = (unsigned long)w->sent; out->repeats = (unsigned long)w->repeats; out->dropped = w->dropped; out->filled = w->filled;
    out->keyframes = w->keys_sent;
    out->pace_ms = w->pace_d * 1000; out->paced_late = w->paced_late;
    for (int i = 0; i < 6; i++) out->pad[i] = w->pad_cnt[i];
    out->skip_bytes = w->skip_len;
    out->frame_kb_max = w->frame_bytes_max / 1024.0; out->frame_kb_avg = w->frame_bytes_n ? w->frame_bytes_sum / 1024.0 / w->frame_bytes_n : 0;
    w->frame_bytes_max = w->frame_bytes_sum = w->frame_bytes_n = 0;
    out->enc_ms_avg = w->enc_n ? w->enc_sum / w->enc_n : 0; out->enc_ms_max = w->enc_max;
    w->enc_sum = w->enc_max = 0; w->enc_n = 0;
    pthread_mutex_unlock(&w->mu);
}

/* wup-ps5 */
void wupstream_set_quality(wupstream *w, float crf, int kbps) {
    pthread_mutex_lock(&w->enc_mu);                                  /* (the encoder runs under this lock) */
    x264_param_t p;
    x264_encoder_parameters(w->enc, &p);
    if (crf > 0) p.rc.f_rf_constant = crf;
    if (kbps > 0) { p.rc.i_vbv_max_bitrate = kbps; p.rc.i_vbv_buffer_size = kbps / 60; }
    x264_encoder_reconfig(w->enc, &p);
    pthread_mutex_unlock(&w->enc_mu);
}
void wupstream_set_sync(wupstream *w, int sync, int cushion, int lead_us) {
    pthread_mutex_lock(&w->mu);
    w->sync = sync != 0;
    w->sync_cushion = cushion < 0 ? 0 : cushion > 2 ? 2 : cushion;
    w->lead_us = lead_us < 500 ? 500 : lead_us > 12000 ? 12000 : lead_us;
    w->cushion = w->sync && w->pad_sync ? w->sync_cushion : 2;
    w->last_hello = 0;                                               /* (the pad hears it at once) */
    pthread_mutex_unlock(&w->mu);
}

/* wup-ps5: another x264 preset while it runs (the preset can't be reconfigured): a new encoder with the running one's
   rate settings, started with a keyframe (the pad's picture restarts there, one frame) */
/* The new encoder is opened beside the running one (an open takes a while: under the encoder's lock the frames waited
   for it), then swapped in between two frames. Its first frame is a keyframe by itself; asking for one more made two
   in a row, each squeezed into a frame's worth of the rate (a blurred picture, twice). */
int wupstream_set_encoder(wupstream *w, const char *preset, int aq) {
    x264_param_t cur, p;
    pthread_mutex_lock(&w->enc_mu);                                  /* (the encoder thread encodes under this lock) */
    x264_encoder_parameters(w->enc, &cur);
    pthread_mutex_unlock(&w->enc_mu);
    pad_params(&p, preset, aq);
    p.i_width = cur.i_width; p.i_height = cur.i_height; p.i_csp = cur.i_csp; p.i_fps_num = cur.i_fps_num; p.i_fps_den = cur.i_fps_den;
    p.rc.i_rc_method = cur.rc.i_rc_method; p.rc.f_rf_constant = cur.rc.f_rf_constant;
    p.rc.i_vbv_max_bitrate = cur.rc.i_vbv_max_bitrate; p.rc.i_vbv_buffer_size = cur.rc.i_vbv_buffer_size;
    p.i_log_level = cur.i_log_level;
    extra_params(&p, w->x264_extra);
    x264_param_apply_profile(&p, "high");
    x264_t *e = x264_encoder_open(&p);
    if (!e) return -1;
    pthread_mutex_lock(&w->enc_mu);
    x264_t *old = w->enc; w->enc = e;
    pthread_mutex_unlock(&w->enc_mu);
    x264_encoder_close(old);
    return 0;
}
