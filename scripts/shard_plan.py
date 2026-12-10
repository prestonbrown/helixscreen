#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Split a Catch2 test selection into shards of equal measured time.

Catch2's own --shard-count cuts the declaration-ordered case list into runs of
equal COUNT. Case cost is far from even (a few files of pixel-sweep and
screensaver cases hold minutes between them), so a positional split leaves one
shard at twice the average and the sweep's wall time is that shard's.

  plan     lists the selection (`BIN SPEC... --list-tests`) and every case,
           writes OUT/<i>.txt for each shard, an --input-file run with -#
           (`BIN -# --input-file OUT/<i>.txt`), OUT/<i>.count (the cases
           that shard lists, which the sweep checks its run against), and
           OUT/summary (the case count, then a line saying the split).
           Before it returns it lists each shard through the binary and
           fails unless the shards hold every selected case exactly once
           and nothing else. Same binary,
           weights and shard count give the same files, so a shard rerun runs
           the same cases.
  weights  reads Catch2 XML result files (`-r xml::out=FILE`) from one or more
           runs and writes the weights file: the median time of every case at
           or over --min, and the mean of the rest as the default weight.

The unit of placement is a source file, selected by the filename tag -# gives
it (`[#test_foo]`), with the file's unselected cases excluded by name: Catch2
matches every line of an --input-file against every case, so a shard named
case by case spends seconds matching before it runs anything, and whole files
keep each file's cases in one process as the positional split does. A file
heavier than an eighth of a shard's share is split: each case the weights file
names goes on its own, the rest of the file stays one unit. Units go heaviest
first, each on the least-loaded shard. A case the weights file does not name
(new since the file was written) costs the default, so a stale file degrades
the balance, never the coverage.

The real guard is the coverage check every plan runs against the real binary:
the tests model Catch2's matching (the empty name, the exclusions, the -# tag,
wildcards and case folding) with fakes, so a rule they get wrong fails that
check loudly rather than skipping a case.

Weights file: `<seconds>\\t<case name>` per line, `# default <seconds>` once,
other `#` lines are comments. Names are raw, as Catch2 lists them.
"""

from __future__ import annotations

import argparse
import collections
import heapq
import statistics
import subprocess
import sys
import xml.etree.ElementTree as ET
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass, field
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from catch2_shard_tests import spec_line  # noqa: E402

DEFAULT_KEY = "# default"
SPLIT_SHARE = 8  # a file over 1/SPLIT_SHARE of a shard's share is split
# A listing takes seconds; one that outlives this is a binary hung at startup,
# which the sweep would otherwise wait on past every shard timeout.
LIST_TIMEOUT = 180
TAG_UNSAFE = set('[]\\,"*~ ')


def read_weights(path: Path) -> tuple[dict[str, float], float]:
    weights: dict[str, float] = {}
    default = None
    for raw in path.read_text(encoding="utf-8").splitlines():
        if raw.startswith(DEFAULT_KEY):
            default = float(raw[len(DEFAULT_KEY):].strip())
            continue
        if not raw.strip() or raw.startswith("#"):
            continue
        secs, _, name = raw.partition("\t")
        if not name:
            raise ValueError(f"{path}: not '<seconds>\\t<name>': {raw[:80]!r}")
        weights[name] = float(secs)
    if default is None or default <= 0:
        raise ValueError(f"{path}: no positive '{DEFAULT_KEY} <seconds>' line")
    return weights, default


def file_line(tag: str, excluded: list[str]) -> str:
    """An --input-file line selecting a file's cases (run with -#) but the
    excluded ones. Catch2 wraps a line that does not start with a quote in
    quotes, which would make the tag a name; the empty quoted name in front
    keeps it a tag and selects nothing itself."""
    return '""[#' + tag + "]" + "".join("~" + spec_line(n) for n in excluded)


def file_tag(path: str) -> str:
    """The tag -# gives a case: its file's name without the last extension."""
    base = path.replace("\\", "/").rsplit("/", 1)[-1]
    return base.rsplit(".", 1)[0] if "." in base else base


def _pattern(name: str) -> tuple[str, bool, bool]:
    """How Catch2 matches a quoted name: case-folded and trimmed, with a
    leading or trailing '*' a wildcard even when escaped."""
    p = name.lower().strip()
    head = p.startswith("*")
    if head:
        p = p[1:]
    tail = p.endswith("*")
    if tail:
        p = p[:-1]
    return p, head, tail


def _matches(pattern: tuple[str, bool, bool], name: str) -> bool:
    p, head, tail = pattern
    n = name.lower().strip()
    if head and tail:
        return p in n
    if head:
        return n.endswith(p)
    if tail:
        return n.startswith(p)
    return n == p


def groups(names: list[str]) -> list[list[int]]:
    """Cases that must share a shard, in declaration order: a case whose
    name, as Catch2 matches it, also selects another case (a wildcard, or
    names equal but for case) runs wherever its line is, so both go in one
    shard, where Catch2 runs each once."""
    parent = list(range(len(names)))

    def find(i: int) -> int:
        while parent[i] != i:
            parent[i] = parent[parent[i]]
            i = parent[i]
        return i

    by_fold: dict[str, int] = {}
    for i, n in enumerate(names):
        key = n.lower().strip()
        if key in by_fold:
            parent[find(i)] = find(by_fold[key])
        else:
            by_fold[key] = i
    for i, n in enumerate(names):
        pat = _pattern(n)
        if pat[1] or pat[2]:
            for j, m in enumerate(names):
                if j != i and _matches(pat, m):
                    parent[find(j)] = find(i)
    out: dict[int, list[int]] = {}
    for i in range(len(names)):
        out.setdefault(find(i), []).append(i)
    return sorted(out.values())


@dataclass
class Unit:
    cases: list[int]  # indices into the selection
    lines: list[str] = field(default_factory=list)
    cost: float = 0.0
    whole: bool = False  # cases that select each other: never split


def build_units(
    wanted: list[tuple[str, str]],
    every: list[tuple[str, str]],
    weights: dict[str, float],
    default: float,
    shards: int,
) -> list[Unit]:
    """The placement units for a selection: (name, file) pairs in declaration
    order, and every case the binary holds, selected or not."""
    names = [n for n, _ in wanted]
    cost = [weights.get(n, default) for n in names]

    files_of_tag: dict[str, set[str]] = collections.defaultdict(set)
    all_of_tag: dict[str, list[str]] = collections.defaultdict(list)
    for n, f in every:
        t = file_tag(f).lower()
        files_of_tag[t].add(f)
        all_of_tag[t].append(n)

    units: list[Unit] = []
    by_tag: dict[str, list[int]] = collections.defaultdict(list)
    tag_spelling: dict[str, str] = {}
    for g in groups(names):
        tag = file_tag(wanted[g[0]][1])
        key = tag.lower()
        taggable = (
            len(g) == 1
            and tag
            and not tag.startswith(".")
            and not (set(tag) & TAG_UNSAFE)
            and len(files_of_tag.get(key, ())) == 1
        )
        if taggable:
            by_tag[key].append(g[0])
            tag_spelling[key] = tag
        else:
            units.append(Unit(g, [spec_line(names[i]) for i in g], whole=len(g) > 1))

    share = sum(cost) / shards
    for key, idx in by_tag.items():
        if sum(cost[i] for i in idx) > share / SPLIT_SHARE:
            units.extend(Unit([i], [spec_line(names[i])]) for i in idx if names[i] in weights)
            idx = [i for i in idx if names[i] not in weights]
        if not idx:
            continue
        if len(idx) == 1:
            units.append(Unit(idx, [spec_line(names[idx[0]])]))
            continue
        keep = {names[i] for i in idx}
        excluded = [n for n in all_of_tag[key] if n not in keep]
        units.append(Unit(idx, [file_line(tag_spelling[key], excluded)]))

    # More shards than units: open the units with the most cases into one
    # line per case until every shard can get one. A group's lines each
    # select the whole group, so a group never opens.
    while len(units) < shards:
        big = max((u for u in units if not u.whole), key=lambda u: len(u.cases), default=None)
        if big is None or len(big.cases) < 2:
            raise ValueError(f"{len(names)} case(s) cannot fill {shards} shards")
        units.remove(big)
        units.extend(Unit([i], [spec_line(names[i])]) for i in big.cases)

    for u in units:
        u.cases.sort()
        u.cost = sum(cost[i] for i in u.cases)
    units.sort(key=lambda u: u.cases[0])
    return units


def assign(units: list[Unit], shards: int) -> list[list[Unit]]:
    """Heaviest unit first onto the least-loaded shard; ties go to the lower
    shard, then the earlier unit."""
    if len(units) < shards:
        raise ValueError(f"{len(units)} unit(s) cannot fill {shards} shards")
    out: list[list[Unit]] = [[] for _ in range(shards)]
    heap = [(0.0, s) for s in range(shards)]
    for k in sorted(range(len(units)), key=lambda k: (-units[k].cost, k)):
        load, s = heapq.heappop(heap)
        out[s].append(units[k])
        heapq.heappush(heap, (load + units[k].cost, s))
    for shard in out:
        shard.sort(key=lambda u: u.cases[0])
    return out


def listing(xml_text: str) -> list[tuple[str, str]]:
    root = ET.fromstring(xml_text)
    return [(tc.findtext("Name") or "", tc.findtext("SourceInfo/File") or "") for tc in root.iter("TestCase")]


def list_cases(binary: str, args: list[str]) -> list[tuple[str, str]]:
    cmd = [binary, *args, "--list-tests", "--reporter", "xml"]
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=LIST_TIMEOUT)
    except subprocess.TimeoutExpired:
        raise RuntimeError(f"{' '.join(cmd)}: no answer in {LIST_TIMEOUT}s: the binary hangs before it runs a case") from None
    if r.returncode not in (0, 2):  # 2: the spec matched no case
        raise RuntimeError(f"{binary} {' '.join(args)} --list-tests: exit {r.returncode}: {r.stderr.strip()[:200]}")
    return listing(r.stdout) if r.stdout.strip() else []


def check_coverage(wanted: list[str], per_shard: list[list[str]]) -> list[str]:
    """What is wrong with the shards' listings against the selection: cases
    no shard runs, cases two shards run, cases outside the selection."""
    want = collections.Counter(wanted)
    got = collections.Counter(n for shard in per_shard for n in shard)
    problems = []
    for label, names in (
        ("in no shard", [n for n in want if n not in got]),
        ("in more than one shard", [n for n, c in got.items() if c > 1]),
        ("not selected", [n for n in got if n not in want]),
    ):
        if names:
            problems.append(f"{len(names)} case(s) {label}, e.g. {names[0]!r}")
    return problems


def cmd_plan(args: argparse.Namespace) -> int:
    spec = args.spec[1:] if args.spec[:1] == ["--"] else args.spec
    try:
        weights, default = read_weights(Path(args.weights))
        wanted = list_cases(args.bin, spec)
        every = list_cases(args.bin, ["*"])
        shards = assign(build_units(wanted, every, weights, default, args.shards), args.shards)
    except (OSError, ValueError, RuntimeError, ET.ParseError) as exc:
        print(f"shard_plan: {exc}", file=sys.stderr)
        return 1
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    for s, shard in enumerate(shards):
        (out / f"{s}.txt").write_text("".join(ln + "\n" for u in shard for ln in u.lines), encoding="utf-8")

    def shard_listing(s: int) -> list[str]:
        return [n for n, _ in list_cases(args.bin, ["-#", "--input-file", str(out / f"{s}.txt")])]

    try:
        with ThreadPoolExecutor(max_workers=min(args.shards, 8)) as pool:
            per_shard = list(pool.map(shard_listing, range(args.shards)))
    except (RuntimeError, ET.ParseError) as exc:
        print(f"shard_plan: {exc}", file=sys.stderr)
        return 1
    problems = check_coverage([n for n, _ in wanted], per_shard)
    if problems:
        print(f"shard_plan: the plan in {out} does not run the selection once: " + "; ".join(problems), file=sys.stderr)
        return 1
    for s, names in enumerate(per_shard):
        (out / f"{s}.count").write_text(f"{len(names)}\n", encoding="utf-8")
    est = [sum(u.cost for u in shard) for shard in shards]
    known = sum(1 for n, _ in wanted if n in weights)
    line = (f"shard plan: {len(wanted)} cases in {args.shards} shards, {known} by measured time; "
            f"estimated {max(est):.1f}s slowest, {min(est):.1f}s fastest")
    (out / "summary").write_text(f"{len(wanted)}\n{line}\n", encoding="utf-8")
    print(line)
    return 0


def cmd_weights(args: argparse.Namespace) -> int:
    seen: dict[str, list[float]] = {}
    for path in args.results:
        try:
            root = ET.parse(path).getroot()
        except (OSError, ET.ParseError) as exc:
            print(f"shard_plan: {path}: {exc}", file=sys.stderr)
            return 1
        for tc in root.iter("TestCase"):
            res = tc.find("OverallResult")
            dur = res.get("durationInSeconds") if res is not None else None
            if dur is None:
                print(f"shard_plan: {path}: no durationInSeconds: run with --durations yes", file=sys.stderr)
                return 1
            seen.setdefault(tc.get("name") or "", []).append(float(dur))
    if not seen:
        print("shard_plan: no test cases in the results", file=sys.stderr)
        return 1
    med = {n: statistics.median(v) for n, v in seen.items()}
    heavy = {n: t for n, t in med.items() if t >= args.min}
    light = [t for n, t in med.items() if n not in heavy]
    default = max(statistics.fmean(light) if light else args.min, 0.0001)
    lines = [
        "# Measured case times for scripts/shard_plan.py: median seconds, then the case name.",
        f"# Cases under {args.min}s share the default. Regenerate: make shard-weights (quiet zeus).",
        f"{DEFAULT_KEY} {default:.4f}",
    ]
    lines += [f"{heavy[n]:.3f}\t{n}" for n in sorted(heavy)]
    Path(args.out).write_text("\n".join(lines) + "\n", encoding="utf-8")
    print(f"shard_plan: {len(heavy)} of {len(med)} cases weighted, default {default:.4f}s -> {args.out}")
    return 0


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("plan", help="write one --input-file per shard (run with -#)")
    p.add_argument("--bin", required=True, help="the helix-tests binary")
    p.add_argument("--weights", required=True)
    p.add_argument("--shards", type=int, required=True)
    p.add_argument("--out", required=True)
    p.add_argument("spec", nargs=argparse.REMAINDER, help="-- then the Catch2 spec of the selection")
    p.set_defaults(func=cmd_plan)
    w = sub.add_parser("weights", help="write the weights file from Catch2 XML results")
    w.add_argument("--out", required=True)
    w.add_argument("--min", type=float, default=0.05, help="weigh cases at or over this many seconds")
    w.add_argument("results", nargs="+")
    w.set_defaults(func=cmd_weights)
    args = ap.parse_args(argv)
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
