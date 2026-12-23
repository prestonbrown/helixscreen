#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Does each test case added since BASE catch a break the older cases miss?

  new_test_value.py list [--base REV] [--head REV] > new.tsv      git, where the tree is
  new_test_value.py breaks COVDIR new.tsv OUT                      beside the mutants binary
  new_test_value.py caught OUT
  new_test_value.py report OUT new.tsv > report.md

scripts/new_test_value.sh runs them in order on the test host; see it for the flow.

list: the cases whose name is declared at HEAD and not at BASE (default: the first
commit of the last 7 days' first-parent history), in the test files the range changed.
A case that moved to another file keeps its name and is not new. A new name whose body
matches a case gone since BASE (RENAME_RATIO alike) is a rename and is not new either.
Rows: file, line, name, the commit that wrote the declaration line.

breaks: matches each new case to its record in COVDIR (the .cov files of one coverage
pass, no break active) and writes OUT/new-names.txt (their run names) and
OUT/new-breaks.txt (every break one of them reaches). Stage one runs only the new cases
against those breaks.

caught: OUT/caught.txt, the breaks some new case failed in stage one. Stage two runs
the older cases reaching them.

report: a new case "adds something" for a break it failed where every older case that
ran (stage two) passed, or where no older case reaches it at all. A case with none is
the finding. Stage two caps the older cases per break, so "only it" means only it among
those that ran; the report shows how many ran of how many reach.
"""

from __future__ import annotations

import argparse
import difflib
import os
import re
import subprocess
import sys
from collections import defaultdict
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_duplicate_test_names import names_in_text  # noqa: E402

RENAME_RATIO = 0.8
RARE_LINE = 50  # a body line in more gone cases than this does not make them candidates
HEX40 = re.compile(r"^[0-9a-f]{40}$")
TEST_FILE = re.compile(r"^tests/.*\.(cpp|h)$")
# A compiler may name any line of a title that spans several (test_covmap.body_lines).
TITLE_LINES = 6


def git(*args: str, cwd: Path | None = None) -> str:
    return subprocess.run(["git", *args], cwd=cwd, check=True, capture_output=True, text=True).stdout


def default_base(head: str, days: int, cwd: Path | None = None) -> str:
    """HEAD's first-parent ancestor from DAYS ago: the newest commit older than that."""
    sha = git("rev-list", "-1", "--first-parent", f"--before={days} days ago", head, cwd=cwd).strip()
    if not sha:
        sys.exit(f"new_test_value.py: no commit on {head} older than {days} days")
    return sha


def show(rev: str, paths: list[str], cwd: Path | None = None) -> dict[str, str]:
    """The text of each path at REV; a path absent there is left out."""
    if not paths:
        return {}
    spec = "".join(f"{rev}:{p}\n" for p in paths)
    raw = subprocess.run(["git", "cat-file", "--batch"], cwd=cwd, input=spec.encode(), check=True,
                         capture_output=True).stdout
    out, pos = {}, 0
    for p in paths:
        nl = raw.index(b"\n", pos)
        head = raw[pos:nl].split()
        pos = nl + 1
        if head[-1] == b"missing":
            continue
        size = int(head[2])
        out[p] = raw[pos:pos + size].decode("utf-8", "replace")
        pos += size + 1
    return out


def cases_in(texts: dict[str, str]) -> dict[str, tuple[str, int, list[str]]]:
    """name -> (file, line, body) for every case in TEXTS; body is the case's lines
    up to the next declaration, stripped, without the declaration line."""
    out = {}
    for f, text in texts.items():
        lines = text.split("\n")
        decls = list(names_in_text(text))
        ends = [ln for _n, ln in decls[1:]] + [len(lines) + 1]
        for (name, ln), end in zip(decls, ends):
            body = [s.strip() for s in lines[ln:end - 1] if s.strip()]
            out[name] = (f, ln, body)
    return out


def new_cases(before: dict, after: dict) -> tuple[list[str], list[tuple[str, str]]]:
    """Names in AFTER that are neither in BEFORE nor a rename of a case gone from it.
    Returns (new names, (old, new) rename pairs)."""
    added = [n for n in after if n not in before]
    gone = [n for n in before if n not in after]
    # Candidates share a line few gone cases have; a week that cuts thousands of cases
    # makes every pair far too many to compare.
    by_line = defaultdict(set)
    for g in gone:
        for s in set(before[g][2]):
            by_line[s].add(g)
    scored = []
    for a in added:
        body = after[a][2]
        cand = set().union(*(by_line[s] for s in set(body) if len(by_line.get(s, ())) <= RARE_LINE))
        if not body:
            cand = {g for g in gone if not before[g][2]}
        for g in cand:
            m = difflib.SequenceMatcher(None, before[g][2], body, autojunk=False)
            if m.real_quick_ratio() >= RENAME_RATIO and m.quick_ratio() >= RENAME_RATIO:
                r = m.ratio()
                if r >= RENAME_RATIO:
                    scored.append((r, g, a))
    renames, used = [], set()
    for _r, g, a in sorted(scored, reverse=True):
        if g not in used and a not in used:
            used.update((g, a))
            renames.append((g, a))
    return [a for a in added if a not in used], renames


def cmd_list(a) -> int:
    head = git("rev-parse", a.head).strip()
    base = git("rev-parse", a.base).strip() if a.base else default_base(head, a.days)
    files = [f for f in git("diff", "--name-only", "--no-renames", base, head, "--").split("\n")
             if TEST_FILE.match(f) and "catch_amalgamated" not in f]
    before = cases_in(show(base, files))
    after = cases_in(show(head, files))
    names, renames = new_cases(before, after)
    print(f"# base {base} head {head}")
    for g, n in renames:
        print(f"# renamed\t{g}\t{n}")
    wanted = defaultdict(set)
    for n in names:
        wanted[after[n][0]].add(after[n][1])
    commit = {}
    for f, lines in wanted.items():
        spans = [x for ln in sorted(lines) for x in ("-L", f"{ln},{ln}")]
        for row in git("blame", "--porcelain", *spans, head, "--", f).split("\n"):
            # A porcelain header: <sha> <line in that commit> <line now> [<group size>]
            parts = row.split(" ")
            if len(parts) >= 3 and HEX40.match(parts[0]) and parts[2].isdigit() and int(parts[2]) in lines:
                commit[(f, int(parts[2]))] = parts[0][:10]
    for n in sorted(names, key=lambda n: after[n][:2]):
        f, ln, _ = after[n]
        print(f"{f}\t{ln}\t{n}\t{commit.get((f, ln), '?')}")
    return 0


def read_new(path: Path) -> tuple[dict[str, str], list[tuple[str, int, str, str]]]:
    meta, rows = {}, []
    for ln in path.read_text().splitlines():
        if ln.startswith("# base "):
            _, _, b, _, h = ln.split()
            meta.update(base=b, head=h)
        elif ln and not ln.startswith("#"):
            f, line, name, commit = ln.split("\t")
            rows.append((f, int(line), name, commit))
    return meta, rows


def same_file(record_file: str, rel: str) -> bool:
    return os.path.normpath(record_file).endswith(os.path.normpath(rel))


def match_records(rows, records, decls: dict[str, list[int]]) -> dict[int, int]:
    """Row index -> index of its record. ROWS: (file, declaration line, ...);
    RECORDS: (name, file, line, ...); DECLS: every declaration line of each file.
    A row takes the nearest record at or after its declaration, never one at or past
    the file's next declaration, which belongs to the case declared there."""
    out = {}
    for i, (f, ln, *_rest) in enumerate(rows):
        nxt = min([d for d in decls.get(f, []) if d > ln], default=ln + TITLE_LINES)
        end = min(nxt, ln + TITLE_LINES)
        best = None
        for k, (_name, file, line, *_r) in enumerate(records):
            if ln <= line < end and same_file(file, f) and (best is None or line < records[best][2]):
                best = k
        if best is not None:
            out[i] = best
    return out


def cmd_breaks(a) -> int:
    from test_covmap import read  # numpy: the container has it, a CI runner may not

    _meta, rows = read_new(a.new)
    records = [(name, file, line, failed, set(map(int, hits)))
               for p in sorted(a.cov.glob("*.cov"))
               for name, file, line, _tags, _us, _n, failed, hits in read(p)]
    # Run from the tree the binary was built from, so the test files are HEAD's.
    decls = {f: [ln for _n, ln in names_in_text(Path(f).read_text(errors="replace"))]
             for f in {r[0] for r in rows} if Path(f).is_file()}
    found = {i: records[k][0:1] + records[k][3:] for i, k in match_records(rows, records, decls).items()}
    a.out.mkdir(parents=True, exist_ok=True)
    breaks = set()
    with (a.out / "new-map.tsv").open("w") as m:
        for i, row in enumerate(rows):
            if i not in found:
                m.write(f"{i}\tnot-run\t\t0\n")  # hidden, not compiled, or its shard died
                continue
            name, failed, hits = found[i]
            m.write(f"{i}\t{'red' if failed else 'ok'}\t{name}\t{len(hits)}\n")
            if not failed:
                breaks |= hits
    names = sorted({found[i][0] for i in found if not found[i][1]})
    (a.out / "new-names.txt").write_text("".join(n + "\n" for n in names))
    (a.out / "new-breaks.txt").write_text("".join(f"{b}\n" for b in sorted(breaks)))
    print(f"{len(rows)} new cases, {len(names)} ran green, {len(breaks)} breaks reached")
    return 0


def read_stage(d: Path):
    """(case names by index, plan {break: (reaching, picks)}, results {break: row}, env-red indexes)."""
    names = {}
    for ln in (d / "cases.tsv").read_text().splitlines():
        i, _f, _l, _us, n = ln.split("\t", 4)
        names[int(i)] = n
    plan = {}
    for ln in (d / "plan.tsv").read_text().splitlines():
        m, pool, pick = ln.split("\t")
        plan[int(m)] = (int(pool), [int(i) for i in pick.split(",")])
    res = {}
    for p in sorted(d.glob("res-*.tsv")):
        for ln in p.read_text().splitlines():
            m, _pool, ran, state, failed = (ln.split("\t") + [""])[:5]
            res[int(m)] = (int(ran), state, {int(i) for i in failed.split(",") if i})
    bad = set()
    for p in d.glob("env-*.tsv"):
        bad |= {int(i) for i in p.read_text().split()}
    return names, plan, res, bad


def cmd_caught(a) -> int:
    _names, _plan, res, _bad = read_stage(a.out / "s1")
    caught = sorted(m for m, (_ran, state, failed) in res.items() if state != "error" and failed)
    (a.out / "caught.txt").write_text("".join(f"{m}\n" for m in caught))
    print(f"{len(res)} breaks run, {len(caught)} caught by a new case")
    return 0


def verdict(res1: dict, plan2: dict, res2: dict, bad2: set, caught: set) -> dict:
    """Per new case index (stage-one numbering): (breaks it failed, breaks only it
    failed, breaks left open because stage two did not run every older pick).

    res1/res2: {break: (cases ran, state, failed indexes)}; plan2: {break: (older
    reaching, older picked)}; bad2: older cases red with no break; caught: the breaks
    stage two was planned for. A caught break with no plan2 row has no older case
    reaching it."""
    out = defaultdict(lambda: (set(), set(), set()))
    for m, (_ran, state, failed) in res1.items():
        if state == "error":
            continue
        for i in failed:
            fails, only, open_ = out[i]
            fails.add(m)
            if m in caught and m not in plan2:
                only.add(m)
                continue
            if m not in res2:
                open_.add(m)
                continue
            ran, state2, failed2 = res2[m]
            want = len([j for j in plan2[m][1] if j not in bad2])
            if failed2:
                continue
            if state2 in ("error", "hang") or ran < want:
                open_.add(m)
            else:
                only.add(m)
    return out


def cmd_report(a) -> int:
    meta, rows = read_new(a.new)
    names1, _plan1, res1, bad1 = read_stage(a.out / "s1")
    caught = {int(m) for m in (a.out / "caught.txt").read_text().split()}
    s2 = a.out / "s2"
    _n2, plan2, res2, bad2 = read_stage(s2) if (s2 / "plan.tsv").exists() else ({}, {}, {}, set())
    v = verdict(res1, plan2, res2, bad2, caught)
    by_name = {n: i for i, n in names1.items()}
    status = {}
    for ln in (a.out / "new-map.tsv").read_text().splitlines():
        i, st, name, reach = ln.split("\t")
        status[int(i)] = (st, name, int(reach))
    times = {}
    tf = a.out / "times.tsv"
    if tf.exists():
        for ln in tf.read_text().splitlines():
            k, s = ln.split("\t")
            times[k] = int(s)

    table, zero, other = [], [], []
    for i, (f, ln, name, commit) in enumerate(rows):
        st, run_name, reach = status.get(i, ("not-run", "", 0))
        k = by_name.get(run_name)
        if st != "ok" or k in bad1:
            other.append(f"- `{name}` ({f}:{ln}, {commit}): "
                         + {"red": "red with no break", "not-run": "not run (hidden, not compiled, or its shard died)"}
                         .get(st, "red with no break in its worker"))
            continue
        fails, only, open_ = v[k] if k is not None else (set(), set(), set())
        older = [plan2[m] for m in only if m in plan2]
        cap = f"{sum(len(p) for _r, p in older)}/{sum(r for r, _p in older)}" if older else "-"
        table.append((len(only), f"| `{name}` | {f}:{ln} | {commit} | {reach} | {len(fails)} | {len(only)} | {len(open_)} | {cap} |"))
        if not only:
            zero.append(f"- `{name}` ({f}:{ln}, {commit})")

    print(f"## New test cases: what each catches that older cases miss\n")
    print(f"`{meta.get('base', '?')[:10]}..{meta.get('head', '?')[:10]}`: {len(rows)} new cases, "
          f"{len(res1)} breaks run with the new cases, {len(caught)} caught, {len(res2)} rerun with older cases.\n")
    if zero:
        print(f"### {len(zero)} catch nothing the older cases miss\n")
        print("\n".join(zero) + "\n")
    if other:
        print(f"### {len(other)} not measured\n")
        print("\n".join(other) + "\n")
    if table:
        print("| case | where | commit | breaks reached | failed | only it | open | older ran/reaching |")
        print("|---|---|---|---:|---:|---:|---:|---|")
        print("\n".join(r for _k, r in sorted(table, key=lambda t: t[0])) + "\n")
    if times:
        print("Cost: " + ", ".join(f"{k} {s // 60}m{s % 60:02d}s" for k, s in times.items()) + ".\n")
    print("*only it*: breaks this case failed while every older case reaching the break and run passed "
          "(or none reaches it). *open*: stage two did not finish for that break.")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(required=True)
    p = sub.add_parser("list")
    p.add_argument("--base")
    p.add_argument("--head", default="HEAD")
    p.add_argument("--days", type=int, default=7)
    p.set_defaults(go=cmd_list)
    p = sub.add_parser("breaks")
    p.add_argument("cov", type=Path)
    p.add_argument("new", type=Path)
    p.add_argument("out", type=Path)
    p.set_defaults(go=cmd_breaks)
    p = sub.add_parser("caught")
    p.add_argument("out", type=Path)
    p.set_defaults(go=cmd_caught)
    p = sub.add_parser("report")
    p.add_argument("out", type=Path)
    p.add_argument("new", type=Path)
    p.set_defaults(go=cmd_report)
    a = ap.parse_args()
    return a.go(a)


if __name__ == "__main__":
    sys.exit(main())
