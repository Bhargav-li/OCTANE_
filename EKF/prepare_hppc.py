#!/usr/bin/env python3
"""
prepare_hppc.py -- raw BMS UART workbooks  ->  one CSV per IC / channel / test

    python prepare_hppc.py --raw <folder with the .xlsx logs> --out hppc_prepared

Output:  <out>/IC1/Channel01/<test>_IC1_ch01.csv  ...  (2 ICs x 10 channels)
Columns: Time, Voltage_Code, Current_A, Temperature_C, Current_measured_A
         (ekf_tune / ekf_run read the first four; the fifth is for reference)

What it does
  * keeps the WHOLE log (pulse + the long relaxation afterwards), not just 6 min
  * the raw CURRENT rows are a very noisy Hall-sensor signal (about +/-3.7 A noise,
    skewed, rest offset near -2.7 A, dead in SEGMENT_1_HPPC_TEST_1), so they are NOT
    used as the model input. The pulse edges come from the voltage steps: first a
    median over the 20 cells (they see the same current), then refined PER CELL
    within +/-15 s, because the logger timestamps each cell with up to ~5 s of
    jitter. Current_A is a clean step: PULSE_CURRENT inside the pulse, 0 outside
  * the measured current is only used as a cross-check (printed per file) and is
    saved in the last column
  * files that contain no pulse (rest / relaxation only) get Current_A = 0
  * Temperature_C = mean of that IC's temperature sensors (smoothed)
  * *_temp.xlsx copies and unreadable files are ignored

Needs: pandas, numpy, openpyxl
"""
import argparse
import glob
import os
import sys
import zipfile

import numpy as np
import pandas as pd


def load_raw(path):
    df = pd.read_excel(path, engine="openpyxl")
    df["t"] = pd.to_datetime(df["Timestamp"])
    df["s"] = (df["t"] - df["t"].iloc[0]).dt.total_seconds()
    return df


def pulse_from_voltage(df):
    """Pulse edges (s) from the voltage steps of all 20 cells, or None.

    start = first single-sample drop > 5 mV, end = first rise > 5 mV after it,
    both taken as the median over the cells (needs >= 10 cells to agree).
    If the first drops are small (< 15 mV) and early (< 10 s) the pulse was
    already running when the log started -> start = -1.
    """
    starts, ends, mags = [], [], []
    for ic in (1, 2):
        for ch in range(1, 11):
            c = df[(df["Type"] == "CELL") & (df["IC"] == ic) & (df["Channel"] == ch)]
            if len(c) < 30:
                continue
            s, v = c["s"].values, c["Voltage_Code"].values * 1e-4
            dv = np.diff(v)
            dr = np.where(dv < -0.005)[0]
            if len(dr) == 0 or (v[0] - v.min()) < 0.05:
                continue
            i0 = dr[0] + 1
            rs = np.where(dv[i0:] > 0.005)[0]
            starts.append(s[i0])
            mags.append(-dv[i0 - 1])
            ends.append(s[rs[0] + i0 + 1] if len(rs) else np.nan)
    if len(starts) < 10:
        return None
    t0 = float(np.median(starts))
    e = [x for x in ends if not np.isnan(x)]
    t1 = float(np.median(e)) if len(e) >= 10 else float(df["s"].max())
    if t0 < 10.0 and float(np.median(mags)) < 0.015:
        t0 = -1.0
    return t0, t1


def cell_edges(s, v, t0, t1, win=15.0):
    """Refine the pulse edges for ONE cell from its own voltage series.

    Looks for the first single-sample drop > 5 mV within +/-win s of the common
    start t0 and the first rise > 5 mV within +/-win s of the common end t1;
    falls back to the common value when nothing is found.
    """
    dv = np.diff(v)
    t = s[1:]
    a = t0
    if t0 >= 0:
        idx = np.where((dv < -0.005) & (t >= t0 - win) & (t <= t0 + win))[0]
        if len(idx):
            a = float(t[idx[0]])
    b = t1
    idx = np.where((dv > 0.005) & (t >= t1 - win) & (t <= t1 + win))[0]
    if len(idx):
        b = float(t[idx[0]])
    return a, b


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--raw", default=".", help="folder with the raw .xlsx logs")
    ap.add_argument("--out", default="hppc_prepared")
    ap.add_argument("--pulse-current", type=float, default=13.5,
                    help="discharge current of the pulse in A (default 13.5)")
    a = ap.parse_args()

    files = []
    for f in sorted(glob.glob(os.path.join(a.raw, "*.xlsx"))):
        base = os.path.basename(f)
        if base.lower().endswith("_temp.xlsx") or base.startswith("~$"):
            continue
        if not zipfile.is_zipfile(f):
            print("skip (not a valid xlsx):", base)
            continue
        files.append(f)
    if not files:
        sys.exit("no usable .xlsx files in " + a.raw)

    for f in files:
        name = os.path.splitext(os.path.basename(f))[0]
        df = load_raw(f)
        cur = df[df["Type"] == "CURRENT"]
        cs, ci = cur["s"].values, cur["Current_A"].values.astype(float)

        # ---- pulse edges (from the voltage; current is only a cross-check) --
        res = pulse_from_voltage(df)
        if res is None:
            t0 = t1 = None
            print(f"{name:34s} no pulse -> rest / relaxation file, Current_A = 0")
        else:
            t0, t1 = res
            note = ""
            if len(ci) > 60 and np.nanstd(ci) > 0.5:
                rest = ci[cs > t1 + 120]
                pl = ci[(cs > max(t0, 0) + 10) & (cs < t1 - 10)]
                if rest.size > 20 and pl.size > 20:
                    note = (f" | sensor check: plateau {pl.mean():.1f} A - rest {rest.mean():.1f} A"
                            f" = {pl.mean() - rest.mean():.1f} A")
            else:
                note = " | current sensor reads 0 (dead)"
            print(f"{name:34s} pulse {max(t0, 0):5.0f}..{t1:5.0f} s{' (already running at log start)' if t0 < 0 else ''}{note}")

        # ---- temperature: per-IC mean of the sensors ---------------------
        temp = {}
        for ic in (1, 2):
            tr = df[(df["Type"] == "TEMP") & (df["IC"] == ic)].sort_values("s")
            ts = tr["s"].values
            tv = tr["Temperature_C"].rolling(10, min_periods=1, center=True).mean().values
            temp[ic] = (ts, tv)

        # ---- one CSV per cell -------------------------------------------
        for ic in (1, 2):
            for ch in range(1, 11):
                c = df[(df["Type"] == "CELL") & (df["IC"] == ic) & (df["Channel"] == ch)]
                if c.empty:
                    continue
                s = c["s"].values
                if t0 is None:
                    i_clean = np.zeros_like(s)
                else:
                    ca, cb = cell_edges(s, c["Voltage_Code"].values * 1e-4, t0, t1)
                    i_clean = np.where((s >= ca) & (s < cb), a.pulse_current, 0.0)
                out = pd.DataFrame({
                    "Time": np.round(s, 3),
                    "Voltage_Code": c["Voltage_Code"].astype(int).values,
                    "Current_A": i_clean,
                    "Temperature_C": np.round(np.interp(s, *temp[ic]), 2),
                    "Current_measured_A": np.round(np.interp(s, cs, ci), 2) if len(cs) else 0.0,
                })
                d = os.path.join(a.out, f"IC{ic}", f"Channel{ch:02d}")
                os.makedirs(d, exist_ok=True)
                out.to_csv(os.path.join(d, f"{name}_IC{ic}_ch{ch:02d}.csv"), index=False)
    print("\nWrote CSVs under", a.out)


if __name__ == "__main__":
    main()
