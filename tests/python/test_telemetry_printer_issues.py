# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for scripts/telemetry-printer-issues.py."""

import copy
import importlib.util
import json
import re
import sys
from pathlib import Path

import pytest

ROOT = Path(__file__).parent.parent.parent
SCRIPTS = ROOT / "scripts"
sys.path.insert(0, str(SCRIPTS))


def _load(filename, name):
    spec = importlib.util.spec_from_file_location(name, SCRIPTS / filename)
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


issues = _load("telemetry-printer-issues.py", "telemetry_printer_issues")

FIXTURE = Path(__file__).parent / "fixtures" / "printer_analysis_sample.json"
EMPTY_DB = {"printers": []}


def analysis():
    return json.loads(FIXTURE.read_text())


def draft_json(body):
    m = re.search(r"```json\n(.*?)\n```", body, re.S)
    assert m, body
    return json.loads(m.group(1))


# Read by the Worker's vitest suite too, so both producers give the same output.
VECTORS = json.loads((ROOT / "tests" / "fixtures" / "telemetry_issue_vectors.json").read_text())


def test_output_matches_the_vectors_shared_with_the_worker():
    for kind, produce in (("fingerprint", lambda v: issues.fingerprint(v["kind"], v["parts"])),
                          ("code_span", lambda v: issues.code_span(v["input"])),
                          ("title", lambda v: issues.issue_title(v["input"]))):
        assert VECTORS[kind]
        for vector in VECTORS[kind]:
            assert produce(vector) == vector["expected"], (kind, vector)
    fp = issues.fingerprint("printer", ["CoreXY", " STM32H723 ", "350x350x330"])
    assert issues.marker_for(fp) == "<!-- telemetry-fp: printer:corexy|stm32h723|350x350x330 -->"


def test_device_strings_are_escaped_in_title_and_body():
    a = analysis()
    for key in ("candidate_heuristics_clusters", "undetected_clusters"):
        for c in a[key]:
            c["mcu"] = "evil|mcu @octocat\n-->"
    a["undetected_clusters"][0]["common_names"]["macros.names"] = [["BAD`MACRO|@x", 6]]
    issue = issues.candidates_to_issues(a, EMPTY_DB)[0]
    assert "@octocat" not in issue["title"] and "\n" not in issue["title"]
    body = issue["body"]
    assert issues.fingerprint_in_body(body) == issue["fingerprint"]
    assert "- MCU: `evil\\|mcu @\u200boctocat -->`" in body
    assert "`BAD'MACRO\\|@\u200bx`" in body
    assert "@octocat" not in body


@pytest.mark.parametrize("extra, covered, count", [
    ({}, False, 1),                  # only the cluster at the device threshold
    ({"min_devices": 3}, False, 2),
    ({}, True, 0),                   # the database already detects it
])
def test_which_clusters_become_issues(extra, covered, count):
    a = analysis()
    heuristics = a["candidate_heuristics_clusters"][0]["candidate_heuristics"]
    db = ({"printers": [{"id": "known", "name": "Known", "heuristics": copy.deepcopy(heuristics)}]}
          if covered else EMPTY_DB)
    out = issues.candidates_to_issues(a, db, **extra)
    assert len(out) == count
    if count == 1:
        assert out[0]["fingerprint"] == FakeGh.FP
        assert out[0]["labels"] == ["telemetry", "printer-db"]


def test_body_has_marker_count_signature_and_parsable_draft():
    issue = issues.candidates_to_issues(analysis(), EMPTY_DB)[0]
    body = issue["body"]
    assert issues.marker_for(issue["fingerprint"]) in body
    assert "6 devices" in body
    for fact in ("corexy", "STM32H723", "350x350x350", "BOX_CUT_MATERIAL", "chamber_temp"):
        assert fact in body
    assert "review" in body.lower()
    draft = draft_json(body)
    assert draft["heuristics"], draft
    assert all(h["confidence"] >= 75 for h in draft["heuristics"])
    assert not re.search(r"[0-9a-f]{64}", body)
    assert "a1b2c3d4" not in body


class FakeGh:
    """Stands in for issues.gh: records writes, answers the two reads."""

    FP = "printer:corexy|stm32h723|350x350x350"

    def __init__(self, listing=(), comments=()):
        self.listing = list(listing)
        self.comments = list(comments)
        self.writes = []

    def __call__(self, args):
        if args[:2] == ["issue", "list"]:
            return json.dumps(self.listing)
        if args[:2] == ["issue", "view"]:
            return json.dumps({"comments": [{"body": c} for c in self.comments]})
        self.writes.append(args)
        return ""


def run_main(monkeypatch, tmp_path, fake, report, *extra):
    a = tmp_path / "analysis.json"
    a.write_text(json.dumps(report))
    d = tmp_path / "db.json"
    d.write_text(json.dumps(EMPTY_DB))
    monkeypatch.setattr(issues, "gh", fake)
    return issues.main(["--analysis", str(a), "--db", str(d), *extra])


def test_a_weeks_run_files_and_comments_exactly_once(monkeypatch, tmp_path, capsys):
    # Nine findings: one with an open issue, one closed, one with duplicates, and
    # six new, one more than a run may file.
    report = analysis()
    cluster, detail = report["candidate_heuristics_clusters"][0], report["undetected_clusters"][0]
    report["candidate_heuristics_clusters"] = [dict(cluster, mcu=f"mcu{i}") for i in range(9)]
    report["undetected_clusters"] = [dict(detail, mcu=f"mcu{i}") for i in range(9)]

    def issue(number, state, mcu):
        fp = f"printer:corexy|{mcu}|350x350x350"
        return {"number": number, "state": state, "body": "x\n" + issues.marker_for(fp)}

    listing = [issue(7, "OPEN", "mcu0"), issue(8, "CLOSED", "mcu1"),
               issue(2, "CLOSED", "mcu2"), issue(9, "OPEN", "mcu2"), issue(4, "OPEN", "mcu2"),
               # A longer fingerprint and an issue with no marker match nothing.
               issue(5, "OPEN", "mcu3x"), {"number": 6, "state": "OPEN", "body": "no marker"}]
    week = issues.iso_week_label()
    fake = FakeGh(listing)
    assert run_main(monkeypatch, tmp_path, fake, report) == 0

    creates = [w for w in fake.writes if w[:2] == ["issue", "create"]]
    assert len(creates) == issues.MAX_NEW_ISSUES
    assert all("telemetry,printer-db" in w for w in creates)
    comments = [w for w in fake.writes if w[:2] == ["issue", "comment"]]
    assert sorted(w[2] for w in comments) == ["4", "7"]  # open before closed, then lowest
    assert all(f"Week {week}" in w[-1] for w in comments)
    # The labels exist before the first issue names them.
    labels = [w for w in fake.writes if w[:2] == ["label", "create"]]
    assert [w[2] for w in labels] == ["telemetry", "printer-db"]
    assert fake.writes.index(labels[-1]) < fake.writes.index(creates[0])
    out = capsys.readouterr().out
    assert out.count("Held for next run") == 1
    assert "closed, not reopened" in out

    again = FakeGh(listing, comments=[f"Week {week}: 6 devices"])
    assert run_main(monkeypatch, tmp_path, again, report) == 0
    assert not [w for w in again.writes if w[:2] == ["issue", "comment"]]


def test_dry_run_prints_and_writes_nothing(monkeypatch, tmp_path, capsys):
    fake = FakeGh()
    assert run_main(monkeypatch, tmp_path, fake, analysis(), "--dry-run") == 0
    assert fake.writes == []
    assert "telemetry-fp: printer:corexy" in capsys.readouterr().out


def test_a_printer_saved_as_no_model_is_clustered_as_unrecognized():
    profiles = _load("telemetry-printer-profiles.py", "telemetry_printer_profiles")
    saved = ["Custom/Other", "Unknown", "", "Voron 2.4"]
    got = [profiles.get_detected_model({"printer": {"detected_model": m}}) for m in saved]
    assert got == ["", "", "", "Voron 2.4"]
    own = {("fans", "names"): {"fan_generic shed": 3}}
    assert profiles.find_discriminating_names({"user_defined": own}, {"user_defined": 3}) == {}
