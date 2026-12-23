#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Which test cases reach code no other case reaches?

  scripts/test_covmap.py DIR --out OUT [--strip PREFIX]

DIR holds what scripts/covmap_run.sh left: per process a <pid>.cov, a sequence of
records (varint-prefixed strings and varints: name, file, line, tags, microseconds,
assertions, failed, edge count, then edge indexes as deltas).

Writes OUT/cases.tsv, one row per case:
  file, line, name, body lines, ms, assertions, edges, edges only it reaches,
  edges at most three cases reach, needed (1 when the greedy cover keeps it),
  smallest superset case (its file:line, when another case reaches all it does),
  tags
and OUT/files.tsv, the same totaled per test file.

An edge says a line ran, not that a value was checked: two cases on one path can
pin different boundaries. A case with nothing of its own is a candidate to read,
never a verdict.
"""

from __future__ import annotations

import argparse
import re
import sys
from collections import defaultdict
from pathlib import Path

import numpy as np

CASE_RE = re.compile(r"^\s*(TEST_CASE|SCENARIO|TEMPLATE_)")


def varints(buf: memoryview, pos: int, count: int) -> tuple[np.ndarray, int]:
    out = np.empty(count, dtype=np.int64)
    for i in range(count):
        shift = val = 0
        while True:
            b = buf[pos]
            pos += 1
            val |= (b & 0x7F) << shift
            if b < 0x80:
                break
            shift += 7
        out[i] = val
    return out, pos


def fast_varints(buf: np.ndarray, pos: int, count: int) -> tuple[np.ndarray, int]:
    """varints() over numpy: find the terminating bytes in a window, then combine."""
    if count == 0:
        return np.empty(0, dtype=np.int64), pos
    window = buf[pos : pos + count * 5]
    ends = np.flatnonzero(window < 0x80)[:count]
    starts = np.concatenate(([0], ends[:-1] + 1))
    width = ends - starts
    val = (window[starts] & 0x7F).astype(np.int64)
    for k in range(1, int(width.max()) + 1):
        more = width >= k
        val[more] |= (window[starts[more] + k] & 0x7F).astype(np.int64) << (7 * k)
    return val, pos + int(ends[-1]) + 1


def read(path: Path):
    raw = path.read_bytes()
    buf = np.frombuffer(raw, dtype=np.uint8)
    view = memoryview(raw)
    pos = 0

    def text(p):
        (n,), p = varints(view, p, 1)
        return raw[p : p + n].decode("utf-8", "replace"), p + int(n)

    while pos < len(raw):
        try:
            name, pos = text(pos)
            file, pos = text(pos)
            (line,), pos = varints(view, pos, 1)
            tags, pos = text(pos)
            (us, asserts, failed, n), pos = varints(view, pos, 4)
            deltas, pos = fast_varints(buf, pos, int(n))
        except IndexError:  # a process killed mid-write
            return
        yield name, file, int(line), tags, int(us), int(asserts), int(failed), np.cumsum(deltas).astype(np.int32)


def body_lines(root: Path, files: set[str]) -> dict[tuple[str, int], int]:
    out = {}
    for f in files:
        try:
            lines = (root / f).read_text(errors="replace").split("\n")
        except OSError:
            continue
        starts = [i for i, s in enumerate(lines) if CASE_RE.match(s)]
        # A compiler may name any line of a title that spans several.
        for a, b in zip(starts, starts[1:] + [len(lines)]):
            for k in range(a, min(b, a + 6)):
                out[(f, k + 1)] = b - a
    return out


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("dir", type=Path)
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--strip", default="")
    ap.add_argument("--root", type=Path, default=Path("."))
    a = ap.parse_args()
    cases = {}
    for p in sorted(a.dir.glob("*.cov")):
        for name, file, line, tags, us, asserts, failed, edges in read(p):
            file = file.removeprefix(a.strip).removeprefix("./")
            cases[(file, line, name)] = (tags, us, asserts, failed, edges)
    if not cases:
        print("no cases read", file=sys.stderr)
        return 2
    keys = sorted(cases)
    edges = [cases[k][4] for k in keys]
    size = max(int(e[-1]) for e in edges if len(e)) + 1
    reach = np.zeros(size, dtype=np.int32)
    for e in edges:
        reach[e] += 1
    lines = body_lines(a.root, {k[0] for k in keys})

    # Greedy cover, cheapest new edge first: lazy evaluation over a heap.
    import heapq

    covered = np.zeros(size, dtype=bool)
    cost = [max(lines.get(k[:2], 20), 3) for k in keys]
    heap = [(-len(e) / cost[i], i) for i, e in enumerate(edges) if len(e)]
    heapq.heapify(heap)
    needed = np.zeros(len(keys), dtype=bool)
    while heap:
        gain, i = heapq.heappop(heap)
        now = int((~covered[edges[i]]).sum())
        if now == 0:
            continue
        g = -now / cost[i]
        if heap and g > heap[0][0]:
            heapq.heappush(heap, (g, i))
            continue
        needed[i] = True
        covered[edges[i]] = True

    # A superset of a case must be among the cases reaching its rarest edge.
    by_edge = defaultdict(list)
    rarest = [int(e[np.argmin(reach[e])]) if len(e) else -1 for e in edges]
    want = set(rarest)
    for i, e in enumerate(edges):
        for x in e:
            x = int(x)
            if x in want:
                by_edge[x].append(i)
    superset = [""] * len(keys)
    mark = np.zeros(size, dtype=bool)
    order = defaultdict(list)
    for i, r in enumerate(rarest):
        if r >= 0:
            order[r].append(i)
    for r, members in order.items():
        cand = sorted(by_edge[r], key=lambda j: len(edges[j]))
        if len(cand) > 400:
            cand = cand[:: len(cand) // 400 + 1]
        for j in cand:
            mark[edges[j]] = True
            for i in members:
                if i != j and not superset[i] and len(edges[j]) >= len(edges[i]) and mark[edges[i]].all():
                    superset[i] = f"{keys[j][0]}:{keys[j][1]}"
            mark[edges[j]] = False

    a.out.mkdir(parents=True, exist_ok=True)
    per = defaultdict(lambda: np.zeros(8))
    with (a.out / "cases.tsv").open("w") as f:
        f.write("file\tline\tname\tbody\tms\tasserts\tedges\tunique\trare3\tneeded\tsuperset\ttags\n")
        for i, k in enumerate(keys):
            tags, us, asserts, _failed, e = cases[k]
            uniq = int((reach[e] == 1).sum())
            rare = int((reach[e] <= 3).sum())
            n = lines.get(k[:2], 0)
            f.write(f"{k[0]}\t{k[1]}\t{k[2]}\t{n}\t{us / 1000:.1f}\t{asserts}\t{len(e)}\t{uniq}\t{rare}\t{int(needed[i])}\t{superset[i]}\t{tags}\n")
            per[k[0]] += [1, n, us / 1000, asserts, uniq, int(needed[i]), 0 if needed[i] else n, uniq == 0]
    with (a.out / "files.tsv").open("w") as f:
        f.write("file\tcases\tlines\tms\tasserts\tunique\tneeded\tunneeded_lines\tno_unique\n")
        for k, v in sorted(per.items(), key=lambda x: -x[1][6]):
            f.write(k + "\t" + "\t".join(str(int(x)) for x in v) + "\n")
    tot = sum(per.values())
    print(f"{len(keys)} cases, {int(tot[1])} body lines, {tot[2] / 1000:.0f} s, {int(tot[3])} assertions")
    print(f"edges: {size} instrumented (highest hit), {int((reach > 0).sum())} reached")
    print(f"cases reaching something no other case does: {len(keys) - int(tot[7])}")
    print(f"cases another single case fully contains: {sum(bool(s) for s in superset)}")
    print(f"cases needed to reach everything: {int(tot[5])}; the rest hold {int(tot[6])} lines")
    return 0


if __name__ == "__main__":
    sys.exit(main())
