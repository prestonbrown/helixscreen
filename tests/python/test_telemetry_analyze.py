#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for scripts/telemetry-analyze.py: event files in, reports out."""

import importlib
import json
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).parent.parent.parent / "scripts"))

telemetry_analyze = importlib.import_module("telemetry-analyze")
TelemetryAnalyzer = telemetry_analyze.TelemetryAnalyzer


def make_session_event(
    device_id="dev-001",
    timestamp="2026-02-09T10:00:00Z",
    version="1.2.0",
    platform="linux-aarch64",
    arch="aarch64",
    ram_mb=1024,
    printer_model="Voron 2.4",
    kinematics="corexy",
    features=None,
    display="800x480",
    locale="en",
    theme="dark",
    klipper_version="0.12.0",
):
    """Build a session event dict matching the schema the analyzer expects."""
    return {
        "schema_version": 2,
        "event": "session",
        "device_id": device_id,
        "timestamp": timestamp,
        "app": {
            "version": version,
            "platform": platform,
            "display": display,
            "locale": locale,
            "theme": theme,
        },
        "host": {
            "arch": arch,
            "os": "linux",
            "ram_total_mb": ram_mb,
        },
        "printer": {
            "detected_model": printer_model,
            "kinematics": kinematics,
            "klipper_version": klipper_version,
        },
        "features": features if features is not None else ["telemetry"],
    }


def make_print_event(
    device_id="dev-001",
    timestamp="2026-02-09T12:00:00Z",
    outcome="success",
    duration_sec=3600,
    filament_type="PLA",
    nozzle_temp=210,
    bed_temp=60,
    phases_completed=10,
):
    """Build a print_outcome event dict."""
    return {
        "schema_version": 2,
        "event": "print_outcome",
        "device_id": device_id,
        "timestamp": timestamp,
        "outcome": outcome,
        "duration_sec": duration_sec,
        "filament_type": filament_type,
        "nozzle_temp": nozzle_temp,
        "bed_temp": bed_temp,
        "phases_completed": phases_completed,
    }


def make_crash_event(
    device_id="dev-001",
    timestamp="2026-02-09T14:00:00Z",
    signal=11,
    signal_name="SIGSEGV",
    app_version="1.2.0",
    uptime_sec=7200,
):
    """Build a crash event dict."""
    return {
        "schema_version": 2,
        "event": "crash",
        "device_id": device_id,
        "timestamp": timestamp,
        "signal": signal,
        "signal_name": signal_name,
        "app_version": app_version,
        "uptime_sec": uptime_sec,
    }


def write_event_file(tmp_path, events, year="2026", month="02", day="09", name="batch"):
    """Write a batch of events as a JSON file in the R2 directory structure."""
    event_dir = tmp_path / year / month / day
    event_dir.mkdir(parents=True, exist_ok=True)
    fpath = event_dir / f"{name}.json"
    fpath.write_text(json.dumps(events))
    return fpath


def _report(monkeypatch, capsys, data, *flags):
    monkeypatch.setattr(sys, "argv", ["x", "--data-dir", str(data), *flags])
    telemetry_analyze.main()
    return capsys.readouterr().out


def test_a_folder_of_events_gives_the_right_reports(tmp_path, monkeypatch, capsys):
    data = tmp_path / "events"
    then = "2026-02-08T10:00:00Z"
    write_event_file(data, [make_session_event(device_id="old", timestamp=then),
                            make_print_event(device_id="old", outcome="failed", timestamp=then)],
                     day="08")
    write_event_file(data, [
        make_session_event(device_id="d1"), make_session_event(device_id="d2"),
        make_session_event(device_id="d3", version="1.3.0"),
        make_print_event(device_id="d1"), make_print_event(device_id="d2"),
        make_print_event(device_id="d3"), make_print_event(device_id="d1", outcome="failed"),
        make_crash_event(device_id="d1"),
        make_crash_event(device_id="d3", app_version="1.3.0"),
    ])
    write_event_file(data, make_crash_event(device_id="d3", app_version="1.3.0"), name="single")
    (data / "2026" / "02" / "09" / "broken.json").write_text("{not json")

    since = ["--since", "2026-02-09"]
    metrics = json.loads(_report(monkeypatch, capsys, data, *since, "--json"))
    assert metrics["adoption"]["total_unique_devices"] == 3
    assert metrics["print_reliability"]["outcome_rates"] == {"success": 75.0, "failed": 25.0}
    assert metrics["crash_analysis"]["crash_rate_per_version"] == {"1.2.0": 0.5, "1.3.0": 2.0}

    page = tmp_path / "report.html"
    text = _report(monkeypatch, capsys, data, *since, "--html", str(page))
    said = ["Total unique devices: 3", "success: 75.0% (3)", "Total crashes: 3",
            "Crash rate: 100.00%"]
    for line in said:
        assert line in text
    summary, payload = page.read_text().split('<div id="tab-json"', 1)
    assert all(line in summary for line in said)
    assert '"total_unique_devices": 3' in payload and '"success": 75.0' in payload

    assert "Total unique devices: 4" in _report(monkeypatch, capsys, data)

    empty = TelemetryAnalyzer()
    empty.load_events(str(tmp_path / "nothing"))
    assert "HELIXSCREEN TELEMETRY REPORT" in empty.format_terminal(empty.compute_all())


def make_panel_usage_event(device_id, **fields):
    event = {
        "schema_version": 3,
        "event": "panel_usage",
        "device_id": device_id,
        "boot_id": "boot-" + device_id,
        "timestamp": "2026-02-09T12:00:00Z",
        "session_duration_sec": 3600,
        "panel_time_sec": {"home": 3600},
        "panel_visits": {"home": 1},
    }
    event.update(fields)
    return event


def test_panel_usage_merges_screens_and_counts_feature_actions(tmp_path):
    write_event_file(tmp_path, [
        make_panel_usage_event("dev-001", panel_active_sec={"home": 600},
                               overlay_time_sec={"camera_fullscreen": 900}, screen_idle_sec=2100,
                               feature_actions={"coach_run_started": 3}),
        make_panel_usage_event("dev-001", feature_actions={"coach_run_started": 1}),
        make_panel_usage_event("dev-002", panel_active_sec={"home": 300}, screen_idle_sec=900,
                               feature_actions={"coach_run_started": 1, "theme_saved": 1},
                               modal_opens={"job_queue_modal": 2}),
    ])
    analyzer = TelemetryAnalyzer()
    analyzer.load_events(str(tmp_path))
    result = analyzer.compute_panel_usage_metrics()

    assert result["awake_time_by_screen_sec"] == {"camera_fullscreen": 900, "home": 900}
    assert result["idle_share"] == pytest.approx(3000 / 7200, abs=0.001)
    assert result["feature_actions"] == {"coach_run_started": {"uses": 5, "devices": 2},
                                         "theme_saved": {"uses": 1, "devices": 1}}
    assert result["modal_opens"] == {"job_queue_modal": 2}
