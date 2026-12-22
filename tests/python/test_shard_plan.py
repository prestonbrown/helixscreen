# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for scripts/shard_plan.py.

The unit sweep's wall time is its slowest shard, and every case must run in
exactly one shard: a dropped case is a test that silently stops running, a
duplicated one runs twice in two compositions. The split is checked on the
planner's own units here; the plan command also lists every shard through the
binary and refuses a plan that does not hold the selection once, which the
fake-binary cases below exercise.
"""

import random
import stat
import sys
import textwrap
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "scripts"))

import shard_plan  # noqa: E402
from shard_plan import Unit, assign, build_units, check_coverage, file_line, groups, main  # noqa: E402


def _cases(spec):
    """[(name, file)] from {file: [names]} in declaration order."""
    return [(n, f"tests/unit/{f}.cpp") for f, names in spec.items() for n in names]


def _plan(wanted, weights, shards, every=None, default=0.01):
    units = build_units(wanted, every if every is not None else wanted, weights, default, shards)
    return units, assign(units, shards)


def _every_case_once(units, plan, n):
    assert sorted(i for u in units for i in u.cases) == list(range(n))
    assert sorted(i for shard in plan for u in shard for i in u.cases) == list(range(n))


def _loads(plan):
    return [sum(u.cost for u in shard) for shard in plan]


def test_cases_whose_file_tag_is_shared_or_unsafe_are_named_one_by_one():
    every = [
        ("x1", "tests/unit/a/test_same.cpp"),
        ("x2", "tests/unit/a/test_same.cpp"),
        ("y1", "tests/unit/b/test_same.cpp"),
        ("z1", "tests/unit/odd[1].cpp"),
        ("z2", "tests/unit/odd[1].cpp"),
    ]
    units = build_units(every, every, {}, 0.01, 1)
    assert sorted(ln for u in units for ln in u.lines) == ['"x1"', '"x2"', '"y1"', '"z1"', '"z2"']


@pytest.mark.parametrize("seed", range(20))
def test_every_case_runs_in_exactly_one_shard(seed):
    rng = random.Random(seed)
    spec = {f"test_f{k}": [f"case {k}.{i}" for i in range(rng.randint(1, 30))] for k in range(rng.randint(1, 25))}
    wanted = _cases(spec)
    shards = rng.randint(1, min(len(wanted), 24))
    weights = {wanted[i][0]: rng.choice([0.06, 0.2, 1.5, 7.0]) for i in rng.sample(range(len(wanted)), rng.randint(0, len(wanted)))}
    weights["a case no longer in the suite"] = 9.0
    units, plan = _plan(wanted, weights, shards)
    _every_case_once(units, plan, len(wanted))
    assert all(plan), "an empty shard's --input-file runs the whole suite"


def test_a_name_catch2_would_match_to_another_case_shares_its_shard():
    # Catch2 reads a trailing '*' as a wildcard and matches names without
    # case, so these lines select more than their own case.
    names = ["x0", "fill a*", "fill a bit", "x1", "Upper case", "upper CASE", "x2", "x3"]
    found = groups(names)
    assert [1, 2] in found
    assert [4, 5] in found
    wanted = [(n, f"tests/unit/test_{i}.cpp") for i, n in enumerate(names)]
    units, plan = _plan(wanted, {"fill a bit": 5.0, "upper CASE": 5.0}, 4)
    _every_case_once(units, plan, len(names))
    for shard in plan:
        held = {i for u in shard for i in u.cases}
        assert (1 in held) == (2 in held)
        assert (4 in held) == (5 in held)


def test_no_input_file_line_starts_with_a_hash():
    # Catch2 skips an --input-file line starting with '#' as a comment.
    every = _cases({"#weird": ["#1 a", "#2 b"], "test_x": ["#3 c"], "test_y": ["#4 d", "e"]})
    every.append(("#5 alone", "tests/unit/#odd[1].cpp"))
    units = build_units(every, every, {"#4 d": 9.0}, 0.01, 2)
    lines = [ln for u in units for ln in u.lines]
    assert len(lines) >= 4
    assert all(ln.startswith('"') for ln in lines), lines


def test_coverage_names_missing_duplicated_and_unselected_cases():
    assert check_coverage(["a", "b"], [["a"], ["b"]]) == []
    problems = check_coverage(["a", "b", "c"], [["a", "b"], ["b", "z"]])
    assert problems == [
        "1 case(s) in no shard, e.g. 'c'",
        "1 case(s) in more than one shard, e.g. 'b'",
        "1 case(s) not selected, e.g. 'z'",
    ]


FAKE_BIN = textwrap.dedent(
    """\
    #!/usr/bin/env python3
    # Six cases, two files. Lists a -# --input-file by its name and tag lines.
    import os, re, sys, time
    CASES = [("a1", "test_a"), ("a2", "test_a"), ("a3", "test_a"),
             ("b1", "test_b"), ("b2", "test_b"), ("b3", "test_b")]
    args = sys.argv[1:]
    if os.environ.get("HANG_ON") in ("all", "-#" if "-#" in args else "x"):
        time.sleep(30)
    sel = CASES
    if "--input-file" in args:
        sel = []
        for line in open(args[args.index("--input-file") + 1]).read().splitlines():
            m = re.match(r'""\\[#(\\w+)\\](.*)', line)
            if m:
                out = re.findall(r'~"([^"]*)"', m.group(2))
                sel += [c for c in CASES if c[1] == m.group(1) and c[0] not in out]
            else:
                sel += [c for c in CASES if c[0] == line.strip('"')]
        sel = [c for c in sel if c[0] != os.environ.get("LOSE_CASE")]
    elif args and args[0] == "wanted":
        sel = [c for c in CASES if c[0] != "b3"]
    print("<MatchingTests>" + "".join(
        f"<TestCase><Name>{n}</Name><SourceInfo><File>tests/unit/{f}.cpp</File></SourceInfo></TestCase>"
        for n, f in sel) + "</MatchingTests>")
    """
)


def _fake(tmp_path):
    binary = tmp_path / "fake-tests"
    binary.write_text(FAKE_BIN, encoding="utf-8")
    binary.chmod(binary.stat().st_mode | stat.S_IEXEC)
    weights = tmp_path / "w.tsv"
    weights.write_text("# comment\n# default 0.01\n", encoding="utf-8")
    return ["plan", "--bin", str(binary), "--weights", str(weights), "--shards", "2", "--out", str(tmp_path / "plan"), "--", "wanted"]


def test_plan_writes_a_verified_input_file_per_shard(tmp_path, capsys):
    assert main(_fake(tmp_path)) == 0
    files = sorted((tmp_path / "plan" / f"{s}.txt").read_text().splitlines() for s in range(2))
    assert files == [['""[#test_a]'], ['""[#test_b]~"b3"']]
    assert (tmp_path / "plan" / "summary").read_text().splitlines()[0] == "5"
    counts = {(tmp_path / "plan" / f"{s}.txt").read_text().strip(): (tmp_path / "plan" / f"{s}.count").read_text()
              for s in range(2)}
    assert counts == {'""[#test_a]': "3\n", '""[#test_b]~"b3"': "2\n"}
    assert "5 cases in 2 shards" in capsys.readouterr().out


def test_plan_refuses_shards_that_do_not_list_every_case(tmp_path, monkeypatch, capsys):
    monkeypatch.setenv("LOSE_CASE", "a2")
    assert main(_fake(tmp_path)) == 1
    assert "1 case(s) in no shard, e.g. 'a2'" in capsys.readouterr().err
    assert not (tmp_path / "plan" / "summary").exists()


@pytest.mark.parametrize("where", ["all", "-#"])
def test_a_listing_that_hangs_fails_the_plan_in_time(tmp_path, monkeypatch, capsys, where):
    monkeypatch.setattr(shard_plan, "LIST_TIMEOUT", 0.5)
    monkeypatch.setenv("HANG_ON", where)
    assert main(_fake(tmp_path)) == 1
    assert "no answer in 0.5s" in capsys.readouterr().err


def _result(path, times):
    cases = "".join(
        f'<TestCase name="{n}"><OverallResult success="true" durationInSeconds="{t}"/></TestCase>'
        for n, t in times.items()
    )
    path.write_text(f"<Catch2TestRun>{cases}</Catch2TestRun>", encoding="utf-8")
    return str(path)


