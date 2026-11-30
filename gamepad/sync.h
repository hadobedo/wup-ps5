/* SPDX-License-Identifier: MPL-2.0 (as main.c, which includes it once) */
#ifndef WUP_PS5_SYNC_H
#define WUP_PS5_SYNC_H
#include <stdlib.h>
/* ---- wup-ps5: the screen in step with the console's frames (the computer asks for it in its hello: bit 2).
   The pad's screen runs on its own clock (59.94 a second) and the console's on its own (60.00): a frame waits here for
   the next refresh, 0 to 16.7 ms, and the two drift a whole frame apart every 17 s. Nintendo's driver locks the pad's
   refresh to the console's frames instead (LVC 0x17cac, "[VOUT] timesync"): it stretches or shortens the last line of
   each refresh, the high half of LCD +0x00 (944 at 59.94; the stock keeps it in 838..1046). Measured on the pad
   (2026-11-29, its vertical-blank time latch LCD +0xFC): every unit of that length is 0.031165 clock ticks of the
   refresh (944: 16638.23 ticks, 409: 16621.56 = 60.0004 Hz, 100..1046 all fine), and 0 stops the screen's timing for
   good (until the pad is turned off). So the refresh can be anywhere from 59.93 to 60.03 a second, and is moved until
   the frames arrive `lead` before it: the latest of each 30 (all but the last two) aimed there. Far off, the last line
   is held at its longest or shortest (whichever gets there sooner) until close; then a PI loop keeps it. When the
   stream ends the stock length is put back. */
#ifndef SYNC_LCD0                                             /* (sim/synctest.c runs this file against a model) */
#define SYNC_LCD0 (*(volatile u32 *)0xf0009400u)
#define SYNC_CLOCK() CLOCK
#define SYNC_SINCE() wup_us_since_vblank()
#define SYNC_LOG(s) wup_log(s)
#endif
#define F_STOCK   944
#define F_MIN     200                                         /* (kept clear of 0, which stops the screen) */
#define F_MAX     1046
#define P_STOCK   1663823000                                  /* the refresh at F_STOCK, in 1/100000 clock ticks */
#define P_UNIT    3117                                        /* ... and per unit of the last line (0.031165 ticks) */
#define SYNC_N    60                                          /* frames per measurement (a second) */
#define SYNC_SKIP 6                                           /* the latest left out of "the late ones" (a tenth) */
#define SYNC_FAR  6000                                        /* farther than this (ticks) twice running: the fast way */
#define SYNC_NEAR 2000                                        /* ... until within this */
#ifndef SYNC_KP_DIV
#define SYNC_KP_DIV 8                                         /* P: 1/8 unit a tick; I: 1/32 (x256 below): gentle,
                                                                 so Wi-Fi jitter does not swing the refresh (sim/synctest.c) */
#define SYNC_KI_DIV 32
#endif
static u32 sync_on, sync_lead = 3000, sync_locked, sync_acq, sync_last, sync_n, sync_windows, sync_far_n, sync_ff_set;
static int sync_field = F_STOCK, sync_err, sync_e[SYNC_N];          /* (the phases of a measurement, in ticks) */
static int sync_i256 = F_STOCK * 256, sync_ff = F_STOCK;      /* the integrator (x256), the console's rate as a length */
static void field_set(int f) {
    if (f < F_MIN) f = F_MIN;
    if (f > F_MAX) f = F_MAX;
    sync_field = f;
    SYNC_LCD0 = (SYNC_LCD0 & 0xf000ffffu) | (u32)f << 16;
}
static void sync_stop(void) {
    if (sync_field != F_STOCK || (SYNC_LCD0 >> 16 & 0xfff) != F_STOCK) field_set(F_STOCK);
    sync_on = sync_locked = sync_acq = sync_n = 0; sync_err = 0;
}
/* the hello's part: on, the console's frame period (ns; 0 not known yet), the lead to keep (us) */
static void sync_hello(int on, u32 period_ns, u32 lead_us) {
    if (!on) { if (sync_on) sync_stop(); return; }
    if (!sync_on) {
        sync_on = 1; sync_n = 0; sync_acq = sync_locked = sync_far_n = sync_ff_set = 0; sync_err = 0;
        sync_i256 = F_STOCK * 256; sync_ff = F_STOCK;
        SYNC_LOG("sync: on\n");
    }
    if (lead_us >= 500 && lead_us <= 12000) sync_lead = lead_us * 9973 / 10000;   /* (in clock ticks, ~997.3 kHz) */
    if (!sync_ff_set && period_ns >= 16000000u && period_ns <= 17500000u) {
        /* the length that refreshes at that rate: the integrator's start, once (the computer gives the rate's class,
           60 a second; the exact rate, its clock against ours, the integrator learns) */
        int ticks5 = (int)((unsigned long long)period_ns * 9973 / 100);   /* (1/100000 ticks) */
        int ff = F_STOCK + (ticks5 - P_STOCK) / P_UNIT;
        if (ff < F_MIN) ff = F_MIN;
        if (ff > F_MAX) ff = F_MAX;
        sync_i256 += (ff - sync_ff) * 256; sync_ff = ff; sync_ff_set = 1;
        if (sync_i256 < F_MIN * 256) sync_i256 = F_MIN * 256;
        if (sync_i256 > F_MAX * 256) sync_i256 = F_MAX * 256;
    }
}
static int cmp_int(const void *a, const void *b) { int x = *(const int *)a, y = *(const int *)b; return x < y ? -1 : x > y; }
/* a frame has just gone to the decoder */
static void sync_frame(int idr) {
    if (!sync_on) return;
    u32 c = SYNC_CLOCK(), since = SYNC_SINCE();
    int repeat = c - sync_last < 6000;                         /* (a cushion's frames come at once: their time says nothing) */
    sync_last = c;
    if (idr || repeat) return;                                 /* (a keyframe is big: it comes late by its size) */
    int period = (P_STOCK + (sync_field - F_STOCK) * P_UNIT) / 100000;   /* (the same all through a measurement) */
    sync_e[sync_n++] = (int)(since % (u32)period);             /* where in its refresh it came */
    if (sync_n < SYNC_N) return;
    sync_n = 0; sync_windows++;
    /* The phases are on a circle: a frame just after a refresh is a late one, not an early one. They are taken as one
       bunch, cut open at the widest gap between them (with Wi-Fi's spread the bunch is wider than half a refresh, and
       cut anywhere else its early end would count among the late ones); then the late ones' place against the aim. */
    qsort(sync_e, SYNC_N, sizeof *sync_e, cmp_int);
    int cut = SYNC_N - 1, gap = sync_e[0] + period - sync_e[SYNC_N - 1];
    for (int k = 0; k < SYNC_N - 1; k++) if (sync_e[k + 1] - sync_e[k] > gap) { gap = sync_e[k + 1] - sync_e[k]; cut = k; }
    int late = sync_e[(cut + 1 + SYNC_N - 1 - SYNC_SKIP) % SYNC_N];   /* (all but the latest tenth, from the cut) */
    late -= period - (int)sync_lead;                           /* + : later than aimed */
    if (late >= period / 2) late -= period;
    if (late < -period / 2) late += period;
    sync_err = late;
    /* far off twice running (one noisy second is not enough), or still on the way: the fast way */
    int far = late > SYNC_FAR || late < -SYNC_FAR, near = late < SYNC_NEAR && late > -SYNC_NEAR;
    sync_far_n = far ? sync_far_n + 1 : 0;
    if (sync_far_n >= 2 || (sync_acq && !near)) {
        /* far off: the fastest way there. Longer refreshes move the frames earlier in it (and round through the refresh:
           one extra frame waits for a moment), shorter ones later (one refresh then goes without a new frame: the
           computer sends one twice). How fast each goes, from the integrator's idea of the rate. */
        int i = sync_i256 / 256;
        int to_longer = late > 0 ? late : late + period, to_shorter = period - to_longer;
        int r_longer = F_MAX - i, r_shorter = i - F_MIN;
        if (r_longer < 10) r_longer = 10;
        if (r_shorter < 10) r_shorter = 10;
        field_set(to_longer * r_shorter <= to_shorter * r_longer ? F_MAX : F_MIN);
        sync_acq = 1; sync_locked = 0;
        return;
    }
    sync_acq = 0;
    /* near: per measurement the lead moves by 30 x 0.031 ticks per unit away from the rate's length; the P part takes
       about a ninth of the error away each half second, the I part learns the rate (sim/synctest.c: locked in 0.5-18 s,
       the late frames then 2.9 ms ahead of the refresh with 3 ms asked) */
    sync_i256 += late * 256 / SYNC_KI_DIV;
    if (sync_i256 < F_MIN * 256) sync_i256 = F_MIN * 256;
    if (sync_i256 > F_MAX * 256) sync_i256 = F_MAX * 256;
    field_set(sync_i256 / 256 + late / SYNC_KP_DIV);
    sync_locked = late < SYNC_NEAR && late > -SYNC_NEAR;          /* (within 2 ms: Wi-Fi's spread is wider than 1) */
}
#endif
