# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for scripts/new_test_value.py: which cases are new, and which add a catch.

A moved or renamed case counted as new would be reported as a test that adds nothing,
and a wrong verdict hides the finding the weekly report exists for.
"""

import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "scripts"))

from new_test_value import cases_in, match_records, new_cases, verdict  # noqa: E402


def case(name, *body):
    return f'TEST_CASE("{name}", "[x]") {{\n' + "".join(f"    {s}\n" for s in body) + "}\n"


def test_moved_renamed_and_edited_cases_are_not_new():
    before = cases_in({
        "tests/a.cpp": case("moves", "Spool s{1};", "REQUIRE(s.id() == 1);")
        + case("renamed", "Lane l{3};", "l.eject();", "REQUIRE(l.empty());")
        + case("edited", "Fan f;", "f.set(0.5);", "REQUIRE(f.speed() == 0.5);"),
        "tests/b.cpp": case("stays", "Bed b;", "b.heat(60);", "REQUIRE(b.target() == 60);"),
    })
    after = cases_in({
        "tests/a.cpp": case("renamed lane ejects", "Lane l{3};", "l.eject();", "REQUIRE(l.empty());")
        + case("edited", "Fan f;", "f.set(0.75);", "REQUIRE(f.speed() == 0.75);"),
        "tests/c.cpp": case("moves", "Spool s{1};", "REQUIRE(s.id() == 1);")
        + case("copies a case still there", "Bed b;", "b.heat(60);", "REQUIRE(b.target() == 60);")
        + case("brand new", "Probe p;", "p.trigger();", "REQUIRE(p.triggered());"),
        "tests/b.cpp": case("stays", "Bed b;", "b.heat(60);", "REQUIRE(b.target() == 60);"),
    })
    new, renames = new_cases(before, after)
    assert sorted(new) == ["brand new", "copies a case still there"]
    assert renames == [("renamed", "renamed lane ejects")]


def test_a_rewritten_body_under_a_new_name_is_new():
    before = cases_in({"tests/a.cpp": case("old", "Lane l{3};", "l.eject();", "REQUIRE(l.empty());")})
    after = cases_in({"tests/a.cpp": case("new", "Probe p;", "p.trigger();", "REQUIRE(p.triggered());")})
    assert new_cases(before, after) == (["new"], [])


def test_only_breaks_every_older_case_missed_count():
    res1 = {
        10: (2, "ok", {0}),
        11: (2, "ok", {0, 1}),
        12: (1, "ok", {1}),
        13: (2, "error", {0}),  # nothing ran: no verdict
        14: (2, "ok", {1}),
    }
    caught = {10, 11, 12, 14}
    plan2 = {10: (5, [7, 8]), 11: (5, [7, 8]), 14: (3, [7, 8, 9])}  # 12: no older case reaches it
    res2 = {10: (2, "ok", set()), 11: (1, "ok", {8}), 14: (1, "hang", set())}
    v = verdict(res1, plan2, res2, set(), caught)
    assert v[0] == ({10, 11}, {10}, set())
    assert v[1] == ({11, 12, 14}, {12}, {14})


def test_an_older_case_red_without_a_break_does_not_leave_the_break_open():
    res1 = {20: (1, "ok", {0}), 21: (1, "ok", {0})}
    plan2 = {20: (3, [7, 8, 9]), 21: (3, [7, 8, 9])}
    res2 = {20: (2, "ok", set()), 21: (1, "crash", set())}
    v = verdict(res1, plan2, res2, {9}, {20, 21})
    assert v[0] == ({20, 21}, {20}, {21})


def test_a_new_case_takes_its_own_record_not_a_close_neighbor():
    # Declarations at lines 39 and 44; a compiler may name line 40 for the first.
    decls = {"tests/unit/t.cpp": [39, 44]}
    records = [("first", "../tests/unit/t.cpp", 40), ("second", "../tests/unit/t.cpp", 44)]
    assert match_records([("tests/unit/t.cpp", 39)], records, decls) == {0: 0}
    assert match_records([("tests/unit/t.cpp", 44)], records, decls) == {0: 1}
    assert match_records([("tests/unit/t.cpp", 39)], records[1:], decls) == {}
    # With the file's declarations unknown, the nearest record still wins.
    assert match_records([("tests/unit/t.cpp", 39)], records, {}) == {0: 0}
