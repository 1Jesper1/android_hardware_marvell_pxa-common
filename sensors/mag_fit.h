/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Hard-iron calibration: least-squares sphere fit over a window of readings
 * taken in different orientations. All values are in microtesla.
 */
#ifndef PXA_MAG_FIT_H
#define PXA_MAG_FIT_H

#include <math.h>
#include <stdbool.h>
#include <string.h>

#define MAG_WINDOW      200     /* old readings age out, so it self-corrects */
#define MAG_STEP_UT     5.0f    /* only keep readings that moved this far */
#define MAG_MIN_POINTS  24
#define MAG_REFIT_EVERY 8
#define MAG_MIN_SPAN_UT 30.0f
#define MAG_MIN_FIELD   25.0f   /* plausible range of Earth's field */
#define MAG_MAX_FIELD   65.0f
#define MAG_OUTLIER_UT  8.0f
#define MAG_GOOD_RMS    2.0f
#define MAG_MAX_RMS     3.0f
#define MAG_LIMIT_UT    250.0f  /* beyond this: overflow or a magnet */

struct mag_cal {
    float pt[MAG_WINDOW][3];
    int count, next, added;
    float centre[3];
    float rms;
    bool valid;
};

static bool mag_plausible(const float u[3]) {
    return fabsf(u[0]) < MAG_LIMIT_UT && fabsf(u[1]) < MAG_LIMIT_UT &&
           fabsf(u[2]) < MAG_LIMIT_UT;
}

/* Solve |p - c|^2 = r^2 as a linear system in (cx, cy, cz, r^2 - |c|^2). */
static bool mag_solve(const struct mag_cal *m, const bool *use,
                      double c[3], double *r) {
    double a[4][5];
    int i, j, k;

    memset(a, 0, sizeof(a));
    for (k = 0; k < m->count; k++) {
        const float *p = m->pt[k];
        double row[4] = { 2.0 * p[0], 2.0 * p[1], 2.0 * p[2], 1.0 };
        double rhs = (double)p[0] * p[0] + (double)p[1] * p[1] +
                     (double)p[2] * p[2];

        if (!use[k])
            continue;
        for (i = 0; i < 4; i++) {
            for (j = 0; j < 4; j++)
                a[i][j] += row[i] * row[j];
            a[i][4] += row[i] * rhs;
        }
    }
    for (i = 0; i < 4; i++) {
        int best = i;

        for (k = i + 1; k < 4; k++)
            if (fabs(a[k][i]) > fabs(a[best][i]))
                best = k;
        if (fabs(a[best][i]) < 1e-6)
            return false;
        for (j = 0; j < 5; j++) {
            double t = a[i][j];
            a[i][j] = a[best][j];
            a[best][j] = t;
        }
        for (k = 0; k < 4; k++) {
            double f;

            if (k == i)
                continue;
            f = a[k][i] / a[i][i];
            for (j = i; j < 5; j++)
                a[k][j] -= f * a[i][j];
        }
    }
    for (i = 0; i < 3; i++)
        c[i] = a[i][4] / a[i][i];
    *r = a[3][4] / a[3][3] + c[0] * c[0] + c[1] * c[1] + c[2] * c[2];
    if (*r <= 0)
        return false;
    *r = sqrt(*r);
    return true;
}

static double mag_error(const float *p, const double c[3], double r) {
    double x = p[0] - c[0], y = p[1] - c[1], z = p[2] - c[2];

    return sqrt(x * x + y * y + z * z) - r;
}

/* Fit, drop outliers, fit again. A bad result keeps the previous one. */
static void mag_refit(struct mag_cal *m) {
    bool use[MAG_WINDOW];
    float lo[3], hi[3];
    double c[3], r, sum = 0;
    int i, k, used = 0;

    for (k = 0; k < m->count; k++)
        use[k] = true;
    if (!mag_solve(m, use, c, &r))
        return;
    for (k = 0; k < m->count; k++)
        use[k] = fabs(mag_error(m->pt[k], c, r)) <= MAG_OUTLIER_UT;
    if (!mag_solve(m, use, c, &r))
        return;
    for (k = 0; k < m->count; k++) {
        double e;

        if (!use[k])
            continue;
        e = mag_error(m->pt[k], c, r);
        sum += e * e;
        for (i = 0; i < 3; i++) {
            if (!used || m->pt[k][i] < lo[i])
                lo[i] = m->pt[k][i];
            if (!used || m->pt[k][i] > hi[i])
                hi[i] = m->pt[k][i];
        }
        used++;
    }
    if (used < MAG_MIN_POINTS || used < m->count * 3 / 4)
        return;
    for (i = 0; i < 3; i++)
        if (hi[i] - lo[i] < MAG_MIN_SPAN_UT)
            return;
    if (r < MAG_MIN_FIELD || r > MAG_MAX_FIELD ||
        sqrt(sum / used) > MAG_MAX_RMS)
        return;
    for (i = 0; i < 3; i++)
        m->centre[i] = (float)c[i];
    m->rms = (float)sqrt(sum / used);
    m->valid = true;
}

static void mag_add(struct mag_cal *m, const float u[3]) {
    if (!mag_plausible(u))
        return;
    if (m->count) {
        const float *l = m->pt[(m->next + MAG_WINDOW - 1) % MAG_WINDOW];
        float x = u[0] - l[0], y = u[1] - l[1], z = u[2] - l[2];

        if (x * x + y * y + z * z < MAG_STEP_UT * MAG_STEP_UT)
            return;
    }
    memcpy(m->pt[m->next], u, sizeof(m->pt[0]));
    m->next = (m->next + 1) % MAG_WINDOW;
    if (m->count < MAG_WINDOW)
        m->count++;
    if (++m->added % MAG_REFIT_EVERY == 0 && m->count >= MAG_MIN_POINTS)
        mag_refit(m);
}

#endif
