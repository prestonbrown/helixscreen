# SPDX-License-Identifier: GPL-3.0-or-later
"""scripts/runtime_cost.py: what a landing's growth, a leak and a ceiling do."""
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "scripts"))

import growth_gate as gg  # noqa: E402
import runtime_cost as rc  # noqa: E402

LIMITS = {"ceiling/tour/heap_kb": 30000, "ceiling/tour/ui_work": 2000,
          "ceiling/tour_again/kept_kb": 64, "ceiling/margin_percent": 10,
          "growth/heap_kb/percent": 2, "growth/heap_kb/least": 256,
          "growth/ui_work/percent": 8, "growth/ui_work/least": 25}
MAIN = {"tour/heap_kb": 20000, "tour/ui_work": 1000, "tour_again/kept_kb": 2}


@pytest.mark.parametrize("now, reasons, failed, said", [
    ({"tour/heap_kb": 20380, "tour/ui_work": 1079}, {}, False, "+1.9%"),
    ({"tour/heap_kb": 20500}, {}, True, "memory in use grew by 500 KB (+2.5%)"),
    ({"tour/heap_kb": 20500}, {"Speed": ["+900 KB, x"], "Memory": ["+900 allocations, x"]}, True, "Memory: +550 KB, <why"),
    ({"tour/heap_kb": 20500}, {"Memory": ["+550 KB, a cache"]}, False, "Allowed: +550 KB, a cache"),
    ({"tour/ui_work": 1090}, {"Speed": ["+40 M instructions, x"]}, True, "Speed: +55 M instructions, <why"),
    ({"tour/heap_kb": 30001}, {"Memory": ["+90 MB, x"]}, True, "is over its ceiling: 30,001 KB"),
    ({"tour_again/kept_kb": 2048}, {"Memory": ["+90 MB, x"]}, True, "memory never given back"),
], ids=["quiet", "memory", "wrong key", "reason", "speed", "ceiling", "leak"])
def test_a_landing(monkeypatch, capsys, now, reasons, failed, said):
    monkeypatch.setattr(gg, "limits", lambda path, parse: LIMITS)
    monkeypatch.setattr(gg, "branch_point", lambda: "")
    limits = gg.Judge(rc.LIMITS, ("Memory", "Speed"))
    limits.reasons |= reasons
    rc.judge(limits, "0123456789", MAIN | now, MAIN)
    assert limits.failed == failed
    assert said in capsys.readouterr().out
