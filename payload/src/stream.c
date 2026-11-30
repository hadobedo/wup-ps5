// SPDX-License-Identifier: GPL-3.0-or-later
#include "stream.h"
#include "overlay.h"
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define AU_MAX (4u << 20)                                   /* one access unit from the console's encoder */

/* The capture is drained by a thread of its own (read_main) into this queue, the decoder takes from it: the console's
   capture ring is small, and when it fills (a reader that waits on decoding) the service ends the capture with
   0x81950004 ("overrun"), a second of reopening, a keyframe. A decoder that falls behind drops the queue instead and
   goes on from the next keyframe (asked for): a lower frame rate on the GamePad, not a lost capture. */
#define QMAX 3                                              /* (50 ms at most: delay builds up while it fills) */
typedef struct { uint8_t *data; int n, idr; double captured; } au_t;

struct stream {
    cap *cap;
    wupstream *w;
    const wup_config *cfg;
    pthread_t video_thread, audio_thread, read_thread;
    int video_started, audio_started, read_started;
    pthread_mutex_t q_mu; pthread_cond_t q_cv;
    au_t q[QMAX]; int q_head, q_n;
    atomic_int want_key;                                    /* the decoder asks the reader for a keyframe */
    atomic_int quit, lost;
    pthread_mutex_t stats_mu;
    stream_stats stats;
    // the 854x480 I420 picture handed to libwupstream
    uint8_t *planes[3];
    int strides[3];
};

static void make_planes(stream *s)
{
    s->strides[0] = WUPSTREAM_W; s->strides[1] = s->strides[2] = WUPSTREAM_W / 2;
    s->planes[0] = malloc((size_t)WUPSTREAM_W * WUPSTREAM_H * 3 / 2);
    s->planes[1] = s->planes[0] + WUPSTREAM_W * WUPSTREAM_H;
    s->planes[2] = s->planes[1] + WUPSTREAM_W * WUPSTREAM_H / 4;
}

// A still picture for when there is no capture: dark blue with a lighter band, so a working GamePad link is visible.
static void no_picture(stream *s, int t)
{
    uint8_t *Y = s->planes[0], *U = s->planes[1], *V = s->planes[2];
    for (int y = 0; y < WUPSTREAM_H; y++) {
        const int band = y > 200 && y < 280;
        memset(Y + y * s->strides[0], band ? 90 : 40, WUPSTREAM_W);
    }
    // a slow dot moving along the band: the stream is alive
    const int x0 = (t * 4) % (WUPSTREAM_W - 40);
    for (int y = 220; y < 260; y++) memset(Y + y * s->strides[0] + x0, 200, 40);
    memset(U, 150, (size_t)WUPSTREAM_W * WUPSTREAM_H / 4);
    memset(V, 115, (size_t)WUPSTREAM_W * WUPSTREAM_H / 4);
}

// A moving test pattern (the simulator's sim_pattern): colour bars and a box that bounces.
static void test_pattern(stream *s, int t)
{
    static const uint8_t bars[8][3] = {{235, 128, 128}, {210, 16, 146}, {170, 166, 16}, {145, 54, 34},
                                       {106, 202, 222}, {81, 90, 240}, {41, 240, 110}, {16, 128, 128}};
    for (int y = 0; y < WUPSTREAM_H; y++)
        for (int x = 0; x < WUPSTREAM_W; x++) {
            const uint8_t *c = bars[x * 8 / WUPSTREAM_W];
            s->planes[0][y * s->strides[0] + x] = c[0];
            if (!(x & 1) && !(y & 1)) {
                s->planes[1][y / 2 * s->strides[1] + x / 2] = c[1];
                s->planes[2][y / 2 * s->strides[2] + x / 2] = c[2];
            }
        }
    const int bx = abs((t * 5) % (2 * (WUPSTREAM_W - 80)) - (WUPSTREAM_W - 80)), by = abs((t * 3) % (2 * (WUPSTREAM_H - 80)) - (WUPSTREAM_H - 80));
    for (int y = by; y < by + 80; y++) memset(s->planes[0] + y * s->strides[0] + bx, 255, 80);
}

static void add_stat(stream *s, unsigned long *field, unsigned long n)
{
    pthread_mutex_lock(&s->stats_mu); *field += n; pthread_mutex_unlock(&s->stats_mu);
}

static void q_clear(stream *s) { while (s->q_n) { free(s->q[s->q_head].data); s->q_head = (s->q_head + 1) % QMAX; s->q_n--; } }

static void *read_main(void *arg)
{
    stream *s = arg;
    if (s->cfg->thread_priority) plat_boost_thread("capture");
    uint8_t *au = malloc(AU_MAX);
    int skipping = 1;                                           /* (to the first keyframe) */
    double last_ask = 0;
    while (au && !atomic_load(&s->quit)) {
        int idr = 0;
        const int n = cap_read_video(s->cap, au, AU_MAX, &idr);
        if (n < 0) { plat_log("video: capture lost (%d)\n", n); atomic_store(&s->lost, 1); break; }
        if (n == 0) { plat_sleep_ms(1); continue; }
        const double now = plat_now();                          /* (the console's frame as it came: the even sending's clock) */
        pthread_mutex_lock(&s->stats_mu);
        s->stats.frames_in++;
        if ((unsigned long)n > s->stats.au_max) s->stats.au_max = (unsigned long)n;
        pthread_mutex_unlock(&s->stats_mu);
        if (atomic_exchange(&s->want_key, 0)) skipping = 1;     /* (the decoder lost the thread: from the next keyframe) */
        pthread_mutex_lock(&s->q_mu);
        if (s->q_n == QMAX) {                                   /* the decoder is QMAX behind: drop, go on from a keyframe */
            add_stat(s, &s->stats.frames_skipped, (unsigned long)s->q_n);
            q_clear(s);
            skipping = 1;
            add_stat(s, &s->stats.overflows, 1);
        }
        if (skipping && !idr) {
            pthread_mutex_unlock(&s->q_mu);
            add_stat(s, &s->stats.frames_skipped, 1);
            if (now - last_ask > 0.3) { cap_request_keyframe(s->cap); last_ask = now; add_stat(s, &s->stats.keyframes_asked, 1); }
            continue;
        }
        skipping = 0;
        uint8_t *copy = malloc((size_t)n + AV_INPUT_BUFFER_PADDING_SIZE);
        if (copy) {
            memcpy(copy, au, (size_t)n);
            memset(copy + n, 0, AV_INPUT_BUFFER_PADDING_SIZE);
            s->q[(s->q_head + s->q_n) % QMAX] = (au_t){copy, n, idr, now};
            s->q_n++;
            pthread_mutex_lock(&s->stats_mu);
            if ((unsigned long)s->q_n > s->stats.queue_max) s->stats.queue_max = (unsigned long)s->q_n;
            pthread_mutex_unlock(&s->stats_mu);
            pthread_cond_signal(&s->q_cv);
        }
        pthread_mutex_unlock(&s->q_mu);
    }
    free(au);
    pthread_mutex_lock(&s->q_mu); pthread_cond_broadcast(&s->q_cv); pthread_mutex_unlock(&s->q_mu);
    return NULL;
}

static void *video_main(void *arg)
{
    stream *s = arg;
    if (!s->cap) {                                              /* no console picture: the still frame, 30 a second */
        for (int t = 0; !atomic_load(&s->quit); t++) {
            if (s->cfg->sim_pattern) test_pattern(s, t); else no_picture(s, t);
            overlay_draw(s->planes, s->strides, plat_now());
        if (wupstream_frame_i420(s->w, (const uint8_t *const *)s->planes, s->strides, 0) < 0) break;
            plat_sleep_ms(s->cfg->sim_pattern ? 16 : 33);
        }
        return NULL;
    }
    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    AVCodecContext *dec = codec ? avcodec_alloc_context3(codec) : NULL;
    AVFrame *frame = av_frame_alloc();
    AVPacket *pkt = av_packet_alloc();
    struct SwsContext *sws = NULL;
    if (!dec || !frame || !pkt) { plat_log("video: out of memory\n"); atomic_store(&s->lost, 1); goto done; }
    dec->flags |= AV_CODEC_FLAG_LOW_DELAY;
    dec->flags2 |= AV_CODEC_FLAG2_FAST;
    dec->thread_count = 1;                                      /* (frame threads would add a frame of delay each) */
    /* 720p and up: no deblocking (the picture is shrunk to 854x480 anyway, where its effect hardly shows; it is a large
       part of decoding: 720p was the PS5's bottleneck, ~10 ms a frame on 4.51) */
    if (s->cfg->capture_height >= 720) dec->skip_loop_filter = AVDISCARD_ALL;
    if (avcodec_open2(dec, codec, NULL) < 0) { plat_log("video: the H.264 decoder did not open\n"); atomic_store(&s->lost, 1); goto done; }

    double last_ask = 0, ms_sum = 0, dec_sum = 0, dec_max = 0, sc_sum = 0, sc_max = 0;
    int ms_n = 0;
    if (s->cfg->thread_priority) plat_boost_thread("video");
    while (!atomic_load(&s->quit)) {
        pthread_mutex_lock(&s->q_mu);                           /* the next frame the reader queued */
        while (!s->q_n && !atomic_load(&s->quit) && !atomic_load(&s->lost)) {
            struct timespec until; clock_gettime(CLOCK_REALTIME, &until);
            until.tv_nsec += 50000000; if (until.tv_nsec >= 1000000000) { until.tv_sec++; until.tv_nsec -= 1000000000; }
            pthread_cond_timedwait(&s->q_cv, &s->q_mu, &until);
        }
        if (!s->q_n) { pthread_mutex_unlock(&s->q_mu); if (atomic_load(&s->lost)) break; continue; }
        const au_t a = s->q[s->q_head];
        s->q_head = (s->q_head + 1) % QMAX; s->q_n--;
        pthread_mutex_unlock(&s->q_mu);
        const double captured = a.captured;
        const double t0 = plat_now();
        if (s->cfg->sim_slow_ms) plat_sleep_ms(s->cfg->sim_slow_ms);   /* (simulator: a decoder too slow, to test the queue) */
        pkt->data = a.data; pkt->size = a.n;
        const int sent = avcodec_send_packet(dec, pkt);
        free(a.data);
        if (sent < 0) {
            add_stat(s, &s->stats.decode_errors, 1);
            atomic_store(&s->want_key, 1);                      /* (the reader goes on from the next keyframe) */
            continue;
        }
        double t_dec = 0;
        while (avcodec_receive_frame(dec, frame) == 0) {
            if (!t_dec) { t_dec = (plat_now() - t0) * 1000; dec_sum += t_dec; if (t_dec > dec_max) dec_max = t_dec; }
            if (frame->decode_error_flags || (frame->flags & AV_FRAME_FLAG_CORRUPT)) {
                add_stat(s, &s->stats.decode_errors, 1);
                const double now = plat_now();
                if (now - last_ask > 0.5) { atomic_store(&s->want_key, 1); last_ask = now; }
            }
            sws = sws_getCachedContext(sws, frame->width, frame->height, (enum AVPixelFormat)frame->format, WUPSTREAM_W,
                                       WUPSTREAM_H, AV_PIX_FMT_YUV420P, s->cfg->scaler == SCALER_BILINEAR ? SWS_BILINEAR : s->cfg->scaler == SCALER_BICUBIC ? SWS_BICUBIC : SWS_LANCZOS, NULL, NULL, NULL);
            if (!sws) { plat_log("video: no scaler for %dx%d format %d\n", frame->width, frame->height, frame->format); continue; }
            const double t_sc = plat_now();
            sws_scale(sws, (const uint8_t *const *)frame->data, frame->linesize, 0, frame->height, s->planes, s->strides);
            { const double d = (plat_now() - t_sc) * 1000; sc_sum += d; if (d > sc_max) sc_max = d; }
            overlay_draw(s->planes, s->strides, plat_now());           /* (the settings overlay, if it shows) */
            if (wupstream_frame_i420_at(s->w, (const uint8_t *const *)s->planes, s->strides, 0, captured) < 0) { atomic_store(&s->quit, 1); break; }
            add_stat(s, &s->stats.frames_decoded, 1);
            av_frame_unref(frame);
        }
        ms_sum += (plat_now() - t0) * 1000; ms_n++;
        if (ms_n == 120) {
            pthread_mutex_lock(&s->stats_mu);
            s->stats.decode_ms = ms_sum / ms_n;
            s->stats.dec_avg = dec_sum / ms_n; s->stats.dec_max = dec_max; s->stats.scale_avg = sc_sum / ms_n; s->stats.scale_max = sc_max;
            pthread_mutex_unlock(&s->stats_mu);
            ms_sum = 0; ms_n = 0; dec_sum = dec_max = sc_sum = sc_max = 0;
        }
    }
done:
    sws_freeContext(sws);
    av_packet_free(&pkt);
    av_frame_free(&frame);
    avcodec_free_context(&dec);
    // the capture gone: the GamePad gets the still frame until the caller has a new one
    for (int t = 0; atomic_load(&s->lost) && !atomic_load(&s->quit); t++) {
        no_picture(s, t);
        overlay_draw(s->planes, s->strides, plat_now());
        if (wupstream_frame_i420(s->w, (const uint8_t *const *)s->planes, s->strides, 0) < 0) break;
        plat_sleep_ms(33);
    }
    return NULL;
}

static void *audio_main(void *arg)
{
    stream *s = arg;
    float in[2 * 2048];
    int16_t out[2 * 2048];
    while (!atomic_load(&s->quit)) {
        const int n = cap_read_audio(s->cap, in, 2048);
        if (n < 0) { plat_log("audio: no game audio (%d); video goes on\n", n); break; }
        if (n == 0) { plat_sleep_ms(2); continue; }
        for (int i = 0; i < 2 * n; i++) {
            float v = in[i] * 32767.0f;
            out[i] = (int16_t)(v > 32767.0f ? 32767 : v < -32768.0f ? -32768 : (int)v);
        }
        if (wupstream_audio(s->w, out, n) < 0) break;
        add_stat(s, &s->stats.audio_packets, 1);
    }
    return NULL;
}

int stream_start(stream **out, cap *c, wupstream *w, const wup_config *cfg)
{
    *out = NULL;
    stream *s = calloc(1, sizeof *s);
    if (!s) return -1;
    s->cap = c; s->w = w; s->cfg = cfg;
    pthread_mutex_init(&s->stats_mu, NULL);
    pthread_mutex_init(&s->q_mu, NULL); pthread_cond_init(&s->q_cv, NULL);
    make_planes(s);
    if (!s->planes[0]) { free(s); return -1; }
    if (c) s->read_started = !pthread_create(&s->read_thread, NULL, read_main, s);
    s->video_started = !pthread_create(&s->video_thread, NULL, video_main, s);
    if (c && cfg->audio) s->audio_started = !pthread_create(&s->audio_thread, NULL, audio_main, s);
    if (!s->video_started) { stream_stop(s); return -1; }
    *out = s;
    return 0;
}

int stream_capture_lost(const stream *s) { return atomic_load(&((stream *)s)->lost); }

void stream_get_stats(const stream *s, stream_stats *out)
{
    stream *m = (stream *)s;
    pthread_mutex_lock(&m->stats_mu); *out = m->stats; pthread_mutex_unlock(&m->stats_mu);
}

void stream_stop(stream *s)
{
    if (!s) return;
    atomic_store(&s->quit, 1);
    if (s->read_started) pthread_join(s->read_thread, NULL);
    pthread_mutex_lock(&s->q_mu); pthread_cond_broadcast(&s->q_cv); pthread_mutex_unlock(&s->q_mu);
    if (s->video_started) pthread_join(s->video_thread, NULL);
    q_clear(s);
    pthread_mutex_destroy(&s->q_mu); pthread_cond_destroy(&s->q_cv);
    if (s->audio_started) pthread_join(s->audio_thread, NULL);
    free(s->planes[0]);
    pthread_mutex_destroy(&s->stats_mu);
    free(s);
}
