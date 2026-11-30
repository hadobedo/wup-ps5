// SPDX-License-Identifier: MPL-2.0
// A C port of wup-cemu's WiiUGamePadMotion.cpp (github.com/ravensclawx/wup-cemu, src/input/api/WiiUGamePad, MPL-2.0):
// the axes and the calibration of the gyroscope against gravity are theirs. wup-ps5 adds a rest-bias estimate (Cemu's
// motion handler did that part there) and hands the result to the PS5 instead of Cemu.
#include "motion.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

#define ACCEL_RAW_PER_G 8200.0f          // measured (wupstream); the Linux driver says about 7900
#define GYRO_RAW_PER_DEG 16.4f           // INFERRED default until calibrated (a 16-bit +-2000 dps sensor's)
#define DEG_TO_RAD 0.0174532925f

typedef struct { int index; float sign; } axis;
// Which raw axis and sign make each axis of the frame. Accelerometer: lying face up the raw z reads about -8200.
// (right and towards-the-player as corrected on a real GamePad in wup-cemu)
static const axis accel_axes[3] = {{1, 1.0f}, {2, -1.0f}, {0, -1.0f}};
// Gyroscope before calibration: libdrc's order roll, yaw, pitch. INFERRED; calibration measures it.
static const axis gyro_axes[3] = {{0, -1.0f}, {1, 1.0f}, {2, 1.0f}};

void motion_init(motion_t *m)
{
    memset(m, 0, sizeof *m);
    m->win_min_mag = 9.0f;
}

static void accel_frame(const int raw[3], float out[3])
{
    for (int i = 0; i < 3; i++) out[i] = accel_axes[i].sign * (float)raw[accel_axes[i].index] / ACCEL_RAW_PER_G;
}

// the normal equations, by Gaussian elimination with partial pivoting; 0 if they are not yet determined
static int solve(const motion_t *s, float m[9])
{
    double A[9][10], max_diag = 0.0;
    for (int p = 0; p < 9; p++) {
        for (int q = 0; q < 9; q++) A[p][q] = s->ata[p * 9 + q];
        A[p][9] = s->atb[p];
        if (A[p][p] > max_diag) max_diag = A[p][p];
    }
    if (max_diag <= 0.0) return 0;
    for (int c = 0; c < 9; c++) {
        int piv = c;
        for (int r = c + 1; r < 9; r++) if (fabs(A[r][c]) > fabs(A[piv][c])) piv = r;
        if (fabs(A[piv][c]) < max_diag * 1e-4) return 0;   // (an axis the GamePad has hardly been turned about)
        if (piv != c) for (int q = 0; q < 10; q++) { double t = A[c][q]; A[c][q] = A[piv][q]; A[piv][q] = t; }
        for (int r = 0; r < 9; r++) {
            if (r == c) continue;
            const double f = A[r][c] / A[c][c];
            for (int q = c; q < 10; q++) A[r][q] -= f * A[c][q];
        }
    }
    for (int p = 0; p < 9; p++) m[p] = (float)(A[p][9] / A[p][p]);
    return 1;
}

// The gyroscope against gravity: while the GamePad turns, the gravity vector the accelerometer sees turns the other
// way: da/dt = a x w, with w = M r (r: raw gyro, M: the unknown mapping). Every 50 ms window with only gravity on the
// accelerometer (|a| ~ 1 g) and some turning adds three equations, linear in M's nine numbers. Once enough are in, M is
// solved for and snapped to the nearest "one raw axis per axis, one scale" mapping; two solutions in a row that agree
// become the calibration.
static void calibrate(motion_t *s, const float a[3], const float r[3], float dt)
{
    const float k = dt / (0.015f + dt);
    for (int i = 0; i < 3; i++) {
        s->smooth_a[i] += (a[i] - s->smooth_a[i]) * k;
        s->smooth_r[i] += (r[i] - s->smooth_r[i]) * k;
    }
    if (!s->have_prev) { memcpy(s->win_start_a, s->smooth_a, sizeof s->win_start_a); s->have_prev = 1; return; }
    const float mag = sqrtf(s->smooth_a[0] * s->smooth_a[0] + s->smooth_a[1] * s->smooth_a[1] + s->smooth_a[2] * s->smooth_a[2]);
    if (mag < s->win_min_mag) s->win_min_mag = mag;
    if (mag > s->win_max_mag) s->win_max_mag = mag;
    for (int i = 0; i < 3; i++) s->win_r[i] += s->smooth_r[i] * dt;
    s->win_t += dt;
    if (s->win_t < 0.05f) return;

    const float T = s->win_t;
    float a_mid[3], a_dot[3], r_mean[3];
    for (int i = 0; i < 3; i++) {
        a_mid[i] = 0.5f * (s->smooth_a[i] + s->win_start_a[i]);
        a_dot[i] = (s->smooth_a[i] - s->win_start_a[i]) / T;
        r_mean[i] = (float)(s->win_r[i] / T);
    }
    const int only_gravity = s->win_min_mag > 0.92f && s->win_max_mag < 1.08f;
    const float turn = sqrtf(a_dot[0] * a_dot[0] + a_dot[1] * a_dot[1] + a_dot[2] * a_dot[2]);
    memcpy(s->win_start_a, s->smooth_a, sizeof s->win_start_a);
    s->win_r[0] = s->win_r[1] = s->win_r[2] = 0.0;
    s->win_t = 0.0f; s->win_min_mag = 9.0f; s->win_max_mag = 0.0f;
    if (!only_gravity || turn < 0.2f || turn > 4.0f) return;

    const float cross[3][3] = {{0.0f, -a_mid[2], a_mid[1]}, {a_mid[2], 0.0f, -a_mid[0]}, {-a_mid[1], a_mid[0], 0.0f}};
    for (int i = 0; i < 3; i++) {
        double row[9];
        for (int j = 0; j < 3; j++) for (int l = 0; l < 3; l++) row[j * 3 + l] = (double)cross[i][j] * r_mean[l];
        for (int p = 0; p < 9; p++) {
            s->atb[p] += row[p] * a_dot[i];
            for (int q = 0; q < 9; q++) s->ata[p * 9 + q] += row[p] * row[q];
        }
    }
    s->samples++;
    if (s->samples < 120 || s->samples - s->last_solve < 60) return;
    s->last_solve = s->samples;

    float full[9];
    if (!solve(s, full)) return;
    float snap[9] = {0};
    int used = 0;
    float scale = 0.0f;
    for (int i = 0; i < 3; i++) {
        int best = 0;
        for (int l = 1; l < 3; l++) if (fabsf(full[i * 3 + l]) > fabsf(full[i * 3 + best])) best = l;
        const float v = fabsf(full[i * 3 + best]);
        for (int l = 0; l < 3; l++) if (l != best && fabsf(full[i * 3 + l]) * 2.5f > v) return;   // not clearly one axis
        if (used & (1 << best)) return;
        used |= 1 << best;
        snap[i * 3 + best] = full[i * 3 + best] > 0.0f ? 1.0f : -1.0f;
        scale += v / 3.0f;
    }
    for (int p = 0; p < 9; p++) snap[p] *= scale;
    int same = s->agree > 0;
    for (int p = 0; p < 9 && same; p++)
        same = (snap[p] == 0.0f) == (s->last_snap[p] == 0.0f) && (snap[p] == 0.0f || (snap[p] > 0.0f) == (s->last_snap[p] > 0.0f));
    if (same && fabsf(scale - s->last_scale) > 0.05f * scale) same = 0;
    memcpy(s->last_snap, snap, sizeof snap);
    s->last_scale = scale;
    s->agree = same ? s->agree + 1 : 1;
    if (s->agree < 2) return;
    int changed = !s->cal.valid;
    for (int p = 0; p < 9 && !changed; p++) changed = fabsf(snap[p] - s->cal.m[p]) > 0.02f * scale;
    if (changed) { memcpy(s->cal.m, snap, sizeof snap); s->cal.valid = 1; s->cal_changed = 1; }
}

// wup-ps5: the gyro's offset, from stretches of at least 0.5 s where it barely moves and the accelerometer reads
// gravity alone. PS5 games read the gyro raw, so an offset left in is a slow drift of the aim.
static void rest_bias(motion_t *s, const float a[3], const float r[3], float dt)
{
    const float mag = sqrtf(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
    float d = 0;
    for (int i = 0; i < 3; i++) d += fabsf(r[i] - s->last_raw[i]);
    memcpy(s->last_raw, r, sizeof s->last_raw);
    const float still = 3.0f * GYRO_RAW_PER_DEG;                    // ~3 deg/s of change between reports
    if (mag < 0.95f || mag > 1.05f || d > still) { s->rest_t = 0; s->rest_n = 0; memset(s->rest_sum, 0, sizeof s->rest_sum); return; }
    for (int i = 0; i < 3; i++) s->rest_sum[i] += r[i];
    s->rest_n++; s->rest_t += dt;
    if (s->rest_t < 0.5f) return;
    for (int i = 0; i < 3; i++) {
        const float mean = s->rest_sum[i] / (float)s->rest_n;
        if (fabsf(mean) < 20.0f * GYRO_RAW_PER_DEG) s->bias[i] += (mean - s->bias[i]) * 0.5f;   // (not a slow turn)
    }
    s->rest_t = 0; s->rest_n = 0; memset(s->rest_sum, 0, sizeof s->rest_sum);
}

void motion_feed(motion_t *s, const int accel_raw[3], const int gyro_raw[3], float dt, float accel_g[3], float gyro_rad[3])
{
    float a[3], r[3] = {(float)gyro_raw[0], (float)gyro_raw[1], (float)gyro_raw[2]};
    accel_frame(accel_raw, a);
    memcpy(accel_g, a, sizeof a);
    if (dt > 0.0f) {
        if (dt > 0.1f) dt = 0.1f;
        /* (wup-ps5: once calibrated, no more: every later solve differs a little (its scale by more than the 2% that
           counts as a change, from noise alone), so it saved and announced "calibrated" again every few seconds of
           play. The overlay's Gyro row starts a new calibration: motion_init) */
        if (!s->cal.valid) calibrate(s, a, r, dt);
        rest_bias(s, a, r, dt);
    }
    for (int i = 0; i < 3; i++) r[i] -= s->bias[i];
    if (s->cal.valid)
        for (int i = 0; i < 3; i++) gyro_rad[i] = s->cal.m[i * 3] * r[0] + s->cal.m[i * 3 + 1] * r[1] + s->cal.m[i * 3 + 2] * r[2];
    else
        for (int i = 0; i < 3; i++) gyro_rad[i] = gyro_axes[i].sign * r[gyro_axes[i].index] / GYRO_RAW_PER_DEG * DEG_TO_RAD;
}

int motion_cal_load(motion_t *m, const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    motion_cal c = {{0}, 0};
    int n = 0;
    for (int i = 0; i < 9; i++) n += fscanf(f, "%f", &c.m[i]) == 1;
    fclose(f);
    if (n != 9) return -1;
    c.valid = 1;
    m->cal = c;
    return 0;
}

void motion_cal_save(const motion_t *m, const char *path)
{
    FILE *f = fopen(path, "w");
    if (!f) return;
    for (int i = 0; i < 9; i++) fprintf(f, "%.9g%c", m->cal.m[i], i == 8 ? '\n' : ' ');
    fclose(f);
}
