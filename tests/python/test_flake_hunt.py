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


def test_round_seeds_are_the_first_seed_and_the_next_integers():
    assert fh.round_seeds(3, 100) == [100, 101, 102]
    assert fh.round_seeds(1, 7) == [7]


def test_a_shard_runs_under_one_seed_with_its_count_and_index_and_writes_a_report():
    command = fh.shard_command("build/bin/helix-tests", "~[.] ~[slow]", 44, 216, 17, "r.xml")
    assert command == ["build/bin/helix-tests", "~[.] ~[slow]", "--order", "rand", "--rng-seed",
                      "44", "--shard-count", "216", "--shard-index", "17", "--reporter", "xml",
                      "--out", "r.xml"]


def test_the_command_to_run_a_shard_again_is_the_shard_command_without_the_report():
    again = fh.repro_command("build/bin/helix-tests", "~[.] ~[slow]", 44, 216, 17)
    assert again == ("build/bin/helix-tests '~[.] ~[slow]' --order rand --rng-seed 44 "
                    "--shard-count 216 --shard-index 17")
    # Whatever is in the filter reaches the shell as one argument.
    assert fh.repro_command("b", "a b", 1, 2, 0).startswith("b 'a b' --order rand")


def test_verdicts_come_from_each_case_overall_result(tmp_path):
    path = tmp_path / "shard-0.xml"
    write_report(path, case_xml("passes", True) + case_xml("fails", False))
    assert fh.shard_verdicts(str(path)) == ({"passes": True, "fails": False}, True)


def test_a_missing_report_holds_nothing_and_is_not_whole(tmp_path):
    assert fh.shard_verdicts(str(tmp_path / "shard-0.xml")) == ({}, False)


def test_a_cut_report_keeps_what_parsed_and_is_not_whole(tmp_path):
    path = tmp_path / "shard-0.xml"
    write_report(path, case_xml("reached", True, file="tests/unit/test_reached.cpp"),
                 closed=False)
    verdicts, whole = fh.shard_verdicts(str(path))
    assert verdicts == {"reached": True}
    assert whole is False


@pytest.mark.parametrize("status,timed_out,verdicts,whole,why", [
    (0, False, {"a": True}, True, ""),
    (3, False, {"a": False}, True, ""),      # a failing run's exit status is its failed-assertion count
    (None, True, {}, False, "timeout"),
    (-11, False, {}, False, "signal 11"),
    (255, False, {}, False, "exit 255"),
    (1, False, {"a": True}, False, "cut report"),
    (0, False, {}, True, "no cases"),
])
def test_what_makes_a_shard_untrustworthy(status, timed_out, verdicts, whole, why):
    assert fh.shard_status(status, timed_out, verdicts, whole) == why


def test_a_case_that_failed_is_flaky_when_it_passed_another_round():
    results = {
        "wobbly": {1: False, 2: True, 3: True},
        "broken": {1: False, 2: False, 3: None},
        "steady": {1: True, 2: True, 3: True},
        "unreached": {1: None, 2: None, 3: None},
    }
    # A round without a verdict is not a pass, so "broken" is not flaky.
    assert fh.classify(results) == [
        ("wobbly", "flaky", [1]),
        ("broken", "every round", [1, 2]),
    ]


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


def test_a_case_that_fails_every_round_is_not_called_flaky(stub, tmp_path, monkeypatch):
    set_mode(monkeypatch, "always")
    summary, code = run_hunt(stub, tmp_path / "hunt")
    assert code == 1
    assert finding(summary, "wobbly")["kind"] == "every round"
    assert finding(summary, "wobbly")["passed_rounds"] == 0
    assert [f["round"] for f in finding(summary, "wobbly")["failed"]] == [1, 2, 3]


def test_a_shard_that_stops_mid_report_keeps_the_cases_it_reached(stub, tmp_path, monkeypatch):
    set_mode(monkeypatch, "cut")
    summary, code = run_hunt(stub, tmp_path / "hunt")
    assert [(d["round"], d["shard"], d["why"]) for d in summary["dead"]] == [
        (1, 0, "cut report"), (2, 0, "cut report"), (3, 0, "cut report")]
    assert code == 1
    # Shard 0 named its first case before it stopped: that verdict counts, and
    # the rest of the shard has none, which is not a pass.
    assert summary["findings"] == []
    assert summary["rounds"][0]["cases"] == 7


def test_nothing_running_ends_the_hunt_after_one_round(stub, tmp_path, monkeypatch):
    set_mode(monkeypatch, "refuse")
    out = tmp_path / "hunt"
    summary, code = run_hunt(stub, out, runs=3)
    assert code == 1
    assert len(summary["rounds"]) == 1
    assert len(summary["dead"]) == 3
    assert (out / "summary.json").exists()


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


def test_a_long_message_is_cut_in_the_reported_lines(tmp_path):
    report = tmp_path / "shard-1.xml"
    rows = "\n".join('      "fan_generic fan%d",' % n for n in range(12))
    write_report(report,
                 '  <TestCase name="golden" tags="[t]" filename="tests/unit/test_a.cpp">\n'
                 '    <Info filename="tests/unit/test_a.cpp" line="40">\n' + rows + '\n    </Info>\n'
                 '    <Info filename="tests/unit/test_a.cpp" line="41">\n      expected:\n' + rows + '\n    </Info>\n'
                 '    <Expression success="false" type="CHECK" filename="tests/unit/test_a.cpp" line="42">\n'
                 '      <Original>\n        actual == expected\n      </Original>\n'
                 '      <Expanded>\n        ' + "x" * 500 + '\n      </Expanded>\n    </Expression>\n'
                 '    <OverallResult success="false" skips="0"/>\n  </TestCase>\n')
    lines = fh.failures_in_report(str(report), "golden")
    assert lines[0] == ('info: "fan_generic fan0",\n   "fan_generic fan1",\n   "fan_generic fan2", ...')
    assert lines[1] == 'info: expected:\n   "fan_generic fan0",\n   "fan_generic fan1", ...'
    assert lines[4] == "with expansion: " + "x" * 200 + " ..."
    assert all(len(line) <= 230 for line in lines)


def test_the_failed_assertions_are_read_from_the_case_block_of_the_shard_report(tmp_path):
    report = tmp_path / "shard-1.xml"
    write_report(report,
                 case_xml("passes", True)
                 + '  <TestCase name="wobbly, with a comma" tags="[t]" filename="tests/unit/test_a.cpp">\n'
                 '    <Info filename="tests/unit/test_a.cpp" line="10">\n      on the second pass\n    </Info>\n'
                 '    <Expression success="false" type="CHECK" filename="tests/unit/test_a.cpp" line="12">\n'
                 '      <Original>\n        area.y1 == label.y1\n      </Original>\n'
                 '      <Expanded>\n        184 == 0\n      </Expanded>\n    </Expression>\n'
                 '    <Expression success="false" type="CHECK" filename="tests/unit/test_a.cpp" line="13">\n'
                 '      <Original>\n        width > 0\n      </Original>\n'
                 '      <Expanded>\n        -62 > 8\n      </Expanded>\n    </Expression>\n'
                 '    <Expression success="false" type="CHECK" filename="tests/unit/test_a.cpp" line="14">\n'
                 '      <Original>\n        a third one\n      </Original>\n'
                 '      <Expanded>\n        a third one\n      </Expanded>\n    </Expression>\n'
                 '    <OverallResult success="false" skips="0"/>\n  </TestCase>\n')
    assert fh.failures_in_report(str(report), "wobbly, with a comma") == [
        "info: on the second pass",
        "tests/unit/test_a.cpp:12: FAILED:", "CHECK( area.y1 == label.y1 )", "with expansion: 184 == 0",
        "tests/unit/test_a.cpp:13: FAILED:", "CHECK( width > 0 )", "with expansion: -62 > 8"]
    # Asked for three, the third one comes with no expansion line: it came to itself.
    assert fh.failures_in_report(str(report), "wobbly, with a comma", groups=3)[-2:] == [
        "tests/unit/test_a.cpp:14: FAILED:", "CHECK( a third one )"]
    assert fh.failures_in_report(str(report), "passes") == []
    assert fh.failures_in_report(str(report), "never ran") == []


def test_a_case_is_found_by_its_name_after_the_report_s_xml_entities_are_undone(tmp_path):
    report = tmp_path / "shard-1.xml"
    write_report(report,
                 '  <TestCase name="said &quot;hi&quot;, twice" tags="[t]" filename="tests/unit/test_a.cpp">\n'
                 '    <Expression success="false" type="CHECK_FALSE" filename="tests/unit/test_a.cpp" line="3">\n'
                 '      <Original>\n        !(log.contains("fault"))\n      </Original>\n'
                 '      <Expanded>\n        !true\n      </Expanded>\n    </Expression>\n'
                 '    <OverallResult success="false" skips="0"/>\n  </TestCase>\n')
    assert fh.failures_in_report(str(report), 'said "hi", twice') == [
        "tests/unit/test_a.cpp:3: FAILED:", 'CHECK_FALSE( !(log.contains("fault")) )',
        "with expansion: !true"]


def test_a_failure_with_no_expression_is_its_message(tmp_path):
    report = tmp_path / "shard-1.xml"
    write_report(report,
                 '  <TestCase name="gives up" tags="[t]" filename="tests/unit/test_a.cpp">\n'
                 '    <Failure filename="tests/unit/test_a.cpp" line="9">\n      the thing never happened\n    </Failure>\n'
                 '    <OverallResult success="false" skips="0"/>\n  </TestCase>\n'
                 '  <TestCase name="throws" tags="[t]" filename="tests/unit/test_a.cpp">\n'
                 '    <Exception filename="tests/unit/test_a.cpp" line="20">\n      std::runtime_error: boom\n    </Exception>\n'
                 '    <OverallResult success="false" skips="0"/>\n  </TestCase>\n')
    assert fh.failures_in_report(str(report), "gives up") == [
        "tests/unit/test_a.cpp:9: FAILED:", "the thing never happened"]
    assert fh.failures_in_report(str(report), "throws") == [
        "tests/unit/test_a.cpp:20: FAILED:", "unexpected exception: std::runtime_error: boom"]


def test_a_failed_case_keeps_its_lines_when_its_shard_died_right_after_it(tmp_path):
    # The report ends at the case's closing tag: nothing follows it that a
    # search for the block's end could find.
    report = tmp_path / "shard-1.xml"
    write_report(report,
                 case_xml("first", True)
                 + '  <TestCase name="died after me" tags="[t]" filename="tests/unit/test_a.cpp">\n'
                 '    <Expression success="false" type="CHECK" filename="tests/unit/test_a.cpp" line="6">\n'
                 '      <Original>\n        completion_fired\n      </Original>\n'
                 '      <Expanded>\n        false\n      </Expanded>\n    </Expression>\n'
                 '    <OverallResult success="false" skips="0"/>\n  </TestCase>\n',
                 closed=False)
    assert fh.failures_in_report(str(report), "died after me") == [
        "tests/unit/test_a.cpp:6: FAILED:", "CHECK( completion_fired )", "with expansion: false"]


def test_a_dry_run_prints_the_plan_and_runs_nothing(stub, tmp_path, capsys):
    assert fh.hunt(stub, "~[.] ~[slow]", 2, 5, 4, 2, tmp_path / "hunt", dry_run=True) is None
    assert not (tmp_path / "hunt").exists()
    assert "2 round(s), 4 shard(s) each, seeds 5 to 6, at most 2 at once" in capsys.readouterr().out


def test_without_a_binary_nothing_runs_and_no_round_is_claimed(tmp_path, monkeypatch, capsys):
    monkeypatch.chdir(tmp_path)
    monkeypatch.setattr(sys, "argv", ["flake_hunt.py", "--binary", "nowhere/helix-tests"])
    assert fh.main() == 2
    assert "no nowhere/helix-tests to run here" in capsys.readouterr().out
    assert list(tmp_path.iterdir()) == []


def test_the_report_names_each_kind_and_the_command_to_run_a_shard_again(stub, tmp_path,
                                                                        monkeypatch, capsys):
    set_mode(monkeypatch, "flaky")
    summary, _ = run_hunt(stub, tmp_path / "hunt")
    fh.report(summary, tmp_path / "hunt")
    out = capsys.readouterr().out
    assert ("3 of 3 round(s), 3 shard(s) each, seeds 33 to 35: 1 flaky, "
            "0 failing in every round, 1 dead shard(s)") in out
    assert "FLAKY  wobbly" in out
    assert "failed in round 1 (seed 33, shard 1); passed in 2 round(s)" in out
    assert "   tests/unit/test_wobbly.cpp:12: FAILED:\n   REQUIRE( ready )" in out
    assert "DEAD SHARD  round 3, shard 2: signal 9" in out
    assert f"{stub} '~[.] ~[slow]' --order rand --rng-seed 35 --shard-count 3 --shard-index 2" in out


@pytest.mark.parametrize("arguments", [["--runs", "0"], ["--shards", "0"], ["--at-once", "0"]])
def test_a_count_below_one_is_refused_before_anything_runs(arguments, monkeypatch):
    monkeypatch.setattr(sys, "argv", ["flake_hunt.py", "--binary", "x", *arguments])
    with pytest.raises(SystemExit) as refused:
        fh.main()
    assert refused.value.code == 2
