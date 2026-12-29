/*
 * ekf_tune_pooled.c  --  ONE Q and R for ALL channels and tests (pooled tuning)
 *
 * Instead of a chain (file k -> file k+1) this program runs the filter on every
 * pulse file of every channel with the SAME (q_soc, q_rc, R) and minimises one
 * cost over all of them:
 *
 *     J = RMSE of the voltage prediction            (all samples, all files)
 *       + W_SOC * RMSE of the end-of-rest SOC error (files with a rested start)
 *
 * The filter is fed the MEASURED, noisy current (column 5 of the prepared CSVs,
 * "Current_measured_A") minus an assumed sensor offset, i.e. what the firmware
 * will see. Because that offset is not confirmed yet, the cost is also averaged
 * over offsets  nominal, nominal+STRESS, nominal-STRESS  so that the result is
 * robust to it (STRESS = 0 switches this off).
 *
 *   ####################################################################
 *   ##  ASSUMPTION - NOT CONFIRMED:  current sensor offset = -2.70 A  ##
 *   ##  (sensor reads about -2.7 A at rest; override with --offset)   ##
 *   ####################################################################
 *
 *   gcc -O2 -std=c99 -DUSE_FITTED_RC -I rc_fit ekf_tune_pooled.c -o ekf_tune_pooled -lm
 *   ./ekf_tune_pooled (Get-ChildItem hppc_prepared -Recurse -Filter *.csv).FullName
 *
 * Options: --offset A   assumed sensor offset in A (default -2.70)
 *          --stress A   robustness: also test offset +/-A (default 1.0, 0 = off)
 *          --w-soc W    weight of the SOC term in V per unit SOC (default 0.1)
 *          --tol T      "robust pick" tolerance on the cost (default 0.02 = 2 %)
 *          --eval QS QR R  also print the cost of one given q_soc q_rc R (e.g. --eval 1e-5 1e-8 1e-4)
 *          --free-r     also search R (default: R fixed = sigma_v^2 + (R0*sigma_I)^2 from the data)
 *          --cv         also run cross-validation (leave one IC / one test out)
 *          --out NAME   output prefix (default "pooled")
 *          --parallel N cells in parallel per channel (default 3)
 *
 * Files used: only those with a pulse AND a working current sensor
 * (TEST3, TEST5, TEST6, TEST7). TEST_1 (dead sensor) and rest-only files are
 * skipped automatically.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ======================================================================== */
/*  1. OCV lookup table                                                     */
/* ======================================================================== */
/* Molicel INR-21700-P45B. Digitised from the datasheet 0.2C discharge curve
 * (23 C), capacity axis normalised to SOC, +15 mV added to undo the IR drop
 * at 0.9 A. Accuracy ~ +/-20 mV. A rested-cell OCV test would be better. */
#define OCV_N 21
static const float soc_tbl[OCV_N] = {
      0.00f, 0.05f, 0.10f, 0.15f, 0.20f, 0.25f, 0.30f,
      0.35f, 0.40f, 0.45f, 0.50f, 0.55f, 0.60f, 0.65f,
      0.70f, 0.75f, 0.80f, 0.85f, 0.90f, 0.95f, 1.00f };
static const float ocv_tbl[OCV_N] = {
      2.545f, 2.940f, 3.120f, 3.251f, 3.361f, 3.444f, 3.502f,
      3.552f, 3.611f, 3.663f, 3.714f, 3.764f, 3.809f, 3.849f,
      3.893f, 3.951f, 4.014f, 4.059f, 4.077f, 4.103f, 4.193f };
/*R0,R1,R2 lookups */
float R0_map[7][3] = {
    {0.0117f, 0.0085f, 0.0090f},
    {0.0110f, 0.0085f, 0.0090f},
    {0.0114f, 0.0087f, 0.0092f},
    {0.0107f, 0.0082f, 0.0088f},
    {0.0107f, 0.0083f, 0.0091f},
    {0.0113f, 0.0085f, 0.0089f},
    {0.0116f, 0.0085f, 0.0089f}
};

float R1_map[7][3] = {
    {0.0109f, 0.0029f, 0.0013f},
    {0.0069f, 0.0024f, 0.0012f},
    {0.0047f, 0.0026f, 0.0013f},
    {0.0034f, 0.0016f, 0.0010f},
    {0.0033f, 0.0023f, 0.0014f},
    {0.0033f, 0.0018f, 0.0011f},
    {0.0028f, 0.0017f, 0.0011f}
};

float R2_map[7][3] = {
    {0.0109f, 0.0029f, 0.0013f},
    {0.0069f, 0.0024f, 0.0012f},
    {0.0047f, 0.0026f, 0.0013f},
    {0.0034f, 0.0016f, 0.0010f},
    {0.0033f, 0.0023f, 0.0014f},
    {0.0033f, 0.0018f, 0.0011f},
    {0.0028f, 0.0017f, 0.0011f}
};

int tou1_map[7][3] = {
    {20, 36, 39},
    {31, 45, 39},
    {109, 105, 61},
    {36, 29, 26},
    {59, 77, 67},
    {40, 33, 29},
    {25, 39, 33}
};

int tou2_map[7][3] = {
    {20, 36, 39},
    {31, 45, 39},
    {109, 105, 61},
    {36, 29, 26},
    {59, 77, 67},
    {40, 33, 29},
    {25, 39, 33}
};

float temp_brkpt[3] = {278.0f, 293.0f, 313.0f};
float soc_brkpt[7]={0.00f, 0.10f, 0.25f, 0.50f, 0.75f, 0.90f, 1.00f};
/* Floor on dOCV/dSOC so H never goes ~0 on flat OCV regions (matters for LFP) */
#define OCV_MIN_SLOPE 0.05f   /* V per unit SOC */

static float clampf(float x, float lo, float hi)
{
    return (x < lo) ? lo : ((x > hi) ? hi : x);
}

static int ocv_segment(float soc)
{
    int i = 0;
    while (i < OCV_N - 2 && soc > soc_tbl[i + 1]) i++;
    return i;
}

float ocv_lookup(float soc)
{
    soc = clampf(soc, 0.0f, 1.0f);
    int i = ocv_segment(soc);
    float t = (soc - soc_tbl[i]) / (soc_tbl[i + 1] - soc_tbl[i]);
    return ocv_tbl[i] + t * (ocv_tbl[i + 1] - ocv_tbl[i]);
}

/* dOCV/dSOC : slope of the active table segment (this is H[0] in the EKF) */
float ocv_slope(float soc)
{
    soc = clampf(soc, 0.0f, 1.0f);
    int i = ocv_segment(soc);
    float s = (ocv_tbl[i + 1] - ocv_tbl[i]) / (soc_tbl[i + 1] - soc_tbl[i]);
    return (s < OCV_MIN_SLOPE) ? OCV_MIN_SLOPE : s;
}

/* Inverse lookup: rested terminal voltage -> SOC (use for initial SOC) */
float soc_from_ocv(float v)
{
    v = clampf(v, ocv_tbl[0], ocv_tbl[OCV_N - 1]);
    int i = 0;
    while (i < OCV_N - 2 && v > ocv_tbl[i + 1]) i++;
    float t = (v - ocv_tbl[i]) / (ocv_tbl[i + 1] - ocv_tbl[i]);
    return soc_tbl[i] + t * (soc_tbl[i + 1] - soc_tbl[i]);
}

/* ======================================================================== */
/*  2. Battery parameters + EKF                                             */
/* ======================================================================== */
typedef struct {
    float capacity_ah;   /* usable capacity, Ah                       */
    float eta;           /* coulombic efficiency (1.0 for Li-ion)      */
    float r0;            /* series resistance, ohm                     */
    float r1, c1;        /* RC pair 1 (fast), ohm / farad              */
    float r2, c2;        /* RC pair 2 (slow), ohm / farad              */
    float dt;            /* sample time, s                             */
} batt_params_t;

typedef struct {
    batt_params_t p;
    float a1, b1, a2, b2;     /* discretised RC coefficients            */
    float x[3];               /* [SOC, V1, V2]                          */
    float P[3][3];            /* state covariance                       */
    float Qd[3];              /* process noise (diagonal)               */
    float R;                  /* measurement noise variance, V^2        */
    float K[3];               /* last Kalman gain                       */
    float innov;              /* last innovation  (Vmeas - Vpred), V    */
    float S;                  /* last innovation variance, V^2          */
    float vt_pred;            /* last predicted terminal voltage, V     */
} ekf_t;

void ekf_init(ekf_t *e, const batt_params_t *p, float soc0,
              const float P0_diag[3], const float Qd[3], float R)
{
    memset(e, 0, sizeof(*e));
    e->p  = *p;
    e->a1 = expf(-p->dt / (p->r1 * p->c1));
    e->b1 = p->r1 * (1.0f - e->a1);
    e->a2 = expf(-p->dt / (p->r2 * p->c2));
    e->b2 = p->r2 * (1.0f - e->a2);

    e->x[0] = soc0;                       /* V1 = V2 = 0 at rest */
    for (int i = 0; i < 3; i++) {
        e->P[i][i] = P0_diag[i];
        e->Qd[i]   = Qd[i];
    }
    e->R = R;
}

/* Time update: Coulomb counting for SOC, exact discretisation for V1/V2 */
static void ekf_state_predict(ekf_t *e, float I)
{
    e->x[0] -= e->p.eta * I * e->p.dt / (3600.0f * e->p.capacity_ah);
    e->x[1]  = e->a1 * e->x[1] + e->b1 * I;
    e->x[2]  = e->a2 * e->x[2] + e->b2 * I;
    e->x[0]  = clampf(e->x[0], 0.0f, 1.0f);
}

static float ekf_vt_model(const ekf_t *e, float I)
{
    return ocv_lookup(e->x[0]) - e->p.r0 * I - e->x[1] - e->x[2];
}

/* One full EKF step. Returns the corrected SOC. */
float ekf_step(ekf_t *e, float I, float v_meas)
{
    /* ---------- PREDICT ---------- */
    ekf_state_predict(e, I);

    const float f[3] = { 1.0f, e->a1, e->a2 };       /* F = diag(f) */
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            e->P[i][j] *= f[i] * f[j];
    for (int i = 0; i < 3; i++) e->P[i][i] += e->Qd[i] * e->p.dt;  /* Qd is a per-second rate */

    /* ---------- UPDATE ---------- */
    const float H[3] = { ocv_slope(e->x[0]), -1.0f, -1.0f };

    e->vt_pred = ekf_vt_model(e, I);
    e->innov   = v_meas - e->vt_pred;

    float PHt[3];
    for (int i = 0; i < 3; i++)
        PHt[i] = e->P[i][0] * H[0] + e->P[i][1] * H[1] + e->P[i][2] * H[2];

    e->S = H[0] * PHt[0] + H[1] * PHt[1] + H[2] * PHt[2] + e->R;
    for (int i = 0; i < 3; i++) e->K[i] = PHt[i] / e->S;

    /* x = x_pred + K * innovation   (SOC = SOC_cc + K_soc * Verr) */
    for (int i = 0; i < 3; i++) e->x[i] += e->K[i] * e->innov;
    e->x[0] = clampf(e->x[0], 0.0f, 1.0f);

    /* Joseph form: P = (I-KH) P (I-KH)' + K R K'   (stays PSD in float) */
    float A[3][3], AP[3][3], Pn[3][3];
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            A[i][j] = ((i == j) ? 1.0f : 0.0f) - e->K[i] * H[j];
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            AP[i][j] = A[i][0] * e->P[0][j] + A[i][1] * e->P[1][j] + A[i][2] * e->P[2][j];
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            Pn[i][j] = AP[i][0] * A[j][0] + AP[i][1] * A[j][1] + AP[i][2] * A[j][2]
                     + e->K[i] * e->R * e->K[j];
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            e->P[i][j] = 0.5f * (Pn[i][j] + Pn[j][i]);   /* symmetrise */

    return e->x[0];
}

/* Cells in parallel per channel (default 3 = this pack, override: --parallel N).
 * The tables and capacity below are for ONE cell; a group of N parallel cells
 * has N x the capacity and 1/N the resistance at the same total current. */
static float g_par = 3.0f;

/* Base parameters that do NOT depend on SOC / temperature.
 * (R0, R1, R2, C1, C2 come from the lookup tables above.) */
static const batt_params_t BATT_BASE = { .capacity_ah = 4.2f, .eta = 1.0f };

#ifndef USE_FITTED_RC
/* Last breakpoint index i with brkpt[i] <= x, clamped to 0..n-1.
 * (Safe at both ends: x below first -> 0, x above last -> n-1.) */
static int bp_index(const float *brkpt, int n, float x)
{
    int idx = 0;
    for (int i = 1; i < n; i++)
        if (x >= brkpt[i]) idx = i;
    return idx;
}
#endif

/* Fill R0,R1,R2,C1,C2 from the SOC / temperature tables.
 * tou_map holds the time constants tau = R*C (s), so C = tau / R. */
#ifdef USE_FITTED_RC
/* ---- fitted 2RC parameters from fit_rc_params.py (per CELL, about 24-25 degC) ----
 * Build with:  gcc ... -DUSE_FITTED_RC -I<folder containing rc_params.h>
 * Linear interpolation over SOC, clamped outside the fitted range. Replaces the
 * R0/R1/R2/tau lookup tables above; there is no temperature dependence. */
#include "rc_params.h"

static float rc_interp(const float *y, float soc)
{
    if (soc <= rc_soc[0]) return y[0];
    for (int i = 1; i < RC_N; i++)
        if (soc <= rc_soc[i]) {
            float t = (soc - rc_soc[i - 1]) / (rc_soc[i] - rc_soc[i - 1]);
            return y[i - 1] + t * (y[i] - y[i - 1]);
        }
    return y[RC_N - 1];
}

static void batt_lookup(batt_params_t *p, float temp_K, float soc)
{
    (void)temp_K;
    p->capacity_ah = BATT_BASE.capacity_ah * g_par;
    p->r0 = rc_interp(rc_r0, soc) / g_par;
    p->r1 = rc_interp(rc_r1, soc) / g_par;
    p->r2 = rc_interp(rc_r2, soc) / g_par;
    p->c1 = rc_interp(rc_tau1, soc) / p->r1;
    p->c2 = rc_interp(rc_tau2, soc) / p->r2;
}
#else
static void batt_lookup(batt_params_t *p, float temp_K, float soc)
{
    p->capacity_ah = BATT_BASE.capacity_ah * g_par;
    int ti = bp_index(temp_brkpt, 3, temp_K);
    int si = bp_index(soc_brkpt, 7, soc);
    p->r0 = R0_map[si][ti] / g_par;
    p->r1 = R1_map[si][ti] / g_par;
    p->r2 = R2_map[si][ti] / g_par;
    p->c1 = (float)tou1_map[si][ti] / p->r1;
    p->c2 = (float)tou2_map[si][ti] / p->r2;
}
#endif /* USE_FITTED_RC */

/* Call BEFORE every ekf_step():  loads the parameters for the current
 * SOC / temperature and the dt of the step that is about to be taken. */
static void ekf_set_params(ekf_t *e, float temp_K, float soc, float dt)
{
    batt_params_t p = BATT_BASE;
    batt_lookup(&p, temp_K, soc);
    p.dt = dt;
    e->p  = p;
    e->a1 = expf(-dt / (p.r1 * p.c1));
    e->b1 = p.r1 * (1.0f - e->a1);
    e->a2 = expf(-dt / (p.r2 * p.c2));
    e->b2 = p.r2 * (1.0f - e->a2);
}

/* dt of sample k = time[k] - time[k-1]; first sample has no elapsed time. */
static float step_dt(const double *t, int k)
{
    if (k <= 0) return 0.0f;
    double d = t[k] - t[k - 1];
    return (d > 0.0) ? (float)d : 0.0f;       /* duplicate / bad stamps -> 0 */
}

/* Initial covariance: must also match in both files */
static const float P0_DIAG[3] = { 1e-2f, 1e-4f, 1e-4f };

/* Starting SOC. Set on the command line:  --soc 0.80   (or --soc 80 for percent)
 * If not given (negative), it is estimated from the first voltage sample, which
 * is only valid if the cell was resting before the log started.
 * Use the SAME value for ekf_tune and ekf_run. */
static float g_soc0 = -1.0f;
static float initial_soc(float v0) { return (g_soc0 >= 0.0f) ? g_soc0 : soc_from_ocv(v0); }

/* Create the filter with valid parameters (never leaves r1*c1 = 0) */
static void ekf_start(ekf_t *e, float temp0_K, float v0, const float Qd[3], float R)
{
    float soc0 = initial_soc(v0);
    batt_params_t p = BATT_BASE;
    batt_lookup(&p, temp0_K, soc0);
    p.dt = 1.0f;
    ekf_init(e, &p, soc0, P0_DIAG, Qd, R);
}


/* ====================================================================== */
/*  ASSUMPTION (NOT CONFIRMED): current sensor offset                      */
/*  The raw sensor reads about -2.7 A with no load (measured from the      */
/*  rest periods of TEST3/5/6/7: -2.69, -2.46, -2.75, -2.71 A).           */
/*  The filter uses   I = I_measured - ASSUMED_CURRENT_OFFSET_A            */
/*  Replace it once the real offset is confirmed, or pass --offset A.      */
/* ====================================================================== */
#define ASSUMED_CURRENT_OFFSET_A (-2.70f)

/* ======================================================================== */
/*  3. Data: prepared CSVs with the measured current                         */
/* ======================================================================== */
#define NTEST 4
static const char *TEST_NAME[NTEST] = { "TEST3", "TEST5", "TEST6", "TEST7" };

typedef struct {
    char    name[160];
    int     ic, test;                 /* IC number, index into TEST_NAME      */
    int     n;
    float  *V, *T, *Im;               /* V, K, measured current (A)           */
    double *time;
    int     pstart, pend;             /* pulse span from the clean current    */
    int     use_soc;                  /* rested start + long final rest       */
    float   vend;                     /* mean of the last 20 voltages         */
    float   rest_off;                 /* mean measured current after the pulse */
} pd_t;

/* Columns: Time, Voltage_Code, Current_A (clean, pulse locator only),
 *          Temperature_C, Current_measured_A.   Returns 1 if usable. */
static int load_pd(const char *fn, pd_t *d)
{
    memset(d, 0, sizeof(*d));
    FILE *f = fopen(fn, "r");
    if (!f) { fprintf(stderr, "cannot open %s\n", fn); return 0; }
    const char *b1 = strrchr(fn, '/'), *b2 = strrchr(fn, '\\');
    const char *base = (b1 > b2) ? b1 + 1 : (b2 ? b2 + 1 : fn);
    snprintf(d->name, sizeof d->name, "%s", base);
    char *dot = strrchr(d->name, '.'); if (dot) *dot = '\0';

    d->test = -1;
    for (int i = 0; i < NTEST; i++) if (strstr(d->name, TEST_NAME[i])) d->test = i;
    const char *p = strstr(d->name, "_IC");
    d->ic = p ? atoi(p + 3) : 0;
    if (d->test < 0) { fclose(f); return 0; }               /* other tests: skip */

    int cap = 512, n = 0;
    d->V = malloc(cap * sizeof(float)); d->T = malloc(cap * sizeof(float));
    d->Im = malloc(cap * sizeof(float)); d->time = malloc(cap * sizeof(double));
    float *Ic = malloc(cap * sizeof(float));
    char line[512];
    while (fgets(line, sizeof line, f)) {
        double t; float v, ic, tc, im;
        if (sscanf(line, "%lf,%f,%f,%f,%f", &t, &v, &ic, &tc, &im) != 5) continue;
        if (n == cap) {
            cap *= 2;
            d->V = realloc(d->V, cap * sizeof(float)); d->T = realloc(d->T, cap * sizeof(float));
            d->Im = realloc(d->Im, cap * sizeof(float)); d->time = realloc(d->time, cap * sizeof(double));
            Ic = realloc(Ic, cap * sizeof(float));
        }
        d->V[n] = v * 0.0001f; d->T[n] = tc + 273.15f; d->Im[n] = im; d->time[n] = t; Ic[n] = ic; n++;
    }
    fclose(f);
    d->n = n;
    int ok = n >= 100;
    d->pstart = d->pend = -1;
    for (int k = 0; ok && k < n; k++)
        if (fabsf(Ic[k]) > 1.0f) { if (d->pstart < 0) d->pstart = k; d->pend = k + 1; }
    free(Ic);
    if (!ok || d->pstart < 0 || d->pend - d->pstart < 5) ok = 0;
    if (ok) {                                           /* dead sensor?          */
        double s = 0, s2 = 0;
        for (int k = 0; k < n; k++) { s += d->Im[k]; s2 += (double)d->Im[k] * d->Im[k]; }
        double m = s / n, sd = sqrt(fmax(s2 / n - m * m, 0.0));
        if (sd < 0.5) ok = 0;
    }
    if (!ok) { free(d->V); free(d->T); free(d->Im); free(d->time); return 0; }
    double tend = d->time[d->pend - 1], sum = 0; int cnt = 0;
    for (int k = d->pend; k < n; k++)
        if (d->time[k] > tend + 120.0) { sum += d->Im[k]; cnt++; }
    d->rest_off = cnt ? (float)(sum / cnt) : 0.0f / 0.0f;
    double vs = 0; for (int k = n - 20; k < n; k++) vs += d->V[k];
    d->vend = (float)(vs / 20.0);
    d->use_soc = (d->pstart > 0) && (d->time[n - 1] - tend > 600.0);
    return 1;
}

/* ======================================================================== */
/*  4. Pooled cost                                                          */
/* ======================================================================== */
static float g_offset = ASSUMED_CURRENT_OFFSET_A;
static float g_stress = 1.0f;
static float g_wsoc   = 0.1f;

typedef struct { double sv2; long nv; double ss2; int ns; } acc_t;

static void run_file(const pd_t *d, float qs, float qr, float R, float off, acc_t *a)
{
    ekf_t e;
    const float Qd[3] = { qs, qr, qr };
    ekf_start(&e, d->T[0], d->V[0], Qd, R);
    int skip = d->n / 20;
    for (int k = 0; k < d->n; k++) {
        ekf_set_params(&e, d->T[k], e.x[0], step_dt(d->time, k));
        ekf_step(&e, d->Im[k] - off, d->V[k]);
        if (k < skip) continue;
        a->sv2 += (double)e.innov * e.innov; a->nv++;
    }
    if (d->use_soc) {
        double err = (double)e.x[0] - soc_from_ocv(d->vend);
        a->ss2 += err * err; a->ns++;
    }
}

/* Cost over the files flagged in mask. offsets: nominal and (optionally) +/- stress.
 * Returns J (V); jv_nom (V) and js_nom (fraction) are the nominal-offset parts. */
static double pooled_cost(const pd_t *all, int nf, const char *mask, double lqs, double lqr, double lR,
                          double *jv_nom, double *js_nom)
{
    float qs = powf(10.0f, (float)lqs), qr = powf(10.0f, (float)lqr), R = powf(10.0f, (float)lR);
    int nsc = (g_stress > 0.0f) ? 3 : 1;
    float offs[3] = { g_offset, g_offset + g_stress, g_offset - g_stress };
    double total = 0;
    for (int s = 0; s < nsc; s++) {
        acc_t a = { 0, 0, 0, 0 };
        for (int i = 0; i < nf; i++) if (!mask || mask[i]) run_file(&all[i], qs, qr, R, offs[s], &a);
        double jv = a.nv ? sqrt(a.sv2 / a.nv) : 1e9;
        double js = a.ns ? sqrt(a.ss2 / a.ns) : 0.0;
        double J = jv + g_wsoc * js;
        if (!isfinite(J)) J = 1e9;
        if (s == 0) { if (jv_nom) *jv_nom = jv; if (js_nom) *js_nom = js; }
        total += J;
    }
    return total / nsc;
}

/* ---- search: coarse grid, then pattern refinement --------------------- */
#define NQS 7
#define NQR 7
#define NR  8
static const double G_QS[NQS] = { -9, -8, -7, -6, -5, -4, -3 };
static const double G_QR[NQR] = { -11, -10, -9, -8, -7, -6, -5 };
static const double G_R_FULL[NR] = { -7.65, -6, -5, -4, -3.5, -3, -2.5, -2 };   /* 2.25e-8 .. 1e-2 */
static double g_R[NR];
static int    g_nR   = NR;
static int    g_fixR = 1;      /* default: R fixed from physics, only Q is searched */

static double cost_grid[NQS][NQR][NR];

static void grid_search(const pd_t *all, int nf, const char *mask, double best[3], double *Jbest)
{
    *Jbest = 1e30;
    for (int a = 0; a < NQS; a++) for (int b = 0; b < NQR; b++) for (int c = 0; c < g_nR; c++) {
        double J = pooled_cost(all, nf, mask, G_QS[a], G_QR[b], g_R[c], NULL, NULL);
        cost_grid[a][b][c] = J;
        if (J < *Jbest) { *Jbest = J; best[0] = G_QS[a]; best[1] = G_QR[b]; best[2] = g_R[c]; }
    }
}

/* "Robust pick": among all grid points whose cost is within tol of the best,
 * take the one with the largest q_soc (then largest q_rc): a flat valley means
 * the data cannot tell them apart, and larger Q reacts faster to sensor error. */
static void robust_pick(double Jbest, double tol, double pick[3])
{
    double bq = -99, br = -99, bR = 0; double Jp = 1e30;
    for (int a = 0; a < NQS; a++) for (int b = 0; b < NQR; b++) for (int c = 0; c < g_nR; c++) {
        double J = cost_grid[a][b][c];
        if (J > Jbest * (1.0 + tol)) continue;
        if (G_QS[a] > bq || (G_QS[a] == bq && G_QR[b] > br) ||
            (G_QS[a] == bq && G_QR[b] == br && J < Jp)) { bq = G_QS[a]; br = G_QR[b]; bR = g_R[c]; Jp = J; }
    }
    pick[0] = bq; pick[1] = br; pick[2] = bR;
}

static void refine(const pd_t *all, int nf, const char *mask, double x[3], double *J)
{
    const double lo[3] = { -12, -12, -8 }, hi[3] = { -2, -2, -1.5 };
    *J = pooled_cost(all, nf, mask, x[0], x[1], x[2], NULL, NULL);
    double step = 0.5;
    for (int it = 0; it < 100 && step > 0.05; it++) {
        int imp = 0;
        for (int dim = 0; dim < (g_fixR ? 2 : 3); dim++) for (int s = -1; s <= 1; s += 2) {
            double y[3] = { x[0], x[1], x[2] };
            y[dim] += s * step; if (y[dim] < lo[dim]) y[dim] = lo[dim]; if (y[dim] > hi[dim]) y[dim] = hi[dim];
            if (y[dim] == x[dim]) continue;
            double Jy = pooled_cost(all, nf, mask, y[0], y[1], y[2], NULL, NULL);
            if (Jy < *J - 1e-7) { x[0] = y[0]; x[1] = y[1]; x[2] = y[2]; *J = Jy; imp = 1; }
        }
        if (!imp) step *= 0.5;
    }
}

/* Removes a flag such as "--cv" from argv; returns 1 if it was there */
static int take_flag(int *argc, char **argv, const char *flag)
{
    for (int i = 1; i < *argc; i++)
        if (strcmp(argv[i], flag) == 0) {
            for (int j = i; j + 1 <= *argc; j++) argv[j] = argv[j + 1];
            (*argc)--;
            return 1;
        }
    return 0;
}

static void banner(void)
{
    printf("\n##############################################################\n");
    printf("## ASSUMPTION - NOT CONFIRMED: current sensor offset = %+.2f A\n", g_offset);
    printf("## (it reads about -2.7 A with no load; filter uses I = I_meas - offset)\n");
    printf("## Robustness: offsets %+.2f, %+.2f and %+.2f A are all evaluated\n", g_offset, g_offset + g_stress, g_offset - g_stress);
    printf("##############################################################\n\n");
}

static void save_qr(const char *path, const double x[3], const char *note)
{
    FILE *f = fopen(path, "w"); if (!f) return;
    fprintf(f, "%.6e %.6e %.6e\n", pow(10, x[0]), pow(10, x[1]), pow(10, x[2]));
    fprintf(f, "# %s\n", note);                 /* ekf_run reads only the first 3 numbers */
    fclose(f);
}

int main(int argc, char **argv)
{
    const char *out = "pooled";
    double tol = 0.02;
    double ev[3] = { 0, 0, 0 }; int do_eval = 0;
    int do_cv = take_flag(&argc, argv, "--cv");
    if (take_flag(&argc, argv, "--free-r")) g_fixR = 0;
    const char *files[8192]; int nfn = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--offset") && i + 1 < argc)        g_offset = (float)atof(argv[++i]);
        else if (!strcmp(argv[i], "--stress") && i + 1 < argc)   g_stress = (float)atof(argv[++i]);
        else if (!strcmp(argv[i], "--w-soc") && i + 1 < argc)    g_wsoc = (float)atof(argv[++i]);
        else if (!strcmp(argv[i], "--tol") && i + 1 < argc)      tol = atof(argv[++i]);
        else if (!strcmp(argv[i], "--out") && i + 1 < argc)      out = argv[++i];
        else if (!strcmp(argv[i], "--eval") && i + 3 < argc)   { ev[0] = log10(atof(argv[i + 1])); ev[1] = log10(atof(argv[i + 2])); ev[2] = log10(atof(argv[i + 3])); do_eval = 1; i += 3; }
        else if (!strcmp(argv[i], "--parallel") && i + 1 < argc) g_par = (float)atof(argv[++i]);
        else if (nfn < 8192) files[nfn++] = argv[i];
    }
    if (nfn == 0) { fprintf(stderr, "usage: %s [options] file1.csv file2.csv ...\n", argv[0]); return 1; }

    pd_t *all = calloc(nfn, sizeof(pd_t)); int nf = 0;
    for (int i = 0; i < nfn; i++) { pd_t d; if (load_pd(files[i], &d)) all[nf++] = d; }
    if (nf == 0) { fprintf(stderr, "no usable files (need a pulse + working current sensor)\n"); return 1; }

    banner();
    printf("Files used: %d  (", nf);
    for (int t = 0; t < NTEST; t++) { int c = 0; for (int i = 0; i < nf; i++) c += (all[i].test == t); printf("%s %d%s", TEST_NAME[t], c, t < NTEST - 1 ? ", " : ""); }
    printf(")\n\nMeasured rest offset per test vs the assumed value (mean over channels, A):\n");
    for (int t = 0; t < NTEST; t++) {
        double s = 0, s2 = 0; int c = 0;
        for (int i = 0; i < nf; i++) if (all[i].test == t && isfinite(all[i].rest_off)) { s += all[i].rest_off; s2 += (double)all[i].rest_off * all[i].rest_off; c++; }
        if (!c) continue;
        double m = s / c, sd = sqrt(fmax(s2 / c - m * m, 0));
        printf("  %-6s measured %+.2f A (spread %.2f)  assumed %+.2f A  difference %+.2f A%s\n", TEST_NAME[t], m, sd,
               g_offset, m - g_offset, fabs(m - g_offset) > 0.5 ? "   <-- CHECK" : "");
    }

    /* ---- R from physics: voltage noise + current noise acting through R0 ---- */
    {
        double s2 = 0; long c = 0;
        for (int i = 0; i < nf; i++) {
            double tend = all[i].time[all[i].pend - 1];
            for (int k = all[i].pend; k < all[i].n; k++)
                if (all[i].time[k] > tend + 120.0 && isfinite(all[i].rest_off)) {
                    double d = all[i].Im[k] - all[i].rest_off; s2 += d * d; c++;
                }
        }
        double sigI = c ? sqrt(s2 / c) : 0.0;
        batt_params_t pp = BATT_BASE; batt_lookup(&pp, 298.15f, 0.30f);
        double sigV = 0.00015, Rphys = sigV * sigV + (double)pp.r0 * pp.r0 * sigI * sigI;
        if (g_fixR) {
            g_nR = 1; g_R[0] = log10(Rphys);
            printf("\nR is FIXED from physics: voltage noise %.2f mV, current noise %.2f A (measured at rest),\n"
                   "group R0 %.2f mOhm  ->  R = %.1e V^2   (use --free-r to search R as well)\n",
                   sigV * 1e3, sigI, pp.r0 * 1e3, Rphys);
        } else {
            g_nR = NR; for (int j = 0; j < NR; j++) g_R[j] = G_R_FULL[j];
        }
    }

    if (do_eval) {
        double jve, jse, Je = pooled_cost(all, nf, NULL, ev[0], ev[1], ev[2], &jve, &jse);
        printf("\nEVAL q_soc %.1e  q_rc %.1e  R %.1e :  J = %.3f mV  (voltage %.3f mV, SOC term %.2f %%)\n",
               pow(10, ev[0]), pow(10, ev[1]), pow(10, ev[2]), Je * 1e3, jve * 1e3, jse * 100);
    }

    /* ---- full-data search ---- */
    double best[3], Jbest;
    printf("\nStage 1: coarse grid (%d combinations) ...\n", NQS * NQR * g_nR); fflush(stdout);
    grid_search(all, nf, NULL, best, &Jbest);
    FILE *fl = fopen("pooled_landscape.csv", "w");
    if (fl) {
        fprintf(fl, "q_soc,q_rc,R,J_mV\n");
        for (int a = 0; a < NQS; a++) for (int b = 0; b < NQR; b++) for (int c = 0; c < g_nR; c++)
            fprintf(fl, "%.3e,%.3e,%.3e,%.4f\n", pow(10, G_QS[a]), pow(10, G_QR[b]), pow(10, g_R[c]), cost_grid[a][b][c] * 1e3);
        fclose(fl);
    }
    double pick[3]; robust_pick(Jbest, tol, pick);
    printf("Stage 2: refinement from the grid minimum ...\n"); fflush(stdout);
    double x[3] = { best[0], best[1], best[2] }, Jr; refine(all, nf, NULL, x, &Jr);

    double jv, js, jvp, jsp, Jp = pooled_cost(all, nf, NULL, pick[0], pick[1], pick[2], &jvp, &jsp);
    pooled_cost(all, nf, NULL, x[0], x[1], x[2], &jv, &js);
    printf("\nRESULT (all %d files, one Q,R)\n", nf);
    printf("  minimum cost : q_soc %.1e  q_rc %.1e  R %.1e   J = %.3f mV   (voltage %.3f mV, SOC term %.2f %%)\n",
           pow(10, x[0]), pow(10, x[1]), pow(10, x[2]), Jr * 1e3, jv * 1e3, js * 100);
    printf("  robust pick  : q_soc %.1e  q_rc %.1e  R %.1e   J = %.3f mV   (voltage %.3f mV, SOC term %.2f %%)\n",
           pow(10, pick[0]), pow(10, pick[1]), pow(10, pick[2]), Jp * 1e3, jvp * 1e3, jsp * 100);
    printf("  (robust pick = largest q_soc among grid points within %.0f %% of the best cost)\n", tol * 100);
    char note[200], path[300];
    snprintf(note, sizeof note, "pooled tuning, ASSUMED current offset %+.2f A (UNCONFIRMED), stress +/-%.2f A", g_offset, g_stress);
    snprintf(path, sizeof path, "%s_min_qr.txt", out);    save_qr(path, x, note);
    snprintf(path, sizeof path, "%s_robust_qr.txt", out); save_qr(path, pick, note);

    /* ---- how flat is the valley? q_soc profile at the best (q_rc, R) ---- */
    printf("\nCost against q_soc (q_rc and R at their grid-best values):\n");
    int bb = 0, bc = 0;
    for (int b = 0; b < NQR; b++) if (G_QR[b] == best[1]) bb = b;
    for (int c = 0; c < g_nR; c++) if (g_R[c] == best[2]) bc = c;
    for (int a = 0; a < NQS; a++) printf("  q_soc %.0e : %.3f mV\n", pow(10, G_QS[a]), cost_grid[a][bb][bc] * 1e3);

    /* ---- cross-validation ---- */
    if (do_cv) {
        printf("\nCROSS-VALIDATION (tune on the training files, score on the held-out files, grid search only)\n");
        printf("  %-22s %-34s %12s %12s\n", "held out", "Q,R chosen on the rest", "held-out J", "J with full-data Q,R");
        char *mask = malloc(nf), *inv = malloc(nf);
        for (int fold = 0; fold < 2 + NTEST; fold++) {
            char lab[40];
            for (int i = 0; i < nf; i++) {
                int held = (fold < 2) ? (all[i].ic == fold + 1) : (all[i].test == fold - 2);
                mask[i] = !held; inv[i] = held;
            }
            if (fold < 2) snprintf(lab, sizeof lab, "IC%d", fold + 1); else snprintf(lab, sizeof lab, "%s", TEST_NAME[fold - 2]);
            int nh = 0; for (int i = 0; i < nf; i++) nh += inv[i];
            if (nh == 0 || nh == nf) continue;
            double b2[3], J2, p2[3];
            grid_search(all, nf, mask, b2, &J2);
            robust_pick(J2, tol, p2);
            double Jh = pooled_cost(all, nf, inv, p2[0], p2[1], p2[2], NULL, NULL);
            double Jf = pooled_cost(all, nf, inv, pick[0], pick[1], pick[2], NULL, NULL);
            printf("  %-22s q_soc %.0e q_rc %.0e R %.0e   %9.3f mV %9.3f mV\n", lab, pow(10, p2[0]), pow(10, p2[1]), pow(10, p2[2]), Jh * 1e3, Jf * 1e3);
            fflush(stdout);
        }
        free(mask); free(inv);
    }
    banner();
    printf("Saved: %s_min_qr.txt, %s_robust_qr.txt (line 2 records the assumed offset), pooled_landscape.csv\n", out, out);
    return 0;
}
