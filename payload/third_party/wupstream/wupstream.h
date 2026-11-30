/* SPDX-License-Identifier: GPL-3.0-or-later (libwupstream, from wup-homebrew via wup-cemu) */
/* libwupstream: draw to a Wii U GamePad running wupstream, play sound on it and read its controls, over Wi-Fi.
 *
 *   wupstream *pad = wupstream_open(NULL, 30000);         // the first GamePad waiting on the network (or its IP address)
 *   while (wupstream_input(pad, &in) == 0) {        // the controls; nonzero once the pad is gone
 *       ... draw 854 x 480 pixels ...
 *       wupstream_frame(pad, pixels, 854 * 4, WUPSTREAM_RGBA);   // returns when it has gone out: one per refresh
 *       wupstream_audio(pad, samples, n);                         // 48 kHz stereo: 800.8 frames per video frame
 *   }
 *   wupstream_close(pad);
 *
 * The GamePad's screen refreshes 59.94 times a second, and the library sends one frame for each refresh, in step with
 * it: wupstream_frame() paces the program to that. A program that is slower (30 frames a second, a loading pause) needs
 * nothing special: the last picture is sent again in between. Two frames wait on the GamePad as a cushion against late
 * ones (33 ms).
 * Frames are encoded with x264 the way the GamePad's hardware decoder needs them (built into libwupstream.a). The
 * GamePad and this computer must be on the same network.
 * Environment: WUPSTREAM_CRF (quality, lower is better, default 18), WUPSTREAM_KBPS (the most it may use, default
 * 10000), WUPSTREAM_DEBUG=1 (statistics), WUPSTREAM_DROP=n (lose 1 packet in n: a test), WUPSTREAM_CAMDROP=n (1 of the
 * camera's in n), WUPSTREAM_X264 (more x264 settings,
 * "key=value:..."), WUPSTREAM_DUMP=file (the encoded stream, Annex B). */
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define WUPSTREAM_W 854
#define WUPSTREAM_H 480
typedef struct wupstream wupstream;
enum { WUPSTREAM_RGBA, WUPSTREAM_BGRA };                     /* 4 bytes per pixel, in this byte order (the 4th is ignored) */
enum { WUPSTREAM_A = 0x8000, WUPSTREAM_B = 0x4000, WUPSTREAM_X = 0x2000, WUPSTREAM_Y = 0x1000, WUPSTREAM_LEFT = 0x0800, WUPSTREAM_RIGHT = 0x0400,
       WUPSTREAM_UP = 0x0200, WUPSTREAM_DOWN = 0x0100, WUPSTREAM_ZL = 0x0080, WUPSTREAM_ZR = 0x0040, WUPSTREAM_L = 0x0020, WUPSTREAM_R = 0x0010,
       WUPSTREAM_PLUS = 0x0008, WUPSTREAM_MINUS = 0x0004, WUPSTREAM_HOME = 0x0002, WUPSTREAM_L3 = 0x10000, WUPSTREAM_R3 = 0x20000, WUPSTREAM_TV = 0x40000 };
typedef struct {
    uint32_t buttons;                            /* WUPSTREAM_* held */
    int lx, ly, rx, ry;                          /* sticks: 0 at rest, about +-1100 at full tilt (measured), right and up positive */
    int touched, tx, ty;                         /* touch screen: 0..853, 0..479 */
    int accel[3], gyro[3];                       /* raw motion sensors; accel: about 8200 per g (lying flat: z near -8200) */
    int volume;                                  /* the volume slider, raw (0..255) */
    int backlight;                               /* the screen's brightness now, 1..6; 0: off */
    int battery, charging, plugged;              /* about 0..100 (-1: not known); charging; the charger is plugged in.
                                                    Less exact while charging: the pad's reading rises then */
    uint8_t report[128];                         /* the whole input report, as the GamePad has it */
} wupstream_input_t;

wupstream *wupstream_open(const char *ip, int timeout_ms);   /* NULL ip: the first GamePad waiting; NULL if none answered.
                                                                Several GamePads: one wupstream each. WUP Stream's app. */
wupstream *wupstream_open_app(const char *ip, int timeout_ms, const char *tag);   /* the same, for one GamePad app: its
                                                                4-character tag ("MLDS": the melonDS app). It and that app
                                                                stream only to each other */
/* wup-ps5: the same as wupstream_open_app, with the encoder's settings given here instead of the environment
   (a PS5 payload has none). Zero / NULL fields keep the defaults (CRF 18, 10000 kbit/s). */
typedef struct {
    float crf; int kbps; const char *x264_extra; int debug;
    /* wup-ps5: the GamePad's screen in step with this program's frames (the pad's app must know it: wup-ps5's does).
       Each frame goes out the moment it is encoded and the pad moves its own refresh until the frames come `lead_us`
       before it (the stock firmware locks the pad to the Wii U the same way); cushion: frames kept waiting on the pad
       besides the one about to be shown (0, 1 or 2; each 16.7 ms). Without sync: frames timed to the pad's own refresh,
       2 waiting, as before. */
    int sync, cushion, lead_us;
    void (*on_thread)(const char *name);   /* wup-ps5: called first in the library's sender thread (its priority) */
    const char *preset;                    /* wup-ps5: x264's preset (NULL: veryfast) */
    int aq;                                /* wup-ps5: with preset: 0 adaptive quantisation off (quicker), 1 x264's own */
} wupstream_opts;
/* wup-ps5: how the screen sync is going (all 0 without it) */
typedef struct {
    int pad_sync, locked;      /* the pad does it; its refresh is in step (the frames' lead within 1 ms of the aim) */
    int err_us, field;         /* the late frames' lead against the aim (+: later), the pad's last-line length */
    double source_hz;          /* the program's frame rate, as measured here */
    unsigned long sent, repeats, dropped, filled;   /* frames out; the last picture again; pictures not sent and repeats sent
                                                       at once to keep the pad's queue at the cushion */
    unsigned long keyframes;                         /* sent (the first, and each the pad asked for: a frame lost or late) */
    double pace_ms;                                  /* even sending: the delay from capture to sending */
    unsigned long paced_late;                        /* frames that were not ready by then (sent at once) */
    int pad[6];                                      /* the pad's counts (its app's): lost, decoder stalls, packets asked
                                                        for again, frames too big, keyframes taken, spare frames put in
                                                        (a frame late for its refresh: the last picture once more) */
    int skip_bytes;                                  /* the spare frame's size (0: none made) */
    double frame_kb_max, frame_kb_avg;               /* the frames' sizes since the last call */
    double enc_ms_avg, enc_ms_max;                   /* x264's time per frame since the last call */
} wupstream_sync_t;
void wupstream_sync_info(wupstream *w, wupstream_sync_t *out);    /* (also restarts the frame-size figures) */
/* wup-ps5: change the GamePad stream's quality while it runs (x264's CRF, its rate cap); 0 keeps one */
void wupstream_set_quality(wupstream *w, float crf, int kbps);
/* wup-ps5: the screen sync while it runs (as wupstream_opts: on/off, cushion 0..2, lead in us); the next hello tells the pad */
void wupstream_set_sync(wupstream *w, int sync, int cushion, int lead_us);
/* wup-ps5: another x264 preset ("superfast", "veryfast"; aq 0: adaptive quantisation off) while it runs: a new encoder,
   started with a keyframe. 0, or < 0 (the old one goes on) */
int wupstream_set_encoder(wupstream *w, const char *preset, int aq);
wupstream *wupstream_open_opts(const char *ip, int timeout_ms, const char *tag, const wupstream_opts *opts);
/* wup-ps5: a picture already in I420 (854 x 480), as a video decoder and swscale make it. wait = 0 returns at once and
   replaces a picture still waiting to go out (a source that runs on its own clock, such as a console's capture,
   must not be held up); wait = 1 paces the caller as wupstream_frame does. */
int wupstream_frame_i420(wupstream *w, const uint8_t *const planes[3], const int strides[3], int wait);
/* wup-ps5: the same with the time the picture was captured (this library's clock: CLOCK_MONOTONIC, seconds). With the
   screen sync each frame then goes out a fixed, measured delay after its capture, evenly, whatever decoding it took */
int wupstream_frame_i420_at(wupstream *w, const uint8_t *const planes[3], const int strides[3], int wait, double captured);
int wupstream_frame(wupstream *w, const void *pixels, int stride, int format);   /* 0, or -1: the GamePad is gone; paced to its refresh */
int wupstream_audio(wupstream *w, const int16_t *lr, int frames);                /* 16-bit L,R pairs at 48 kHz */
int wupstream_mic(wupstream *w, int16_t *samples, int max);       /* the microphone: 16-bit mono, 48 kHz; -> how many
                                                                      (it is switched on by the first call) */
int wupstream_camera(wupstream *w, uint8_t *h264, int max);       /* the camera (640 x 480, ~59 frames a second): the next
                                                                      frame as H.264 (Annex B, with its parameter sets), ->
                                                                      its length, 0: none waiting. 100 KB hold any. Call it
                                                                      often; switched on by the first call. When a frame
                                                                      is lost on the way none come for a moment (the pad's
                                                                      encoder is started again: keep the last picture),
                                                                      then a keyframe and the frames after it. */
void wupstream_rumble(wupstream *w, int on);                       /* the motor on or off (it stops by itself if the program does) */
void wupstream_backlight(wupstream *w, int level, int keep);       /* the screen's brightness, 1..6, or 0: the backlight off,
                                                                      while this program runs; keep: also make it wupstream's
                                                                      own level (Nintendo's is never changed) */
int wupstream_input(wupstream *w, wupstream_input_t *in);          /* the latest controls; 0, or -1: the GamePad is gone */
void wupstream_close(wupstream *w);

#ifdef __cplusplus
}
#endif
