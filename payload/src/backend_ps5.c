// SPDX-License-Identifier: GPL-3.0-or-later
// The console: ProsperoSunshine's platform layer (github.com/Darkatek7/ProsperoSunshine, src/platform/ps5, GPL-3.0-only,
// fetched at the commit in deps.lock and compiled in unchanged):
//   capture.c  Avcap2, the console's own capture and hardware encoder (what Remote Play and Share use): H.264 and
//              game audio as PCM
//   pad.c      the system's virtual DualSense, the one Remote Play feeds (/dev/hid ioctls): buttons, sticks,
//              touchpad, motion; its output (the motors) read back
#include "platform.h"
#include "platform/ps5/capture.h"
#include "platform/ps5/diag.h"
#include "platform/ps5/experimental.h"
#include "platform/ps5/pad.h"
#include <ps5/kernel.h>
#include <ps5/klog.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <x86intrin.h>

int sceKernelSetProcessName(const char *name);
typedef struct { char reserved[45]; char message[3075]; } notify_request;
int sceKernelSendNotificationRequest(int, notify_request *, size_t, int);

#define DATA_DIR "/data/wup-ps5"

const char *plat_data_dir(void) { return DATA_DIR; }
static int boost_prio = 400;
void plat_set_boost(int prio) { if (prio >= 256 && prio <= 767) boost_prio = prio; }

double plat_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + t.tv_nsec / 1e9;
}

void plat_sleep_ms(int ms) { usleep((useconds_t)ms * 1000); }

// The console's own scale (libkernel): 256 the highest .. 767 the lowest, 700 a thread's default. FreeBSD's rtprio is
// refused there (EINVAL, measured on 4.51).
int scePthreadSetprio(pthread_t thread, int prio);
int plat_boost_thread(const char *name)
{
    const int prio = boost_prio;
    const int rc = scePthreadSetprio(pthread_self(), prio);
    plat_log("thread %s: priority %d %s (%#x)\n", name, prio, rc ? "refused" : "set", (unsigned)rc);
    return rc ? -1 : 0;
}

void plat_log(const char *fmt, ...)
{
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    ps_diag_log("wup-ps5: %s", line);                    // the kernel log (port 3232 with klogsrv) and DATA_DIR/log.txt
}

void plat_notify(const char *fmt, ...)
{
    notify_request req;
    memset(&req, 0, sizeof req);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(req.message, sizeof req.message, fmt, ap);
    va_end(ap);
    sceKernelSendNotificationRequest(0, &req, sizeof req, 0);
    plat_log("notify: %s\n", req.message);
}

// Avcap2 stamps frames with the TSC; capture.c times its start against the console's refresh with it
static double tsc_ticks_per_ms(void)
{
    const double t0 = plat_now();
    const unsigned long long c0 = __rdtsc();
    usleep(50000);
    const unsigned long long c1 = __rdtsc();
    const double t1 = plat_now();
    return (double)(c1 - c0) / ((t1 - t0) * 1000.0);
}

// ---- firmware 4.xx: Avcap2's video record (wup-ps5; how it was found: FW-SUPPORT.md)
// ProsperoSunshine gives every firmware below 10 the record measured on 9.60 (0x2c0 bytes). On 4.51 its capture service
// refuses that with 0x81950009: OpenVideo there sends a 0x230-byte record of another layout. 4.51's own Remote Play
// (NPXS40102, its record built at 0x1b7e40) shows that layout; sceAvcap2OpenVideo is the same code from 4.00 to 4.51.
// The hook takes what ProsperoSunshine put in (its 9.60 offsets) and lays it out again the 4.xx way.
static int fw4xx(void) { const uint32_t f = kernel_get_fw_version(); return f >= 0x04000000u && f < 0x05000000u; }
static uint32_t rd32(const uint8_t *p, size_t o) { uint32_t v; memcpy(&v, p + o, 4); return v; }
static void wr32(uint8_t *p, size_t o, uint32_t v) { memcpy(p + o, &v, 4); }
static void wr64(uint8_t *p, size_t o, uint64_t v) { memcpy(p + o, &v, 8); }
static void record_4xx(uint8_t *p, size_t capacity, ptrdiff_t shift, void *context)
{
    (void)context;
    if (capacity < 0x230 || shift != -0x20) return;          // (only the 9.60-shaped record is read)
    const uint32_t resolution = rd32(p, 0x18), timing = rd32(p, 0x1c), ten_bit = rd32(p, 0x20), codec = rd32(p, 0x24);
    const uint32_t resource = rd32(p, 0x28), qp_idr = rd32(p, 0xac), qp_other = rd32(p, 0xb0), mode = rd32(p, 0x280);
    memset(p, 0, capacity);
    wr64(p, 0x000, 0x230);                                    // the record
    wr64(p, 0x008, 0x28);                                     // what it is for
    wr32(p, 0x014, codec == 1 && resolution >= 5 ? 6 : 2);    // purpose (Remote Play's, as ProsperoSunshine sets it)
    wr32(p, 0x018, resolution);                               // 1 360p .. 4 1080p (5 is 2160p on 4.xx: no 1440p)
    wr32(p, 0x01c, timing); wr32(p, 0x020, ten_bit); wr32(p, 0x024, codec); wr32(p, 0x028, resource);
    wr64(p, 0x030, 0x48); wr64(p, 0x038, 0x18);               // the codec's block
    if (codec == 0) { p[0x040] = 1; wr32(p, 0x048, 1); }      // (H.264, as Remote Play)
    wr64(p, 0x050, 0x10); p[0x058] = 1; wr32(p, 0x05c, 9);
    wr64(p, 0x078, 0x18); wr32(p, 0x088, 1);
    wr64(p, 0x090, 0x68); wr64(p, 0x098, 0x20);               // the encoder's block, its rate block
    wr32(p, 0x0ac, qp_idr ? qp_idr : 35); wr32(p, 0x0b0, qp_other ? qp_other : 51);   // QP: 9.60's offsets hold here
    wr64(p, 0x0b8, 0x18); if (codec == 0) p[0x0c0] = 1;
    wr64(p, 0x0d0, 0x10); p[0x0d8] = 1;
    wr64(p, 0x0e0, 0x18); p[0x0e8] = 1; wr32(p, 0x0ec, 0x19);
    // 0x0f8..0x147: the encoder memory block, empty (mode 0: none, Remote Play's own fallback)
    wr64(p, 0x148, 0xe8); wr64(p, 0x150, 0x40);               // Remote Play's image paste: none. (A name at 0x170
                                                              // makes the service shm_open it; only Remote Play creates
                                                              // its "/SceRemotePlayImagePaste", so: 0x81950001. Its
                                                              // SceAvCaptureManager, NPXS40100 0x13113)
    wr64(p, 0x190, 0x88); memset(p + 0x198, 0xff, 0x80);
    wr32(p, 0x218, mode);                                     // the video out mode (9.60: 0x280)
    wr32(p, 0x21c, 2);                                        // the composited screen, home menu included
    wr64(p, 0x220, 0x10); wr32(p, 0x228, 1); p[0x22c] = 1;
}

int plat_init(const char *argv0)
{
    (void)argv0;
    sceKernelSetProcessName("wup-ps5");
    mkdir(DATA_DIR, 0755);
    ps_diag_open(DATA_DIR "/log.txt", "wup-ps5 log");
    plat_log("firmware %#x\n", (unsigned)kernel_get_fw_version());
    // ProsperoSunshine's experimental switches, all off: only what is verified on this firmware is used
    static const int switches[PS_EXP_SWITCH_COUNT] = {0};
    ps_capture_set_experimental(switches, DATA_DIR "/capture_attempt");
    ps_capture_set_start_phase(1);
    ps_capture_set_ticks_per_ms(tsc_ticks_per_ms());
    if (fw4xx()) { ps_capture_set_record_hook(record_4xx, NULL); plat_log("capture: firmware 4.xx, its own video record (0x230)\n"); }
    return 0;
}

// ---- capture

struct cap {
    ps_capture *session;
    uint8_t headers[512];
    int headers_len;
    int audio_ok;
    uint8_t *packet;          // one audio packet
    float pending[2 * 2048];  // its frames not handed out yet
    int pending_frames, pending_pos;
    // the haptics channel (ProsperoSunshine docs/re/haptics.md): float stereo at 3 kHz, 64 frames in each 2048-byte
    // packet, ~47 packets a second
    int haptic_ok;
    uint8_t *haptic_packet;
    float haptic_base, haptic_level;
    double haptic_last;
};

static uint32_t resolution_for(int height)
{
    return height <= 360 ? 1 : height <= 540 ? 2 : height <= 720 ? 3 : 4;
}

int cap_open(cap **out, const wup_config *cfg)
{
    *out = NULL;
    cap *c = calloc(1, sizeof *c);
    if (!c) return -ENOMEM;
    uint32_t res = resolution_for(cfg->capture_height);
    // (4.xx: wup-ps5's own record, whose sizes below 1080p are 4.51 Remote Play's list: 1 360p, 2 540p, 3 720p; a size
    // the console refuses falls back to 1080p in the open below)
    if (res < 4 && !ps_capture_small_modes_allowed() && !fw4xx()) {
        plat_log("capture: %dp is not verified on this firmware, 1080p instead\n", cfg->capture_height);
        res = 4;
    }
    ps_capture_set_video_mode(res, 1);                    // 60 fps
    ps_capture_set_codec(0);                              // H.264 (HEVC would only cost more to decode)
    ps_capture_set_ten_bit(0);
    const uint32_t avg = (uint32_t)(cfg->capture_kbps > 0 ? cfg->capture_kbps : 8000) * 1000u;
    ps_capture_set_opening_bitrate(avg, avg / 100 * 112);
    int rc = ps_capture_open_or_fall_back(&c->session);
    // A refused open falls back to 1080p, as for a size the console doesn't do. But while the output changes mode (a
    // game starting, HDR) every open is refused (0x8195000a, the output's mode reads 0) and the one that gets through
    // afterwards was 1080p: twice the decoding, the rest of the session (2026-11-30). The output has settled once an
    // open works, so the size asked for once more.
    if (!rc && c->session && res < 4 && ps_capture_video_resolution() != res) {
        plat_log("capture: it came up at 1080p after refused opens (the output was changing): %dp again\n", cfg->capture_height);
        ps_capture_close(c->session); c->session = NULL;
        ps_capture_set_video_mode(res, 1);
        ps_capture_set_opening_bitrate(avg, avg / 100 * 112);
        rc = ps_capture_open(&c->session);
        if (rc || !c->session) {
            plat_log("capture: %dp refused (rc %d): 1080p\n", cfg->capture_height, rc);
            c->session = NULL;
            rc = ps_capture_open_or_fall_back(&c->session);
        }
    }
    if (rc || !c->session) {
        const char *step = "";
        const int raw = ps_capture_last_failure(&step);
        plat_log("capture: open failed rc=%d step=%s raw=%#x%s\n", rc, step ? step : "", (unsigned)raw,
                 rc == PS_CAPTURE_VR ? " (PS VR in use)" : rc == PS_CAPTURE_BUSY ? " (another stream holds it)" : "");
        free(c);
        return rc ? rc : -1;
    }
    c->headers_len = ps_capture_headers(c->session, c->headers, sizeof c->headers);
    if (c->headers_len < 0) c->headers_len = 0;
    if (ps_capture_slot_opening_frame_read(0)) ps_capture_request_keyframe(c->session);
    c->packet = malloc(0xC000);
    c->audio_ok = c->packet && ps_capture_audio_open(c->session, 0, 0, 0) == 0;   // raw PCM: float stereo 48 kHz
    if (!c->audio_ok) plat_log("capture: no game audio channel\n");
    // after the virtual pad exists (session() opens it first): the system routes a game's haptics here
    static const uint32_t words[4] = {0, 2, 2, PS_CAPTURE_HAPTIC_RESOURCE};
    c->haptic_packet = malloc(0x1000);
    c->haptic_ok = c->haptic_packet && ps_capture_haptic_open(c->session, words, 0) == 0;
    if (!c->haptic_ok) plat_log("capture: no haptics channel (classic rumble only)\n");
    *out = c;
    return 0;
}

// Annex B: the type of each NAL unit
static void nal_types(const uint8_t *d, int n, int *idr, int *sps)
{
    *idr = *sps = 0;
    for (int i = 0; i + 3 < n; i++)
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
            const int t = d[i + 3] & 0x1f;
            if (t == 5) *idr = 1;
            if (t == 7) *sps = 1;
            i += 2;
        }
}

int cap_read_video(cap *c, uint8_t *dst, size_t capacity, int *idr)
{
    uint8_t desc[0x70];
    const size_t room = capacity > (size_t)c->headers_len ? capacity - (size_t)c->headers_len : 0;
    const int n = ps_capture_read(c->session, dst + c->headers_len, room, desc);
    if (n <= 0) return n;
    int key, sps;
    nal_types(dst + c->headers_len, n, &key, &sps);
    *idr = key;
    if (key && !sps && c->headers_len) {                  // the parameter sets in front of a keyframe that lacks them
        memcpy(dst, c->headers, (size_t)c->headers_len);
        return n + c->headers_len;
    }
    memmove(dst, dst + c->headers_len, (size_t)n);
    return n;
}

int cap_read_audio(cap *c, float *lr, int max_frames)
{
    if (!c->audio_ok) return -1;
    if (c->pending_pos >= c->pending_frames) {
        uint8_t header[0x10];
        const int n = ps_capture_audio_read(c->session, c->packet, 0xC000, header);
        if (n <= 0) return n;
        int frames = n / (int)(2 * sizeof(float));
        if (frames > 2048) frames = 2048;
        memcpy(c->pending, c->packet, (size_t)frames * 2 * sizeof(float));
        c->pending_frames = frames; c->pending_pos = 0;
    }
    int k = c->pending_frames - c->pending_pos;
    if (k > max_frames) k = max_frames;
    memcpy(lr, c->pending + 2 * c->pending_pos, (size_t)k * 2 * sizeof(float));
    c->pending_pos += k;
    return k;
}

void cap_request_keyframe(cap *c) { ps_capture_request_keyframe(c->session); }

// Peaks count (a game's haptics are mostly clicks of 20 to 40 ms), and only what stands out of the last quarter second,
// so a lasting texture does not become a constant hum. The level falls once per packet (ProsperoSunshine's
// HapticEnvelope, simplified to the one motor the GamePad has).
int cap_haptic_level(cap *c)
{
    if (!c->haptic_ok) return -1;
    for (int i = 0; i < 4; i++) {
        uint8_t header[0x18];
        const int n = ps_capture_haptic_read(c->session, c->haptic_packet, 0x1000, header);
        if (n < 0) { plat_log("capture: haptics read failed %d\n", n); ps_capture_haptic_abandon(c->session); c->haptic_ok = 0; return -1; }
        if (n == 0) break;
        const float *f = (const float *)c->haptic_packet;
        int frames = n / 8 < 64 ? n / 8 : 64;
        float peak = 0;
        for (int k = 0; k < 2 * frames; k++) { float v = f[k] < 0 ? -f[k] : f[k]; if (v == v && v > peak) peak = v; }
        if (peak > 1) peak = 1;
        const float stands_out = peak - 0.7f * c->haptic_base;
        c->haptic_base += (peak - c->haptic_base) * 0.08f;        // (~0.25 s at 47 packets a second)
        const float fallen = c->haptic_level * 0.55f;
        c->haptic_level = stands_out > fallen ? stands_out : fallen;
        c->haptic_last = plat_now();
    }
    if (plat_now() - c->haptic_last > 0.05) c->haptic_level *= 0.8f;   // (no packets: it fades)
    const int level = (int)(c->haptic_level * 2.0f * 255.0f);
    return level > 255 ? 255 : level < 8 ? 0 : level;
}

void cap_describe(cap *c, char *out, size_t n)
{
    static const char *const names[] = {"?", "640x360", "960x540", "1280x720", "1920x1080", "2560x1440", "3840x2160"};
    const uint32_t r = ps_capture_video_resolution();
    snprintf(out, n, "%s H.264 60 fps%s", r < 7 ? names[r] : "?", c->audio_ok ? ", audio" : ", no audio");
}

void cap_close(cap *c)
{
    if (!c) return;
    if (c->haptic_ok) ps_capture_haptic_close(c->session);
    ps_capture_close(c->session);                         // (closes the audio channel too)
    free(c->packet);
    free(c->haptic_packet);
    free(c);
}

// ---- the virtual DualSense

struct vpad {
    ps_pad *pad;
    ps_pad_state last;
    int last_touches;
    ps_pad_touch last_touch[2];
};

int vpad_open(vpad **out)
{
    *out = NULL;
    vpad *p = calloc(1, sizeof *p);
    if (!p) return -ENOMEM;
    // The console's user who owns the first home folder: the pad plays as them (the system may still ask
    // "Who's using this controller?" once).
    uint32_t user = ps_pad_default_user();
    int rc = ps_pad_open(user ? user : PS_PAD_NO_USER, &p->pad);
    if (rc) { plat_log("pad: open failed %d\n", rc); free(p); return rc; }
    plat_log("pad: virtual DualSense %#x\n", (unsigned)ps_pad_device_id(p->pad));
    *out = p;
    return 0;
}

int vpad_send(vpad *p, const vpad_state *s)
{
    ps_pad_state st = {s->buttons, s->lx, s->ly, s->rx, s->ry, s->l2, s->r2};
    int rc = 0;
    if (memcmp(&st, &p->last, sizeof st)) { rc = ps_pad_send(p->pad, &st); p->last = st; }
    ps_pad_touch t[2];
    memset(t, 0, sizeof t);
    for (int i = 0; i < s->touches && i < 2; i++) { t[i].id = s->touch[i].id; t[i].x = s->touch[i].x; t[i].y = s->touch[i].y; }
    if (s->touches != p->last_touches || memcmp(t, p->last_touch, sizeof t)) {
        ps_pad_set_touch(p->pad, (uint8_t)s->touches, t);
        p->last_touches = s->touches; memcpy(p->last_touch, t, sizeof t);
    }
    if (s->motion) {
        ps_pad_set_acceleration(p->pad, s->accel);
        ps_pad_set_angular_velocity(p->pad, s->gyro);
    }
    static int reported;                                    // (the first failure only: it would repeat 250 times a second)
    if (rc && !reported) { reported = 1; plat_log("pad: the console refused the controller's state (%d)\n", rc); }
    return rc;
}

int vpad_rumble(vpad *p)
{
    ps_pad_output o;
    memset(&o, 0, sizeof o);
    if (ps_pad_read_output(p->pad, &o)) return -1;
    return o.motors[0] > o.motors[1] ? o.motors[0] : o.motors[1];
}

void vpad_close(vpad *p)
{
    if (!p) return;
    ps_pad_close(p->pad);                                 // (a neutral state first, then the controller is removed)
    free(p);
}
