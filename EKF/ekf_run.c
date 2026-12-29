/*
 * ekf_run.c  --  run the SOC EKF on ONE log with ALREADY-TUNED Q and R
 *
 * Input : log.csv  Time(s), Voltage_Code, Current_A, Temperature_C
 *         a "q_soc q_rc R" file (written by ekf_tune, default tuned_qr.txt)
 * Output: ekf_out.csv   k, time, I, Vt_meas, Vt_pred, soc, K_soc, K_v1, K_v2
 *         and the mean settled Kalman gain on stdout.
 *
 * Current_A is handled exactly as in ekf_tune (used as is when it varies,
 * rebuilt from the voltage steps when the column is one constant).
 *
 *   gcc -O2 -std=c99 ekf_run.c -o ekf_run -lm
 *   In powershell 
 * New-Item -ItemType Directory -Force out | Out-Null
foreach ($f in Get-ChildItem hppc_prepared -Recurse -Filter *.csv) {
  ./ekf_run $f.FullName pooled_robust_qr.txt
  Move-Item ekf_out.csv ("out\" + $f.BaseName + "_out.csv") -Force
}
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

/* Looks for "--soc <value>" anywhere in the arguments, stores it and removes it
 * from argv so the remaining positional arguments keep their usual meaning. */
static void parse_soc_option(int *argc, char **argv)
{
    for (int i = 1; i < *argc; i++) {
        if (strcmp(argv[i], "--soc") != 0) continue;
        char *end = NULL;
        float s = (i + 1 < *argc) ? strtof(argv[i + 1], &end) : -1.0f;
        if (i + 1 >= *argc || end == argv[i + 1] || *end != '\0') {
            fprintf(stderr, "ERROR: --soc needs a number, e.g. --soc 0.80 or --soc 80\n");
            exit(1);
        }
        if (s > 1.0f) s *= 0.01f;                       /* 80 -> 0.80 */
        if (s < 0.0f || s > 1.0f) {
            fprintf(stderr, "ERROR: --soc must be between 0 and 1 (or 0 and 100 %%)\n");
            exit(1);
        }
        g_soc0 = s;
        for (int j = i; j + 2 <= *argc; j++) argv[j] = argv[j + 2];
        *argc -= 2;
        return;
    }
}

/* Create the filter with valid parameters (never leaves r1*c1 = 0) */
static void ekf_start(ekf_t *e, float temp0_K, float v0, const float Qd[3], float R)
{
    float soc0 = initial_soc(v0);
    batt_params_t p = BATT_BASE;
    batt_lookup(&p, temp0_K, soc0);
    p.dt = 1.0f;
    ekf_init(e, &p, soc0, P0_DIAG, Qd, R);
}

/* ======================================================================== */
/*  3. Data loading + current reconstruction                                */
/* ======================================================================== */
typedef struct {
    char    name[128];            /* file name without folder / extension   */
    int     n;
    float  *I, *V, *T;            /* A (discharge +), V, K                   */
    double *time;                 /* s                                       */
    int     pulse_start, pulse_end;   /* sample indices, -1 = none found     */
} drive_t;

/* Columns: Time(s), Voltage_Code, Current_A, Temperature_C  (header skipped).
 * Voltage_Code * 100 uA = volts. */
static int load_drive(const char *fn, drive_t *d)
{
    memset(d, 0, sizeof(*d));
    d->pulse_start = d->pulse_end = -1;

    FILE *f = fopen(fn, "r");
    if (!f) { fprintf(stderr, "ERROR: cannot open '%s'\n", fn); return -1; }

    const char *b1 = strrchr(fn, '/'), *b2 = strrchr(fn, '\\');
    const char *base = (b1 > b2) ? b1 + 1 : (b2 ? b2 + 1 : fn);
    snprintf(d->name, sizeof d->name, "%s", base);
    char *dot = strrchr(d->name, '.');
    if (dot) *dot = '\0';

    int cap = 512, n = 0;
    d->I = malloc(cap * sizeof(float));  d->V = malloc(cap * sizeof(float));
    d->T = malloc(cap * sizeof(float));  d->time = malloc(cap * sizeof(double));

    char line[512];
    while (fgets(line, sizeof line, f)) {
        double ti; float v, i, temp;
        if (sscanf(line, "%lf,%f,%f,%f", &ti, &v, &i, &temp) != 4) continue;
        if (n == cap) {
            cap *= 2;
            d->I = realloc(d->I, cap * sizeof(float));
            d->V = realloc(d->V, cap * sizeof(float));
            d->T = realloc(d->T, cap * sizeof(float));
            d->time = realloc(d->time, cap * sizeof(double));
        }
        d->I[n] = i; d->V[n] = v * 0.0001f; d->T[n] = temp + 273.15f; d->time[n] = ti; n++;
    }
    fclose(f);
    d->n = n;
    if (n < 10) { fprintf(stderr, "ERROR: '%s' has too few numeric rows (%d)\n", fn, n); return -1; }
    return n;
}

static void free_drive(drive_t *d)
{
    free(d->I); free(d->V); free(d->T); free(d->time);
    memset(d, 0, sizeof(*d));
}

/*
 * The Current_A column in these logs is a constant (13.5 A) even while the
 * cell is clearly resting, so the real discharge pulse is located from the
 * voltage: start = first single-sample drop larger than PULSE_STEP_V,
 *           end   = first single-sample rise larger than PULSE_STEP_V after it
 *                   (none -> pulse lasts to the end of the log).
 * If there is no step but the voltage falls steadily from the first sample,
 * the pulse is taken to start at sample 0 (log began mid-pulse).
 * Returns 1 if a usable pulse was found.
 */
#define PULSE_STEP_V      0.005f    /* 5 mV in one sample                    */
#define PULSE_MIN_SAMPLES 5

static int detect_pulse(drive_t *d)
{
    d->pulse_start = d->pulse_end = -1;
    for (int k = 1; k < d->n; k++)
        if (d->V[k] - d->V[k - 1] < -PULSE_STEP_V) { d->pulse_start = k; break; }
    if (d->pulse_start < 0) {
        /* No step: the pulse may already have been running when the log started.
         * Then the voltage keeps falling from the first sample onward. */
        int m = (d->n > 20) ? 20 : d->n - 1;
        if (d->V[0] - d->V[m] > 0.015f && d->V[0] - d->V[d->n - 1] > 0.05f)
            d->pulse_start = 0;
        else
            return 0;
    }

    d->pulse_end = d->n;
    for (int k = d->pulse_start + 1; k < d->n; k++)
        if (d->V[k] - d->V[k - 1] > PULSE_STEP_V) { d->pulse_end = k; break; }

    if (d->pulse_end - d->pulse_start < PULSE_MIN_SAMPLES) {
        d->pulse_start = d->pulse_end = -1;
        return 0;
    }
    return 1;
}

/* I = recorded value inside the pulse, 0 outside (0 everywhere if no pulse) */
static void rebuild_current(drive_t *d)
{
    float ip = (d->pulse_start >= 0) ? d->I[d->pulse_start] : 0.0f;
    for (int k = 0; k < d->n; k++)
        d->I[k] = (d->pulse_start >= 0 && k >= d->pulse_start && k < d->pulse_end) ? ip : 0.0f;
}

/* Decide what to do with the Current_A column.
 *  - Column varies (output of prepare_hppc.py): trusted as is; the pulse is the
 *    span where |I| > 1 A.
 *  - Column is one constant value (old processed logs, all 13.5): legacy path,
 *    the pulse is located from the voltage and the current is rebuilt.
 *  - --raw-current: always trusted as is.
 * Returns 1 if a discharge pulse exists. */
static int prepare_current(drive_t *d, int raw_current)
{
    float imin = d->I[0], imax = imin;
    for (int k = 1; k < d->n; k++) {
        if (d->I[k] < imin) imin = d->I[k];
        if (d->I[k] > imax) imax = d->I[k];
    }
    if (raw_current || (imax - imin) > 1e-6f) {
        d->pulse_start = d->pulse_end = -1;
        for (int k = 0; k < d->n; k++)
            if (fabsf(d->I[k]) > 1.0f) {
                if (d->pulse_start < 0) d->pulse_start = k;
                d->pulse_end = k + 1;
            }
        if (d->pulse_start < 0 || d->pulse_end - d->pulse_start < PULSE_MIN_SAMPLES) {
            d->pulse_start = d->pulse_end = -1;
            return 0;
        }
        return 1;
    }
    int found = detect_pulse(d);
    rebuild_current(d);
    return found;
}

static void describe_pulse(const drive_t *d, char *buf, size_t sz)
{
    if (d->pulse_start < 0) { snprintf(buf, sz, "none"); return; }
    double t0 = d->time[0];
    if (d->pulse_end >= d->n)
        snprintf(buf, sz, "%.0fs..end", d->time[d->pulse_start] - t0);
    else
        snprintf(buf, sz, "%.0fs..%.0fs", d->time[d->pulse_start] - t0, d->time[d->pulse_end] - t0);
}

/* Removes a flag such as "--raw-current" from argv; returns 1 if it was there */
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

int main(int argc, char **argv)
{
    int raw_current = take_flag(&argc, argv, "--raw-current");
    for (int i = 1; i + 1 < argc; i++)                  /* --parallel N */
        if (!strcmp(argv[i], "--parallel")) {
            g_par = (float)atof(argv[i + 1]);
            for (int j = i; j + 2 <= argc; j++) argv[j] = argv[j + 2];
            argc -= 2;
            break;
        }
    if (g_par < 0.5f) { fprintf(stderr, "ERROR: --parallel must be >= 1\n"); return 1; }
    parse_soc_option(&argc, argv);
    if (argc < 2) {
        fprintf(stderr, "usage: %s log.csv [qr_file] [--soc 0.80] [--parallel N] [--raw-current]\n", argv[0]);
        return 1;
    }
    const char *qr_file = (argc >= 3) ? argv[2] : "tuned_qr.txt";

    float q_soc, q_rc, R;
    FILE *fq = fopen(qr_file, "r");
    if (!fq || fscanf(fq, "%e %e %e", &q_soc, &q_rc, &R) != 3) {
        fprintf(stderr, "cannot read q_soc q_rc R from %s\n", qr_file);
        return 1;
    }
    fclose(fq);
    printf("Using q_soc=%.3e  q_rc=%.3e  R=%.3e\n", q_soc, q_rc, R);

    drive_t d;
    if (load_drive(argv[1], &d) < 0) return 1;
    int found = prepare_current(&d, raw_current);
    if (!raw_current && !found) fprintf(stderr, "WARNING: no discharge pulse in this file, current is zero throughout\n");
    char pb[40]; describe_pulse(&d, pb, sizeof pb);
    printf("Loaded %d samples from %s | pulse: %s | Initial SOC = %.1f %% (%s)\n", d.n, d.name, pb,
           initial_soc(d.V[0]) * 100.0f,
           g_soc0 >= 0.0f ? "user-specified" : "estimated from first voltage");

    ekf_t e;
    const float Qd[3] = { q_soc, q_rc, q_rc };
    ekf_start(&e, d.T[0], d.V[0], Qd, R);

    FILE *fo = fopen("ekf_out.csv", "w");
    if (!fo) { perror("ekf_out.csv"); return 1; }
    fprintf(fo, "k,time,I,Vt_meas,Vt_pred,soc,K_soc,K_v1,K_v2\n");

    double ks[3] = { 0, 0, 0 };
    int k0 = d.n / 2;                              /* settled half of the run */
    for (int k = 0; k < d.n; k++) {
        ekf_set_params(&e, d.T[k], e.x[0], step_dt(d.time, k));
        float soc = ekf_step(&e, d.I[k], d.V[k]);
        fprintf(fo, "%d,%.3f,%.4f,%.4f,%.4f,%.5f,%.6f,%.6f,%.6f\n", k, d.time[k] - d.time[0],
                d.I[k], d.V[k], e.vt_pred, soc, e.K[0], e.K[1], e.K[2]);
        if (k >= k0) for (int i = 0; i < 3; i++) ks[i] += e.K[i];
    }
    fclose(fo);

    printf("Final SOC = %.4f\n", e.x[0]);
    printf("Mean K (settled) = [%.5f  %.5f  %.5f]\n",
           ks[0] / (d.n - k0), ks[1] / (d.n - k0), ks[2] / (d.n - k0));
    printf("Wrote ekf_out.csv\n");
    free_drive(&d);
    return 0;
}
