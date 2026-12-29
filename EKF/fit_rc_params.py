#!/usr/bin/env python3
"""
fit_rc_params.py -- fit R0, R1, tau1, R2, tau2 of the 2RC model from the HPPC
pulse + relaxation logs written by prepare_hppc.py

    python fit_rc_params.py --data hppc_prepared --out rc_fit

Method (open loop, the EKF is NOT involved)
  Every file is simulated from its own start with the clean 13.5 A step:
      Vt(t) = OCV(SOC(t)) + dV - R0*I - V1(t) - V2(t)
      SOC(t) by coulomb counting (capacity = cell capacity x cells in parallel)
      V1, V2: first-order branches, solved exactly for a step current
  and R0, R1, tau1, R2, tau2 (+ dV, a constant shift that absorbs the +/-20 mV
  uncertainty of the digitised OCV table) are adjusted by least squares until
  the simulated voltage matches the measured one over pulse AND relaxation.
  The discretisation matches ekf_run.c: current I_k acts over (t_k-1, t_k].

  * R0 comes from the instant step at the pulse edges, tau/R of the two branches
    from the relaxation after the pulse (current = 0 there), then all are
    refined together.
  * Files that start mid-pulse (TEST5) also fit the initial V1, V2 and take
    their SOC anchor from the rested voltage at the END of the log.
  * Several starting points are tried, tau1 and tau2 are kept in separate ranges
    so the branches cannot swap.
  * A 1-RC fit is done too; if it is as good as the 2-RC fit the second branch is
    not supported by the data (reported per file).

Outputs (in --out):
    rc_fit_all.csv      one row per channel and test (group-level values)
    rc_fit_summary.csv  median over channels per test, per-cell values
    rc_params.h         table for the C programs (per CELL values, SOC grid)
All resistances in the CSVs are for the 3-cell group, in ohm; rc_params.h holds
per-cell values (x cells in parallel), as the C programs expect.
"""
import argparse
import glob
import os
import re
import sys

import numpy as np
import pandas as pd
from scipy.optimize import least_squares

# Datasheet OCV (same table as in ekf_tune.c / ekf_run.c)
SOC_T = np.linspace(0.0, 1.0, 21)
OCV_T = np.array([2.545, 2.940, 3.120, 3.251, 3.361, 3.444, 3.502, 3.552, 3.611, 3.663, 3.714,
                  3.764, 3.809, 3.849, 3.893, 3.951, 4.014, 4.059, 4.077, 4.103, 4.193])

CELL_AH = 4.2
PULSE_A = 13.5


def ocv(soc):
    return np.interp(soc, SOC_T, OCV_T)


def ocv_inv(v):
    return float(np.interp(v, OCV_T, SOC_T))


def branch(s, ta, tb, R, tau, I, v0):
    """Exact voltage of one RC branch for a current step I on [ta, tb]."""
    v = np.zeros_like(s)
    inside = (s >= ta) & (s <= tb)
    v[inside] = R * I + (v0 - R * I) * np.exp(-(s[inside] - ta) / tau)
    vb = R * I + (v0 - R * I) * np.exp(-(tb - ta) / tau)
    after = s > tb
    v[after] = vb * np.exp(-(s[after] - tb) / tau)
    if v0 != 0.0:                                     # mid-pulse start: before ta nothing
        pass
    return v


class Case:
    """One file prepared for fitting."""

    def __init__(self, path, n_par):
        d = pd.read_csv(path)
        self.name = os.path.basename(path)
        self.s = d["Time"].values.astype(float)
        self.v = d["Voltage_Code"].values * 1e-4
        self.i = d["Current_A"].values
        self.n_par = n_par
        on = np.where(np.abs(self.i) > 1.0)[0]
        self.has_pulse = len(on) > 0
        if not self.has_pulse:
            return
        self.k0, self.k1 = int(on[0]), int(on[-1]) + 1
        self.mid_start = self.k0 == 0                   # pulse already running
        self.I = float(np.median(self.i[on]))
        # effective step edges for the C-style discretisation
        self.ta = self.s[0] if self.k0 == 0 else self.s[self.k0 - 1]
        self.tb = self.s[self.k1 - 1]
        self.cap = CELL_AH * n_par
        self.Ion = np.zeros_like(self.s)
        self.Ion[self.k0:self.k1] = self.I
        self.v0 = float(self.v[:3].mean())
        self.vend = float(self.v[-20:].mean())
        self.late = self.s > self.tb + 60.0

    def soc(self, dv):
        s_cl = np.clip(self.s, self.ta, self.tb)
        if not self.mid_start:
            soc0 = ocv_inv(self.v0 - dv)
            return soc0 - self.I * (s_cl - self.ta) / (3600.0 * self.cap)
        soc_end = ocv_inv(self.vend - dv)
        return soc_end + self.I * (self.tb - s_cl) / (3600.0 * self.cap)

    def model(self, p, n_rc):
        R0, R1, t1, dv = p[0], p[1], p[2], p[3]
        k = 4
        if n_rc == 2:
            R2, t2 = p[4], p[5]
            k = 6
        v1a = v2a = 0.0
        if self.mid_start:
            v1a = p[k]
            v2a = p[k + 1] if n_rc == 2 else 0.0
        vt = ocv(self.soc(dv)) + dv - R0 * self.Ion - branch(self.s, self.ta, self.tb, R1, t1, self.I, v1a)
        if n_rc == 2:
            vt = vt - branch(self.s, self.ta, self.tb, R2, t2, self.I, v2a)
        return vt

    def residual(self, p, n_rc):
        return self.v - self.model(p, n_rc)


def fit_case(c, n_rc):
    """Multi-start least squares. Returns (params, rmse, J) or None."""
    lo = [2e-4, 1e-4, 3.0, -0.06]
    hi = [2e-2, 2e-2, 100.0, 0.06]
    if n_rc == 2:
        lo += [1e-4, 100.0]
        hi += [3e-2, 3000.0]
    if c.mid_start:
        lo += [0.0] * n_rc
        hi += [0.1] * n_rc
    starts = [(8, 200), (20, 500), (50, 1000), (12, 900)] if n_rc == 2 else [(8,), (20,), (50,)]
    best = None
    for st in starts:
        p0 = [3e-3, 1.5e-3, st[0], 0.0]
        if n_rc == 2:
            p0 += [1.5e-3, st[1]]
        if c.mid_start:
            p0 += [0.002] * n_rc
        try:
            r = least_squares(c.residual, p0, args=(n_rc,), bounds=(lo, hi),
                              x_scale=[1e-3, 1e-3, 10.0, 0.01] + ([1e-3, 300.0] if n_rc == 2 else [])
                              + ([0.01] * n_rc if c.mid_start else []),
                              max_nfev=400)
        except Exception:
            continue
        rm = float(np.sqrt(np.mean(r.fun ** 2)))
        if best is None or rm < best[1]:
            best = (r.x, rm, r.jac, r.fun)
    return best


def std_errors(jac, fun):
    try:
        dof = max(len(fun) - jac.shape[1], 1)
        cov = np.linalg.inv(jac.T @ jac) * (fun @ fun) / dof
        return np.sqrt(np.diag(cov))
    except np.linalg.LinAlgError:
        return np.full(jac.shape[1], np.nan)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--data", default="hppc_prepared")
    ap.add_argument("--out", default="rc_fit")
    ap.add_argument("--parallel", type=int, default=3, help="cells in parallel per channel")
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)

    rows = []
    files = sorted(glob.glob(os.path.join(a.data, "IC*", "Channel*", "*.csv")))
    if not files:
        sys.exit("no CSV files found under " + a.data)
    for f in files:
        c = Case(f, a.parallel)
        if not c.has_pulse:
            continue
        m = re.search(r"(TEST_1|TEST\d)", c.name)
        test = m.group(1) if m else c.name
        ic = int(re.search(r"_IC(\d)_", c.name).group(1))
        ch = int(re.search(r"_ch(\d+)", c.name).group(1))
        f2 = fit_case(c, 2)
        f1 = fit_case(c, 1)
        if f2 is None or f1 is None:
            print("fit failed:", c.name)
            continue
        p, rm2, jac, fun = f2
        se = std_errors(jac, fun)
        soc_pulse = c.soc(p[3])[(c.s >= c.ta) & (c.s <= c.tb)]
        rows.append(dict(
            test=test, ic=ic, ch=ch, R0=p[0], R1=p[1], tau1=p[2], R2=p[4], tau2=p[5], dV=p[3],
            soc_start=float(soc_pulse[0]), soc_mid=float(soc_pulse.mean()), soc_end=float(soc_pulse[-1]),
            rmse2_mV=rm2 * 1e3, rmse1_mV=f1[1] * 1e3,
            rmse2_pulse_mV=1e3 * float(np.sqrt(np.mean(fun[(c.s >= c.ta) & (c.s <= c.tb)] ** 2))),
            rmse2_relax_mV=1e3 * float(np.sqrt(np.mean(fun[c.late] ** 2))) if c.late.any() else np.nan,
            se_tau1_pct=100 * se[2] / p[2], se_tau2_pct=100 * se[5] / p[5],
            at_bound=int(np.any(np.isclose(p[:6], [2e-4, 1e-4, 3.0, -0.06, 1e-4, 100.0], rtol=1e-3) |
                                np.isclose(p[:6], [2e-2, 2e-2, 100.0, 0.06, 3e-2, 3000.0], rtol=1e-3)))))
        print(f"IC{ic} ch{ch:02d} {test:7s} R0 {p[0]*1e3:5.2f} R1 {p[1]*1e3:5.2f} tau1 {p[2]:6.1f} "
              f"R2 {p[4]*1e3:5.2f} tau2 {p[5]:7.1f} | rmse 2RC {rm2*1e3:5.2f} mV, 1RC {f1[1]*1e3:5.2f} mV")
    df = pd.DataFrame(rows)
    df.to_csv(os.path.join(a.out, "rc_fit_all.csv"), index=False)

    # ---- summary over channels, per test, per-cell values ----------------
    g = df.groupby("test")
    summ = g.agg(n=("R0", "count"), soc_mid=("soc_mid", "median"),
                 R0=("R0", "median"), R1=("R1", "median"), tau1=("tau1", "median"),
                 R2=("R2", "median"), tau2=("tau2", "median"),
                 rmse2_mV=("rmse2_mV", "median"), rmse1_mV=("rmse1_mV", "median"),
                 R0_iqr=("R0", lambda x: x.quantile(.75) - x.quantile(.25)),
                 tau1_iqr=("tau1", lambda x: x.quantile(.75) - x.quantile(.25)),
                 tau2_iqr=("tau2", lambda x: x.quantile(.75) - x.quantile(.25)),
                 n_bound=("at_bound", "sum")).sort_values("soc_mid")
    for k in ("R0", "R1", "R2", "R0_iqr"):
        summ[k + "_cell"] = summ[k] * a.parallel
    summ.to_csv(os.path.join(a.out, "rc_fit_summary.csv"))
    print("\nMedian over channels (group values, ohm -> mOhm):")
    show = summ[["n", "soc_mid", "R0", "R1", "tau1", "R2", "tau2", "rmse2_mV", "rmse1_mV", "n_bound"]].copy()
    for k in ("R0", "R1", "R2"):
        show[k] = show[k] * 1e3
    print(show.round(3).to_string())

    # ---- header for the C programs (per cell, SOC grid, clamped ends) ----
    t = summ.reset_index()
    soc = t["soc_mid"].values
    with open(os.path.join(a.out, "rc_params.h"), "w") as h:
        h.write("/* Generated by fit_rc_params.py: per-CELL 2RC parameters vs SOC (about 24-25 degC).\n"
                " * Linear interpolation, clamped outside the fitted SOC range. */\n")
        h.write("#define RC_N %d\n" % len(t))
        for name, col, scale in (("rc_soc", "soc_mid", 1.0), ("rc_r0", "R0", a.parallel),
                                 ("rc_r1", "R1", a.parallel), ("rc_r2", "R2", a.parallel),
                                 ("rc_tau1", "tau1", 1.0), ("rc_tau2", "tau2", 1.0)):
            h.write("static const float %s[RC_N] = { %s };\n" %
                    (name, ", ".join("%.6ff" % (v * scale) for v in t[col].values)))
    print("\nWrote", os.path.join(a.out, "rc_fit_all.csv"), ",", "rc_fit_summary.csv", ",", "rc_params.h")


if __name__ == "__main__":
    main()
