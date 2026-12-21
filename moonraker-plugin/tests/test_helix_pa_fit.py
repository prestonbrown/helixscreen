# SPDX-License-Identifier: GPL-3.0-or-later
"""
Pressure advance from a nozzle force log (klippy/helix_pa_fit.py), against runs
captured on a Creality K2 Plus: the X wiggle over the purge chute, slow/fast
flow steps at each tested PA value.

run2: stock firmware, PLA at 220 C, extrusion without X moves.
pla220_06_run3/run4: Jacobean's firmware, red Creality PLA at 220 C, 0.6 mm
nozzle. An Orca PA pattern printed with that filament (100 mm/s, K 0 to 0.1 in
0.005 steps) reads best at K 0.025 to 0.030. The pressure logs keep only the
windows the fit reads (the rest before 'dry', and each flow step).

Run with: pytest tests/test_helix_pa_fit.py -v
"""

import random
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).parent.parent / "klippy"))

import helix_pa_fit as fit

FIXTURES = str(Path(__file__).parent / "fixtures" / "pa_gauge")
PRINTED_RUNS = ["pla220_06_run3", "pla220_06_run4"]


def _run(name):
    return fit.load(FIXTURES, name)


def _steps(moves, kind):
    """Start times of the run's slow->fast ('up') or fast->slow ('down') steps."""
    segs = [s for s in fit.segments(moves) if s[2] > 0.05]
    mid = (min(s[2] for s in segs) + max(s[2] for s in segs)) / 2
    return [cur[0] for prev, cur in zip(segs, segs[1:])
            if (cur[2] > mid) != (prev[2] > mid) and (cur[2] > mid) == (kind == "up")]


@pytest.mark.parametrize("name", PRINTED_RUNS)
def test_result_matches_the_printed_pattern(name):
    result = fit.analyse(*_run(name))
    assert result["reliable"], result["problems"]
    assert 0.025 <= result["fitted"] <= 0.030


def test_result_below_the_tested_values_is_refused():
    # The same run with only K 0.03 and up scored: slow-down steps are
    # over-advanced at every value left, so the answer lies below the range.
    pressure, moves, marks = _run("pla220_06_run4")
    first = min(t for t, label in marks if label == "k0.03")
    kept = [(t, label) for t, label in marks if label == "dry" or t >= first]
    result = fit.analyse(pressure, moves, kept)
    assert not result["reliable"]
    assert result["fitted"] is None


def _shift_after(pressure, starts, delay, span=0.3):
    """Force read `delay` seconds late for `span` seconds after each start."""
    times = [t for t, _ in pressure]
    out = list(pressure)
    for ts in starts:
        for i in range(fit.bisect.bisect_left(times, ts), fit.bisect.bisect_left(times, ts + span)):
            out[i] = (times[i], pressure[fit.bisect.bisect_left(times, times[i] - delay)][1])
    return out


@pytest.mark.parametrize("name", PRINTED_RUNS)
def test_lagging_speed_up_response_is_refused(name):
    # Filament slipping in the extruder on a speed-up makes those steps lag
    # while slow-down steps still read cleanly. Speed-up steps then cross far
    # above the slow-down result (run3) or not at all (run4), and a result
    # from half the evidence is not shown as reliable.
    pressure, moves, marks = _run(name)
    result = fit.analyse(_shift_after(pressure, _steps(moves, "up"), 0.03), moves, marks)
    assert not result["reliable"]
    assert 0.025 <= result["fitted"] <= 0.030


def test_too_few_clean_slow_down_steps_are_refused():
    # A log that lost the force after most slow-down steps at one value.
    pressure, moves, marks = _run("pla220_06_run4")
    t0 = min(t for t, label in marks if label == "k0.05")
    t1 = min(t for t, label in marks if label == "end0.05")
    lost = [ts for ts in _steps(moves, "down") if t0 <= ts < t1][2:]
    kept = [(t, v) for t, v in pressure
            if not any(ts - 0.01 <= t < ts + 0.32 for ts in lost)]
    result = fit.analyse(kept, moves, marks)
    assert not result["reliable"]


def test_force_clock_jitter_is_refused():
    # Force samples whose clock wanders up to 25 ms against the motion: each
    # step's response lands somewhere else, so the crossing is too uncertain
    # to show, even though the average stays near the right value.
    pressure, moves, marks = _run("pla220_06_run4")
    rng = random.Random(1934)
    times = [t for t, _ in pressure]
    jittered = list(pressure)
    for ts in _steps(moves, "down") + _steps(moves, "up"):
        d = rng.uniform(-0.025, 0.025)
        for i in range(fit.bisect.bisect_left(times, ts - 0.3),
                       fit.bisect.bisect_left(times, ts + 0.35)):
            jittered[i] = (times[i] + d, pressure[i][1])
    result = fit.analyse(sorted(jittered), moves, marks)
    assert not result["reliable"]


def test_response_that_does_not_fall_with_pa_is_refused():
    # The blocks for K 0.05 and 0.07 swapped, as when the applied PA does not
    # follow the marks: the slow-down response rises between them.
    pressure, moves, marks = _run("pla220_06_run4")
    swap = {"k0.05": "k0.07", "k0.07": "k0.05", "end0.05": "end0.07", "end0.07": "end0.05"}
    result = fit.analyse(pressure, moves, [(t, swap.get(label, label)) for t, label in marks])
    assert not result["reliable"]


def test_extrude_only_run_is_rejected():
    # Klipper applies PA only to moves with X/Y, so this run's balance does
    # not move with PA: no crossing, no result.
    result = fit.analyse(*_run("run2"))
    assert not result["reliable"]
    assert result["fitted"] is None


def test_decode_glitches_do_not_move_the_result():
    pressure, moves, marks = _run("pla220_06_run4")
    clean_k = fit.analyse(pressure, moves, marks)["fitted"]
    glitched = list(pressure)
    injected = range(500, len(glitched), 997)
    for i in injected:
        t, _ = glitched[i]
        glitched[i] = (t, 0.0 if i % 2 else -6.5e6)
    result = fit.analyse(glitched, moves, marks)
    assert result["reliable"], result["problems"]
    assert result["glitches"] >= len(injected)
    assert result["fitted"] == pytest.approx(clean_k, abs=0.002)


def test_clean_keeps_a_brief_pressure_overshoot():
    # Too much PA shows as a short overshoot after a flow step, shorter than
    # half the median window and far from the running median. It is the
    # evidence the fit scores, so it must survive.
    samples = [(i * 0.001, -1.02e6) for i in range(200)]
    for i in range(100, 108):
        samples[i] = (i * 0.001, -1.02e6 + 100000)
    assert len(fit.clean(samples)) == len(samples)


def test_clean_drops_zeros_and_wild_values():
    samples = [(i * 0.001, -1.10e6) for i in range(200)]
    samples[50] = (0.05, 0.0)
    samples[120] = (0.12, -6.5e6)
    kept = fit.clean(samples)
    assert len(kept) == 198
    assert all(v == -1.10e6 for _, v in kept)


def test_a_log_without_flow_steps_reports_instead_of_raising():
    pressure, _, marks = _run("pla220_06_run4")
    result = fit.analyse(pressure, [], marks)
    assert not result["reliable"]
    assert result["fitted"] is None
    assert result["problems"]


def _table(scores):
    return [{"k": 0.01 * i, "down": m, "down_se": 0.01} for i, m in enumerate(scores)]


def test_a_noisy_early_dip_gives_no_crossing():
    # The score dips below zero at K 0.01, climbs back, and only crosses for
    # good at K 0.04: the first crossing is noise, so there is no answer.
    assert fit._crossing(_table([0.2, -0.05, 0.1, 0.05, -0.1, -0.3]), "down") == (None, None)


def test_a_clean_crossing_is_interpolated():
    k, _ = fit._crossing(_table([0.3, 0.1, -0.1, -0.3]), "down")
    assert k == pytest.approx(0.015)


def test_an_inverted_load_cell_gives_the_same_k():
    pressure, moves, marks = _run("pla220_06_run4")
    upright = fit.analyse(pressure, moves, marks)
    # Reflect about a constant well above the data so every sample stays positive.
    flipped = fit.analyse([(t, 1_000_000 - v) for t, v in pressure], moves, marks)
    assert upright["reliable"], upright["problems"]
    assert flipped["fitted"] == upright["fitted"]
    assert flipped["reliable"], flipped["problems"]


def test_a_flat_force_signal_is_refused_without_dividing_by_zero():
    pressure, moves, marks = _run("pla220_06_run4")
    result = fit.analyse([(t, 500000) for t, _ in pressure], moves, marks)
    assert result["fitted"] is None and not result["reliable"]
    assert "flow step" in result["problems"][0]
