# Copyright (C) 2025-2026 356C LLC
# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for scripts/flake_hunt.py: the suite in random order several times,
and every case that fails in some rounds and not others named with the shard
command that runs it again. The suite is a stub that reads Catch2's own
arguments and writes Catch2's own report, so what is under test is the hunt:
its shard commands, what it reads from the reports, and what it reports."""

import json
import os
import stat
import sys
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "scripts"))

import flake_hunt as fh  # noqa: E402

# A stand-in for helix-tests. STUB_MODE says what it does with a shard:
#   clean   every case passes
#   flaky   "wobbly" fails under seed 33, and shard 2 is killed under seed 35
#   always  "wobbly" fails in every round
#   cut     shard 0 stops in the middle of its report
#   refuse  every shard exits 255 without a report, as Catch2 does on a bad argument
#   hang    every shard sleeps
# With STUB_OVERLAP set each shard notes when it starts and ends there; with
# STUB_PIDFILE set it writes its pid there.
STUB = r'''#!/usr/bin/env python3
import os, signal, sys, time
args = sys.argv[1:]
def arg(name):
    return args[args.index(name) + 1]
seed, index, out = int(arg("--rng-seed")), int(arg("--shard-index")), arg("--out")
mode = os.environ.get("STUB_MODE", "clean")
overlap = os.environ.get("STUB_OVERLAP")
if os.environ.get("STUB_PIDFILE"):
    with open(os.environ["STUB_PIDFILE"], "w") as f:
        f.write(str(os.getpid()))
if overlap:
    with open(overlap, "a") as f:
        f.write("+ %f\n" % time.monotonic())
    time.sleep(0.3)
    with open(overlap, "a") as f:
        f.write("- %f\n" % time.monotonic())
if mode == "hang":
    time.sleep(30)
if mode == "refuse":
    sys.exit(255)
if mode == "flaky" and seed == 35 and index == 2:
    os.kill(os.getpid(), signal.SIGKILL)
names = ["alpha %d" % index, "bravo %d" % index,
         "wobbly" if index == 1 else "common %d" % index]
def case(name, ok):
    # What Catch2's XML reporter writes for a failed case: the INFO messages
    # ahead of the assertion, then the expression with what it came to.
    failed = ""
    if not ok:
        failed = (
            '    <Info filename="tests/unit/test_wobbly.cpp" line="11">\n'
            '      under seed ' + str(seed) + '\n    </Info>\n'
            '    <Expression success="false" type="REQUIRE" filename="tests/unit/test_wobbly.cpp" line="12">\n'
            '      <Original>\n        ready\n      </Original>\n'
            '      <Expanded>\n        false\n      </Expanded>\n    </Expression>\n')
    return ('  <TestCase name="%s" tags="[t]" filename="tests/unit/test_%d.cpp">\n' % (name, index)
            + failed
            + '    <OverallResult success="%s" skips="0"/>\n  </TestCase>\n'
            % ("true" if ok else "false"))
body, failed = "", 0
for name in names:
    ok = name != "wobbly" or not (mode == "always" or (mode == "flaky" and seed == 33))
    failed += not ok
    body += case(name, ok)
if mode == "cut" and index == 0:
    with open(out, "w") as f:
        f.write('<?xml version="1.0" encoding="UTF-8"?>\n<Catch2TestRun name="helix-tests">\n'
                + case(names[0], True))
    sys.exit(1)
with open(out, "w") as f:
    f.write('<?xml version="1.0" encoding="UTF-8"?>\n'
            '<Catch2TestRun name="helix-tests" rng-seed="%d">\n%s'
            '  <OverallResultsCases successes="%d" failures="%d"/>\n</Catch2TestRun>\n'
            % (seed, body, len(names) - failed, failed))
# Nothing on stdout: the binary's XML reporter is its only one.
sys.exit(1 if failed else 0)
'''


@pytest.fixture
def stub(tmp_path, monkeypatch):
    """The stand-in binary, running clean unless a test sets STUB_MODE."""
    path = tmp_path / "bin" / "helix-tests"
    path.parent.mkdir()
    path.write_text(STUB)
    path.chmod(path.stat().st_mode | stat.S_IXUSR)
    monkeypatch.setenv("STUB_MODE", "clean")
    monkeypatch.delenv("STUB_OVERLAP", raising=False)
    monkeypatch.delenv("STUB_PIDFILE", raising=False)
    return str(path)


def set_mode(monkeypatch, value):
    monkeypatch.setenv("STUB_MODE", value)


def case_xml(name, passed, file="tests/unit/test_x.cpp"):
    ok = "true" if passed else "false"
    return (f'  <TestCase name="{name}" tags="[t]" filename="{file}">\n'
            f'    <OverallResult success="{ok}" skips="0"/>\n'
            '  </TestCase>\n')


def write_report(path, body, closed=True):
    text = ('<?xml version="1.0" encoding="UTF-8"?>\n<Catch2TestRun name="helix-tests">\n'
            + body)
    if closed:
        text += ('  <OverallResults successes="2" failures="0"/>\n'
                 '  <OverallResultsCases successes="2" failures="0"/>\n</Catch2TestRun>\n')
    path.write_text(text)


def run_hunt(binary, out, runs=3, seed=33, shards=3, at_once=3, timeout=20):
    summary = fh.hunt(binary, "~[.] ~[slow]", runs, seed, shards, at_once, Path(out), timeout)
    return summary, fh.report(summary, Path(out))


def finding(summary, case):
    return next(f for f in summary["findings"] if f["case"] == case)


def test_a_flaky_case_is_named_with_the_shard_to_run_again(stub, tmp_path, monkeypatch):
    set_mode(monkeypatch, "flaky")
    summary, code = run_hunt(stub, tmp_path / "hunt")
    assert code == 1
    wobbly = finding(summary, "wobbly")
    assert wobbly["kind"] == "flaky"
    assert wobbly["passed_rounds"] == 2
    assert wobbly["failed"][0]["round"] == 1
    assert wobbly["failed"][0]["seed"] == 33
    assert wobbly["failed"][0]["shard"] == 1
    assert wobbly["failed"][0]["failure"] == [
        "info: under seed 33", "tests/unit/test_wobbly.cpp:12: FAILED:", "REQUIRE( ready )",
        "with expansion: false"]
    assert wobbly["failed"][0]["repro"] == (
        f"{stub} '~[.] ~[slow]' --order rand --rng-seed 33 --shard-count 3 --shard-index 1")
    assert [f["case"] for f in summary["findings"]] == ["wobbly"]


def test_a_shard_that_died_is_a_finding_with_the_command_to_run_it_again(stub, tmp_path,
                                                                        monkeypatch):
    set_mode(monkeypatch, "flaky")
    summary, code = run_hunt(stub, tmp_path / "hunt")
    assert [(d["round"], d["seed"], d["shard"], d["why"]) for d in summary["dead"]] == [
        (3, 35, 2, "signal 9")]
    assert code == 1
    saved = json.loads((tmp_path / "hunt" / "summary.json").read_text())
    assert [r["seed"] for r in saved["rounds"]] == [33, 34, 35]
    assert saved["findings"][0]["case"] == "wobbly"
    assert saved["dead"][0]["shard"] == 2


def test_a_clean_run_fails_nothing(stub, tmp_path):
    summary, code = run_hunt(stub, tmp_path / "hunt")
    assert code == 0
    assert summary["findings"] == [] and summary["dead"] == []
    assert [r["cases"] for r in summary["rounds"]] == [9, 9, 9]


def test_a_shard_that_hangs_is_killed_when_its_timeout_passes(stub, tmp_path, monkeypatch):
    set_mode(monkeypatch, "hang")
    pidfile = tmp_path / "hung.pid"
    monkeypatch.setenv("STUB_PIDFILE", str(pidfile))
    summary, _ = run_hunt(stub, tmp_path / "hunt", runs=1, shards=1, timeout=1)
    assert [(d["shard"], d["why"]) for d in summary["dead"]] == [(0, "timeout")]
    # Killed, not only named: nothing of the shard is left running.
    pid = int(pidfile.read_text())
    with pytest.raises(ProcessLookupError):
        os.kill(pid, 0)


def test_no_more_shards_run_at_once_than_asked(stub, tmp_path, monkeypatch):
    overlap = tmp_path / "overlap"
    monkeypatch.setenv("STUB_OVERLAP", str(overlap))
    run_hunt(stub, tmp_path / "hunt", runs=1, shards=8, at_once=2)
    live = peak = 0
    for mark, _ in (line.split() for line in overlap.read_text().splitlines()):
        live += 1 if mark == "+" else -1
        peak = max(peak, live)
    assert live == 0
    assert peak == 2


