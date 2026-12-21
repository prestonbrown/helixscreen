#!/usr/bin/env python3
# Pressure advance from a nozzle force log.
#
# Input: <dir>/<name>_{pressure,extruder,marks}.csv (or .csv.gz), as
# helix_pa_gauge writes them. Marks: 'dry' (the nozzle at rest), then per
# tested PA value 'k<K>' ... 'end<K>'.
#
# Each flow step is a line reversal: the toolhead stops, then the next line
# runs at the other flow rate. Klipper's PA retracts on the stop and advances
# on the restart, so for each tested value the force just after a fast->slow
# (down) step is compared with that same slow line's settled level later on.
# Force still above it means pressure left over (too little PA), force below
# it means PA took out too much. The result is the PA value where that excess
# crosses zero.
#
# Only down steps set the result. After every step the force also creeps for
# most of a second whatever PA is set (the melt catching up with the new flow,
# larger the further the fast flow is past what the hotend melts), and that
# creep is two to three times larger after a speed-up. Read as advance error,
# it pulls a speed-up estimate well above the K a printed pattern shows. Up
# steps, scored against the level right after their own transient, are kept
# as a cross-check only.
#
# Runs in a subprocess of Klipper (pure stdlib, Python 3.7+), so a long fit
# never stalls the reactor. Method after CNC Kitchen's PATuner and
# grant0013/K2-OpenKlipper (GPLv3).
#
# This file may be distributed under the terms of the GNU GPLv3 license.
import bisect
import csv
import gzip
import json
import os
import statistics
import sys

PRE_WIN = 0.25  # seconds of steady flow before a step
# Scored window after a step. The first 10 ms still hold the falling edge of
# the step itself; by 60 ms the PA transient is over.
EARLY = (0.01, 0.06)
# A slow line's settled level, before its own end at the next reversal.
DOWN_REF = (0.15, 0.30)
# A fast line's level right after its transient, before the creep moves on.
UP_REF = (0.08, 0.14)
MIN_STEPS = 8
MIN_DOWN_PER_K = 3  # clean slow-down steps at every tested value
MIN_SNR = 8.0
MIN_STEP = 20000  # counts between the slow and fast levels
MAX_K_SD = 0.004  # uncertainty of the crossing
# Speed-up steps keep some creep even against their own early level and read
# about 0.02 higher on clean runs; outside this band of up - down the two
# edges no longer describe the same nozzle.
UP_GAP = (-0.01, 0.03)
MAX_RISE = 0.1  # fraction of the flow step a down excess may rise between values
# Decode glitches read as zero or several million counts off; a real flow
# step is a few hundred thousand at most, and its edge must survive.
OUTLIER = 400000
MEDIAN_N = 31


def _rows(path):
    opener = gzip.open if path.endswith(".gz") else open
    with opener(path, "rt") as f:
        return list(csv.reader(f))[1:]


def _find(directory, name, part):
    base = os.path.join(directory, "%s_%s.csv" % (name, part))
    return base if os.path.exists(base) else base + ".gz"


def load(directory, name):
    pressure = sorted((float(t), float(v)) for t, v in _rows(_find(directory, name, "pressure")))
    moves = sorted(tuple(float(x) for x in r) for r in _rows(_find(directory, name, "extruder")))
    marks = [(float(t), label) for t, label in _rows(_find(directory, name, "marks"))]
    return pressure, moves, marks


def clean(samples):
    """Samples further than OUTLIER from the running median of their
    neighbours dropped."""
    vals = [v for _, v in samples]
    n = len(vals)
    if n < MEDIAN_N:
        return list(samples)
    half = MEDIAN_N // 2
    window = sorted(vals[:MEDIAN_N])
    kept = []
    for i, (t, v) in enumerate(samples):
        lo, hi = i - half, i + half
        if lo > 0 and hi < n:
            window.pop(bisect.bisect_left(window, vals[lo - 1]))
            bisect.insort(window, vals[hi])
        if abs(v - window[len(window) // 2]) <= OUTLIER:
            kept.append((t, v))
    return kept


def segments(moves):
    """One (start, end, peak rate) per extrusion run: trapq pieces joined
    while the flow never drops to zero between them."""
    out = []
    cur = None
    for pt, mt, sv, ac, _ in moves:
        peak = max(sv, sv + ac * mt)
        if cur is not None and sv > 1e-6 and abs(pt - cur[1]) < 1e-4:
            cur[1] = pt + mt
            cur[2] = max(cur[2], peak)
            continue
        if cur is not None:
            out.append(tuple(cur))
        cur = [pt, pt + mt, peak]
    if cur is not None:
        out.append(tuple(cur))
    return out


def _window(samples, times, t0, t1):
    return [v for _, v in samples[bisect.bisect_left(times, t0):bisect.bisect_left(times, t1)]]


def _crossing(table, key):
    """K where a falling per-value score crosses zero, interpolated between
    the two tested values that straddle it, with its standard deviation.
    A score that climbs back to zero or above after crossing is noise on a
    curve that does not fall with PA, and gives no crossing."""
    for i, (r0, r1) in enumerate(zip(table, table[1:])):
        m0, m1 = r0[key], r1[key]
        if m0 is not None and m1 is not None and m0 >= 0 > m1:
            if any(r[key] is not None and r[key] >= 0 for r in table[i + 2:]):
                return None, None
            slope = (m0 - m1) / (r1["k"] - r0["k"])
            return r0["k"] + m0 / slope, max(r0[key + "_se"], r1[key + "_se"]) / slope
    return None, None


def _mean_se(values):
    """Mean and its standard error, both None without enough values."""
    if len(values) < 2:
        return None, None
    return statistics.mean(values), statistics.stdev(values) / len(values) ** 0.5


def _round(x):
    return round(x, 4) if x is not None else None


def _no_result(problem, **extra):
    out = {"fitted": None, "reliable": False, "problems": [problem], "table": []}
    out.update(extra)
    return out


def analyse(pressure, moves, marks):
    raw_count = len(pressure)
    samples = clean(pressure)
    glitches = raw_count - len(samples)
    times = [t for t, _ in samples]
    segs = [s for s in segments(moves) if s[2] > 0.05]
    mark_t = {label: t for t, label in marks}
    ks = sorted(float(label[1:]) for label in mark_t if label.startswith("k"))
    if len(segs) < 2 or len(ks) < 2 or "dry" not in mark_t:
        return _no_result("no flow steps in the log", glitches=glitches)

    rates = sorted(s[2] for s in segs)
    slow = statistics.median(rates[:len(rates) // 2])
    fast = statistics.median(rates[len(rates) // 2:])
    mid = (slow + fast) / 2.
    steps = []
    for prev, cur in zip(segs, segs[1:]):
        if prev[2] < mid <= cur[2]:
            steps.append((cur[0], "up"))
        elif prev[2] >= mid > cur[2]:
            steps.append((cur[0], "down"))
    if len(steps) < MIN_STEPS:
        return _no_result("only %d flow steps" % len(steps), glitches=glitches)

    rest = _window(samples, times, mark_t["dry"] - 0.9, mark_t["dry"])
    if len(rest) < 50:
        return _no_result("no resting samples before the run", glitches=glitches)
    p_rest = statistics.median(rest)
    # Noise from steady flow just before each step, around that window's own
    # median: the rest window can still hold the decay of a priming purge.
    pre_slow, pre_fast, resid = [], [], []
    for t, kind in steps:
        w = _window(samples, times, t - PRE_WIN, t)
        if len(w) < 10:
            continue
        (pre_slow if kind == "up" else pre_fast).extend(w)
        m = statistics.median(w)
        resid.extend(v - m for v in w)
    if not pre_slow or not pre_fast:
        return _no_result("no steady flow before the steps", glitches=glitches)
    p_slow, p_fast = statistics.median(pre_slow), statistics.median(pre_fast)
    noise = statistics.pstdev(resid)
    # Signed, so a load cell that reads force with the opposite sign scores
    # the same as an upright one.
    step_signed = p_fast - p_slow
    step_counts = abs(step_signed)
    if step_counts < MIN_STEP:
        return _no_result("flow step %.0f counts < %d" % (step_counts, MIN_STEP),
                          glitches=glitches)
    snr = step_counts / noise if noise else float("inf")

    table = []
    for k in ks:
        t0, t1 = mark_t["k%g" % k], mark_t.get("end%g" % k, float("inf"))
        excess = {"up": [], "down": []}
        for ts, kind in steps:
            if not (t0 <= ts < t1):
                continue
            ref_win = DOWN_REF if kind == "down" else UP_REF
            early = _window(samples, times, ts + EARLY[0], ts + EARLY[1])
            ref = _window(samples, times, ts + ref_win[0], ts + ref_win[1])
            if len(early) < 10 or len(ref) < 10:
                continue
            # Both scores are positive when the step is under-advanced.
            e = (statistics.mean(early) - statistics.median(ref)) / step_signed
            excess[kind].append(e if kind == "down" else -e)
        down, down_se = _mean_se(excess["down"])
        up, up_se = _mean_se(excess["up"])
        table.append({"k": k, "down": _round(down), "down_se": _round(down_se),
                      "up": _round(up), "up_se": _round(up_se),
                      "n_down": len(excess["down"]), "n_up": len(excess["up"])})

    fitted, k_sd = _crossing(table, "down")
    up_k, _ = _crossing(table, "up")
    problems = []
    if snr < MIN_SNR:
        problems.append("signal/noise %.1f < %.0f" % (snr, MIN_SNR))
    few = [r["k"] for r in table if r["n_down"] < MIN_DOWN_PER_K]
    if few:
        problems.append("fewer than %d clean slow-down steps at K %s"
                        % (MIN_DOWN_PER_K, ", ".join("%g" % k for k in few)))
    scored = [r["down"] for r in table if r["down"] is not None]
    if any(d1 > d0 + MAX_RISE for d0, d1 in zip(scored, scored[1:])):
        problems.append("slow-down response does not fall with PA")
    if fitted is None:
        problems.append("result outside the tested range")
    else:
        if not k_sd <= MAX_K_SD:
            problems.append("result uncertain by %.3f > %.3f" % (k_sd, MAX_K_SD))
        if up_k is None:
            problems.append("speed-up steps give no crossing to check against")
        elif not UP_GAP[0] <= up_k - fitted <= UP_GAP[1]:
            problems.append("speed-up steps disagree: K %.3f against %.3f" % (up_k, fitted))
    return {"fitted": _round(fitted),
            "reliable": not problems, "problems": problems,
            "k_sd": _round(k_sd), "speed_up_k": _round(up_k),
            "snr": round(snr, 1),
            "levels": {"rest": round(p_rest), "slow": round(p_slow),
                       "fast": round(p_fast), "noise_sd": round(noise, 1)},
            "flow_mm_s": {"slow": round(slow, 3), "fast": round(fast, 3)},
            "steps": len(steps), "samples": len(samples), "glitches": glitches,
            "table": table}


if __name__ == "__main__":
    print(json.dumps(analyse(*load(sys.argv[1], sys.argv[2]))))
