# SPDX-License-Identifier: GPL-3.0-or-later
"""The screensaver load gate in scripts/screensaver-perf/: probe histogram to verdict."""

import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "scripts" / "screensaver-perf"))

import ctparse  # noqa: E402
import summarize  # noqa: E402

GOOD = ["# Histogram", "000100 000090", "000200 000009", "003000 000001",
        "# Histogram Overflows: 00000", "# Max Latencies: 03000"]
LATE = ["000050 000010", "# Histogram Overflows: 00002", "# Max Latencies: 25000"]


def test_the_probe_logs_give_percentiles_and_a_verdict(tmp_path, capsys):
    good, late = (ctparse.result_line(log, "armA", load, "GATE_RAW ct_exit=0 helix_cpu=4.2")
                  for log, load in ((GOOD, "off"), (LATE, "ui")))
    for line, said in (
            (good, "samples=100 p50_us=100 p99_us=200 p999_us=3000 max_us=3000 overflow_gt20ms=0"),
            (late, "samples=12 p50_us=50 p999_us=20000 max_us=25000 overflow_gt20ms=2")):
        assert set(said.split()) <= set(line.split()), line

    results = tmp_path / "armA.txt"
    results.write_text("".join(f"armA run=1 gate {line}\n" for line in (good, late)))
    assert summarize.main(["summarize", str(results)]) == 0
    verdicts = {row.split()[1]: row.split()[-1]
                for row in capsys.readouterr().out.splitlines() if row.startswith("armA ")}
    assert verdicts == {"off": "PASS", "ui": "FAIL"}
