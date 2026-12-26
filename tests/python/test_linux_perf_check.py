# SPDX-License-Identifier: GPL-3.0-or-later
"""scripts/linux_perf_check.py: the baseline verdict, callgrind parsing, settings."""
import json
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "scripts"))

import linux_perf_check as lpc  # noqa: E402

BASELINE = {
    "mode": "warn",
    "instructions": {"tolerance_pct": 10,
                     "scenarios": {"print-status": {"callgrind": 100_000_000}}},
}


def scenario_result(median, counter="callgrind"):
    return {"counter": counter, "median": median, "spread_pct": 0.0, "samples": []}


def by_name(findings):
    return {f["name"]: f for f in findings}


def test_instructions_within_tolerance_pass_and_beyond_it_are_over():
    ok = by_name(lpc.compare({"scenarios": {"print-status": scenario_result(110_000_000)}},
                             BASELINE))["print-status"]
    assert ok["status"] == "ok" and ok["delta_pct"] == 10.0
    over = by_name(lpc.compare({"scenarios": {"print-status": scenario_result(110_100_000)}},
                               BASELINE))["print-status"]
    assert over["status"] == "over"


def test_callgrind_totals_are_filed_per_thread(tmp_path):
    for tid, ir in ((1, 300), (2, 40)):
        (tmp_path / f"cg.out.1.{tid:02d}").write_text("")  # unrelated name, ignored below
        (tmp_path / f"cg.out.1-{tid:02d}").write_text(
            f"version: 1\ncreator: callgrind\nevents: Ir\nfn=main\n0 5\nsummary: {ir}\ntotals: {ir}\n")
    files = [str(p) for p in tmp_path.glob("cg.out.1-*")]
    assert lpc.callgrind_thread_totals(files) == {1: 300, 2: 40}


def run_cli(tmp_path, monkeypatch, mode):
    """A scenario measured at twice its baseline."""
    monkeypatch.setattr(lpc, "measure", lambda *a: scenario_result(200_000_000, "perf"))
    bp = tmp_path / "baseline.json"
    bp.write_text(json.dumps({"mode": mode, "instructions": {
        "scenarios": {"print-status": {"perf": 100_000_000}}}}))
    out = tmp_path / "out.json"
    md = tmp_path / "summary.md"
    rc = lpc.main(["--binary", "x", "--root", str(tmp_path), "--scenario", "print-status",
                   "--counter", "perf", "--baseline", str(bp), "--out", str(out),
                   "--markdown", str(md)])
    return rc, json.loads(out.read_text()), md.read_text()


def test_warn_mode_reports_an_overrun_and_exits_zero(tmp_path, monkeypatch, capsys):
    rc, data, md = run_cli(tmp_path, monkeypatch, "warn")
    assert rc == 0
    assert data["findings"][0]["status"] == "over"
    assert "::warning::" in capsys.readouterr().out
    assert "| over |" in md


def test_enforce_mode_fails_on_an_overrun(tmp_path, monkeypatch, capsys):
    rc, _, _ = run_cli(tmp_path, monkeypatch, "enforce")
    assert rc == 1
    assert "::error::" in capsys.readouterr().out


def test_the_committed_baseline_parses_and_names_known_scenarios():
    data = json.loads(lpc.DEFAULT_BASELINE.read_text())
    assert data["mode"] in ("warn", "enforce")
    assert set(data["instructions"]["scenarios"]) <= set(lpc.SCENARIOS)


