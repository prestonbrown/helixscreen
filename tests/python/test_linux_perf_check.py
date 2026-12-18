# SPDX-License-Identifier: GPL-3.0-or-later
"""scripts/linux_perf_check.py: the baseline verdict, callgrind parsing, settings and size."""
import json
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "scripts"))

import linux_perf_check as lpc  # noqa: E402

BASELINE = {
    "mode": "warn",
    "instructions": {"tolerance_pct": 10,
                     "scenarios": {"print-status": {"callgrind": 100_000_000}}},
    "size": {"tolerance_kb": 256, "targets": {"native": 10_000_000}},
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


def test_a_scenario_tolerance_overrides_the_default():
    base = json.loads(json.dumps(BASELINE))
    base["instructions"]["scenarios"]["print-status"]["tolerance_pct"] = 20
    f = by_name(lpc.compare({"scenarios": {"print-status": scenario_result(115_000_000)}},
                            base))["print-status"]
    assert f["status"] == "ok" and f["limit"] == "+20%"


def test_a_count_from_another_counter_is_not_judged_against_this_one():
    f = by_name(lpc.compare({"scenarios": {"print-status": scenario_result(900_000_000, "perf")}},
                            BASELINE))["print-status"]
    assert f["status"] == "unbaselined"


def test_size_over_its_kilobyte_allowance_is_over():
    limit = 10_000_000 + 256 * 1024
    assert by_name(lpc.compare({"sizes": {"native": limit}}, BASELINE))["native"]["status"] == "ok"
    assert by_name(lpc.compare({"sizes": {"native": limit + 1024}},
                               BASELINE))["native"]["status"] == "over"


def test_a_target_with_no_baseline_is_reported_not_judged():
    f = by_name(lpc.compare({"sizes": {"ad5m": 5}}, BASELINE))["ad5m"]
    assert f["status"] == "unbaselined"


def test_callgrind_totals_are_filed_per_thread(tmp_path):
    for tid, ir in ((1, 300), (2, 40)):
        (tmp_path / f"cg.out.1.{tid:02d}").write_text("")  # unrelated name, ignored below
        (tmp_path / f"cg.out.1-{tid:02d}").write_text(
            f"version: 1\ncreator: callgrind\nevents: Ir\nfn=main\n0 5\nsummary: {ir}\ntotals: {ir}\n")
    files = [str(p) for p in tmp_path.glob("cg.out.1-*")]
    assert lpc.callgrind_thread_totals(files) == {1: 300, 2: 40}


def test_a_dump_without_totals_is_an_error(tmp_path):
    p = tmp_path / "cg.out.1-01"
    p.write_text("events: Ir\n")
    with pytest.raises(ValueError):
        lpc.parse_callgrind_totals(str(p))


def test_settings_take_the_preset_and_the_animation_preference(tmp_path):
    s = tmp_path / "settings-test.json"
    s.write_text(json.dumps({"config_version": 9, "printers": {"default": {"type": "x"}},
                             "display": {"animations_enabled": True}}))
    lpc.apply_settings(s, "ad5m", False)
    data = json.loads(s.read_text())
    assert data["config_version"] == 9
    assert data["display"]["animations_enabled"] is False
    assert data["printers"]["default"]["preset"] == "ad5m"
    lpc.apply_settings(s, "", True)
    assert json.loads(s.read_text())["display"]["animations_enabled"] is True


def test_expected_screen_checks_the_overlay_or_the_bare_panel():
    print_spec = lpc.SCENARIOS["print-status"]
    home_spec = lpc.SCENARIOS["home-idle"]
    assert lpc.on_expected_screen({"panel": "home", "overlays": ["print_status_panel"]},
                                  print_spec)
    assert not lpc.on_expected_screen({"panel": "home", "overlays": []}, print_spec)
    assert lpc.on_expected_screen({"panel": "home", "overlays": []}, home_spec)
    assert not lpc.on_expected_screen({"panel": "home", "overlays": ["print_status_panel"]},
                                      home_spec)


@pytest.mark.skipif(not shutil.which("size"), reason="binutils size not installed")
def test_size_reads_text_plus_data_of_a_real_binary():
    out = subprocess.run(["size", "--format=berkeley", sys.executable], capture_output=True,
                         text=True, check=True).stdout.splitlines()[1].split()
    assert lpc.text_data_bytes(sys.executable) == int(out[0]) + int(out[1])


def run_cli(tmp_path, mode, size_kb_over):
    base = dict(BASELINE, mode=mode)
    base["size"] = {"tolerance_kb": 0, "targets": {"self": 1}}
    bp = tmp_path / "baseline.json"
    bp.write_text(json.dumps(base))
    out = tmp_path / "out.json"
    md = tmp_path / "summary.md"
    rc = lpc.main(["--size", f"self={sys.executable}", "--baseline", str(bp), "--out", str(out),
                   "--markdown", str(md)])
    return rc, json.loads(out.read_text()), md.read_text()


@pytest.mark.skipif(not shutil.which("size"), reason="binutils size not installed")
def test_warn_mode_reports_an_overrun_and_exits_zero(tmp_path, capsys):
    rc, data, md = run_cli(tmp_path, "warn", 1)
    assert rc == 0
    assert data["findings"][0]["status"] == "over"
    assert "::warning::" in capsys.readouterr().out
    assert "| over |" in md


@pytest.mark.skipif(not shutil.which("size"), reason="binutils size not installed")
def test_enforce_mode_fails_on_an_overrun(tmp_path, capsys):
    rc, _, _ = run_cli(tmp_path, "enforce", 1)
    assert rc == 1
    assert "::error::" in capsys.readouterr().out


def test_the_committed_baseline_parses_and_names_known_scenarios():
    data = json.loads(lpc.DEFAULT_BASELINE.read_text())
    assert data["mode"] in ("warn", "enforce")
    assert set(data["instructions"]["scenarios"]) <= set(lpc.SCENARIOS)


def test_the_nightly_job_cannot_redden_the_run_while_the_baseline_warns():
    import yaml
    data = json.loads(lpc.DEFAULT_BASELINE.read_text())
    wf = yaml.safe_load((lpc.REPO / ".github" / "workflows" / "nightly.yml").read_text())
    job = wf["jobs"]["perf-size"]
    if data["mode"] == "warn":
        assert job.get("continue-on-error") is True
        assert job.get("timeout-minutes")


def test_an_early_exit_reports_the_end_of_the_app_log(tmp_path):
    log_path = tmp_path / "app.log"
    log_path.write_text("".join(f"line {i}\n" for i in range(1, 21)))
    msg = lpc.early_exit_report("print-status", 1, log_path)
    assert msg.startswith("print-status: the app exited 1 before the window")
    assert "line 20" in msg and "line 9\n" in msg
    assert "line 8\n" not in msg


def test_an_early_exit_without_a_log_still_names_the_exit_code(tmp_path):
    msg = lpc.early_exit_report("print-status", 1, tmp_path / "app.log")
    assert msg == "print-status: the app exited 1 before the window"


def test_the_nightly_job_drops_debug_info_before_measuring():
    import yaml
    wf = yaml.safe_load((lpc.REPO / ".github" / "workflows" / "nightly.yml").read_text())
    runs = [step.get("run", "") for step in wf["jobs"]["perf-size"]["steps"]]
    strip = next(i for i, r in enumerate(runs) if "objcopy --strip-debug build/bin/helix-screen" in r)
    measure = next(i for i, r in enumerate(runs) if "linux_perf_check.py" in r)
    assert strip < measure


def test_app_root_finds_the_tree_behind_a_symlinked_build_dir(tmp_path):
    tree = tmp_path / "worktree"
    (tree / "ui_xml").mkdir(parents=True)
    scratch = tmp_path / "scratch" / "worktree"
    (scratch / "bin").mkdir(parents=True)
    (scratch / "bin" / "helix-screen").write_text("")
    (tree / "build").symlink_to(scratch)

    assert lpc.app_root(str(tree / "build" / "bin" / "helix-screen"), None) == tree
