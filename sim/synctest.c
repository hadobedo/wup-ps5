// SPDX-License-Identifier: GPL-3.0-or-later
// The GamePad app's screen sync (gamepad/sync.h, the same code) against a model of the pad: its refresh period from
// the last-line length exactly as measured on a real pad, its clock a little off, frames from a 60.00 (or 59.94) Hz
// console that arrive after a network delay with jitter and spikes, and the app's 1 ms loop. It reports how long the
// lock takes, where the frames then land against the refresh, and how many arrive too late for theirs.
//   cc -O2 -o out/host/synctest sim/synctest.c && out/host/synctest
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32;
static u32 lcd0 = 0x03b00417u, clk, since_v;
static int logs;
#define SYNC_LCD0 lcd0
#define SYNC_CLOCK() clk
#define SYNC_SINCE() since_v
#define SYNC_LOG(s) (logs++)
#include "../gamepad/sync.h"

static double rnd(void) { return (rand() + 0.5) / ((double)RAND_MAX + 1); }
static double pad_period(void) { return (P_STOCK + ((int)(lcd0 >> 16 & 0xfff) - F_STOCK) * (double)P_UNIT) / 1e5; }

typedef struct { double src_hz, clock_ppm, jitter_ms, spike_p; int hello_rate; unsigned seed; double send_jit_ms; } scen;
typedef struct { double lock_s, p50_us, p93_us, worst_us; int late, frames, crossings, min_f, max_f, reacq; } result;

static result run(scen sc, double seconds)
{
    srand(sc.seed);
    lcd0 = 0x03b00417u; sync_on = 0; sync_field = F_STOCK; logs = 0;
    const double tick = 997300.0 * (1 + sc.clock_ppm * 1e-6);  // the pad's ticks per real second
    const double src_p = tick / sc.src_hz;                       // console frame period, in pad ticks
    double vb = rnd() * 16638.0, t_src = 0, last_t = 0;          // a refresh, the console's next frame (pad ticks)
    sync_hello(1, sc.hello_rate ? (sc.src_hz >= 59.97 ? 16666667u : sc.src_hz > 55 ? 16683367u : 20000000u) : 0, 3000);   // (the class, as sent)
    int was_acq = 0;
    result r = {0}; r.lock_s = -1; r.min_f = 9999;
    static double lead[20000]; int nl = 0;
    int prev_phase_valid = 0; double prev_phase = 0;
    while (t_src < seconds * tick) {
        // the frame: encoded and sent at t_src, through the network, picked up by the app's next 1 ms pass
        double d = 8000 + -log(rnd()) * sc.jitter_ms * 1000 + (rnd() < sc.spike_p ? 6000 + rnd() * 6000 : 0)
                   + rnd() * sc.send_jit_ms * 1000;               // (the sender's own timing: a desktop's is rough)
        double arr = ceil((t_src + d) / 997.3) * 997.3;
        while (vb + pad_period() <= arr) vb += pad_period();      // the refreshes up to it (each its period as set)
        clk = (u32)arr; since_v = (u32)(arr - vb);
        if (arr - last_t > 0) {
            sync_frame(0);
            last_t = arr;
        }
        double p = pad_period(), ph = arr - vb, ld = p - ph;        // its lead: how long before the next refresh it came
        if (prev_phase_valid && fabs(ph - prev_phase) > p / 2) r.crossings++;   // (it went round the refresh)
        prev_phase = ph; prev_phase_valid = 1;
        if (sync_locked && r.lock_s < 0) r.lock_s = t_src / tick;
        if (r.lock_s >= 0 && sync_acq && !was_acq) r.reacq++;     // (thrown back to the fast way after the lock)
        was_acq = (int)sync_acq;
        if (r.lock_s >= 0 && t_src / tick > r.lock_s + 5) {      // after the lock and 5 s settling
            if (nl < 20000) lead[nl++] = ld;
            if (ld < 300) r.late++;                               // (under 0.3 ms: too close to make that refresh)
            r.frames++;
            int f = (int)(lcd0 >> 16 & 0xfff);
            if (f < r.min_f) r.min_f = f;
            if (f > r.max_f) r.max_f = f;
        }
        t_src += src_p;
    }
    if (nl) {
        int cmp(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }
        qsort(lead, nl, sizeof *lead, cmp);
        r.p50_us = lead[nl / 2] / 0.9973; r.p93_us = lead[(int)(nl * 0.07)] / 0.9973; r.worst_us = lead[0] / 0.9973;
    }
    return r;
}

int main(void)
{
    const scen s[] = {
        {60.00, 0, 0.7, 0.01, 1, 1, 0}, {60.00, 0, 0.7, 0.01, 1, 2, 0}, {60.00, 0, 0.7, 0.01, 1, 3, 0},
        {60.00, +50, 0.7, 0.01, 1, 4, 0}, {60.00, -50, 0.7, 0.01, 1, 5, 0},
        {60.00, 0, 0.7, 0.01, 0, 6, 0},                            // no rate in the hello (the integrator finds it)
        {59.94, 0, 0.7, 0.01, 1, 7, 0}, {59.94, 0, 0.7, 0.01, 0, 8, 0},
        {60.00, 0, 2.0, 0.03, 1, 9, 0},                            // a bad network
        {60.00, 0, 2.0, 0.05, 1, 10, 4.0},                         // as the real pad met it from a desktop (2026-11-29)
        {60.00, +30, 3.0, 0.05, 1, 11, 4.0},
        {59.931, -190, 2.0, 0.03, 1, 12, 2.0},                     // the console on a 59.94 Hz output and the user's pad as
        {59.931, -100, 2.0, 0.03, 1, 13, 2.0},                     // measured (2026-11-30: locked near line 930). (At +0 ppm
                                                                   // 59.93 Hz needs line ~1053, past the 1046 the pad allows)
    };
    int fail = 0;
    printf("source  clock   jitter spikes hello | lock s | lead after lock: median  93%%  worst (us) | late/frames | line range | crossings | lost lock\n");
    for (unsigned i = 0; i < sizeof s / sizeof *s; i++) {
        result r = run(s[i], 90);
        printf("%5.2f %+5.0fppm %5.1fms %5.0f%% %5s | %6.1f | %16.0f %5.0f %6.0f | %5d/%-5d | %4d..%-4d | %9d | %d\n", s[i].src_hz,
               s[i].clock_ppm, s[i].jitter_ms, s[i].spike_p * 100, s[i].hello_rate ? "rate" : "none", r.lock_s, r.p50_us,
               r.p93_us, r.worst_us, r.late, r.frames, r.min_f, r.max_f, r.crossings, r.reacq);
        if (r.lock_s < 0 || r.lock_s > 30 || r.p93_us < 1500 || (s[i].jitter_ms < 1 && r.p50_us > 6000) || r.late * 100 > r.frames * 3
            || r.reacq > 0) fail = 1;
    }
    printf(fail ? "FAIL\n" : "PASS\n");
    return fail;
}
