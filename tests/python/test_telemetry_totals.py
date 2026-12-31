# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for scripts/telemetry-totals.py: what leaves the raw telemetry for good."""

import json
import subprocess
import sys
from pathlib import Path

SCRIPT = Path(__file__).resolve().parents[2] / "scripts" / "telemetry-totals.py"
TYPED = "Aunt Vera's printer"  # stands for anything a person typed


def device(n):
    return f"{n:064x}"


def session(n, model="Voron 2.4", **extra):
    return {"event": "session", "device_id": device(n), "timestamp": f"2026-02-03T10:00:{n:02d}Z",
            "app": {"platform": "pi", "version": "1.0.0", "locale": "de", "display": "800x480"},
            "printer": {"detected_model": model}, "features": ["probe"], **extra}


def event(kind, n, **fields):
    return {"event": kind, "device_id": device(n), **fields}


def run(tmp_path, events):
    day = tmp_path / "events" / "2026" / "02" / "03"
    day.mkdir(parents=True, exist_ok=True)
    (day / "1770000000000-aaaaaa.json").write_text(json.dumps(events))
    result = subprocess.run(
        [sys.executable, str(SCRIPT), "--data-dir", str(tmp_path / "events"),
         "--out", str(tmp_path / "out"), "--check"], capture_output=True, text=True)
    target = tmp_path / "out" / "2026-02.json"
    return result, target.read_text() if target.exists() else ""


def test_no_identity_or_typed_text_reaches_the_output(tmp_path):
    events = [session(n, model=TYPED) for n in range(6)]
    for n in range(6):
        events[n]["app"].update(locale=TYPED, display=TYPED, version=TYPED, platform=TYPED)
        events[n]["features"] = ["probe", TYPED]
        events += [
            event("hardware_profile", n, ams={"type": TYPED}, macros={"names": [TYPED]}),
            event("panel_usage", n, feature_actions={TYPED: 1}),
            event("print_outcome", n, outcome=TYPED, filament_type=TYPED),
            event("crash", n, signal_name=TYPED),
            event("update_failed", n, reason=TYPED),
        ]
    result, out = run(tmp_path, events)
    assert result.returncode == 0, result.stderr
    assert TYPED not in out and "Vera" not in out
    assert not any(device(n) in out for n in range(6))
    assert "2026-02-03" not in out
    assert json.loads(out)["devices_by_printer_model"] == {"other": 6}


def test_a_rare_value_cannot_be_read_or_subtracted_out(tmp_path):
    models = ["Voron 2.4"] * 8 + ["Voron Trident"] * 6 + ["Sovol SV08"] * 2
    events = [session(n, model=m) for n, m in enumerate(models)]
    events += [event("print_outcome", n, outcome="success", duration_sec=n) for n in range(8)]
    events += [event("print_outcome", 0, outcome="failure", duration_sec=99)]
    events += [event("crash", 1, signal_name="SIGSEGV", uptime_sec=i) for i in range(30)]
    result, out = run(tmp_path, events)
    assert result.returncode == 0, result.stderr
    totals = json.loads(out)
    # The two Sovols would be 16 - 8 - 6, so a shown value joins "other".
    assert totals["devices_by_printer_model"] == {"Voron 2.4": 8, "other": 8}
    # No print total is published, so one device's failure is simply left out.
    assert totals["print_events_by_outcome"] == {"success": {"events": 8, "devices": 8}}
    assert "print_events_by_outcome" in totals["suppressed"]
    assert totals["events_total"] == 55
    # Thirty crashes of one device are still one device.
    assert totals["crash_events"] is None
    assert totals["crash_events_by_signal"] == {}
    assert "Sovol" not in out and "SIGSEGV" not in out


def test_resends_and_damage_are_counted_and_a_final_month_is_kept(tmp_path):
    events = [session(n) for n in range(6)]
    day = tmp_path / "events" / "2026" / "02" / "03"
    day.mkdir(parents=True)
    (day / "1770000000001-bad.json").write_text('[{"event": "sess')
    (day / "1770000000002-resent.json").write_text(json.dumps(events))
    first, out = run(tmp_path, events)
    assert first.returncode == 0, first.stderr
    totals = json.loads(out)
    assert totals["source"]["damaged_files"] == 1
    assert totals["session_events"] == {"events": 6, "devices": 6}
    (tmp_path / "out" / "2026-02.json").unlink()
    assert run(tmp_path, events)[1] == out
    # A device's data is deleted: the month keeps its first totals.
    (day / "1770000000002-resent.json").unlink()
    later, kept = run(tmp_path, events[:5])
    assert later.returncode == 0 and kept == out, later.stderr
    assert "no longer all" in later.stderr


def test_an_empty_folder_is_an_error(tmp_path):
    (tmp_path / "events").mkdir()
    result = subprocess.run(
        [sys.executable, str(SCRIPT), "--data-dir", str(tmp_path / "events"),
         "--out", str(tmp_path / "out")], capture_output=True, text=True)
    assert result.returncode != 0 and "no events" in result.stderr
    assert not (tmp_path / "out").exists()
