#!/usr/bin/env python3
# Copyright (C) 2025-2026 356C LLC
# SPDX-License-Identifier: GPL-3.0-or-later
"""Split MoonrakerClientMock into a slim hub and MoonrakerClientMock::Impl.

  run.py --root REPO --stage 2|3 [--monolith REV] [--dry-run]

--stage 2  Impl holds every data member and private function; the hub forwards
           every public member, so code outside src/mock compiles unchanged.
--stage 3  The hub forwards the slim list only; the internal public types and
           constants move to Impl too, and the internal callers outside src/mock
           go through impl() and include the Impl header.
--stage 4  Stage 3, with the hub header's includes cut to what its declarations
           name (config.SLIM_INCLUDES) and the files that leaned on the dropped
           ones given their own (config.INCLUDE_ADDS).

The header is generated from the one-class header as it was before the split:
the tree's own include/moonraker_client_mock.h while it is unsplit, otherwise
the file at --monolith REV. Every source rewrite is idempotent, so a rerun over
its own output changes nothing.

A branch that crossed the split reruns it over its own work:
  1. merge the last main commit before the split into the branch;
  2. run.py --root . --stage 3 (the branch's header is still unsplit);
  3. build, fix what its own new lines need, commit;
  4. merge main; on the generated files take the branch's side, then rerun step 2
     with --monolith <the branch's pre-split header revision> if main moved them.
"""

from __future__ import annotations

import argparse
import difflib
import pathlib
import re
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))

import config as cfg  # noqa: E402
import rewrite  # noqa: E402
import split  # noqa: E402

TEST_ACCESS_CPP = "tests/mocks/moonraker_client_mock_test_access.cpp"


def is_split(text: str) -> bool:
    return "class Impl;" in text


def load_monolith(root: pathlib.Path, rev: str | None) -> str:
    cur = (root / cfg.HEADER).read_text()
    if not is_split(cur):
        return cur
    if not rev:
        raise SystemExit(f"{cfg.HEADER} is already split; pass --monolith REV (the last unsplit revision)")
    return subprocess.run(
        ["git", "-C", str(root), "show", f"{rev}:{cfg.HEADER}"], check=True, capture_output=True, text=True
    ).stdout


def clang_format(root: pathlib.Path, path: str, text: str) -> str:
    r = subprocess.run(
        ["clang-format", f"--assume-filename={root / path}"], input=text, capture_output=True, text=True, cwd=root
    )
    if r.returncode != 0:
        raise SystemExit(f"clang-format failed on {path}: {r.stderr}")
    return r.stdout


def mock_sources(root: pathlib.Path) -> list[str]:
    out = []
    for p in sorted((root / "src/mock").glob("*.cpp")):
        rel = str(p.relative_to(root))
        if rel == cfg.HUB_CPP:
            continue
        if cfg.CLASS in p.read_text():
            out.append(rel)
    return out


def caller_files(root: pathlib.Path) -> list[str]:
    """Files outside src/mock that reach the hub header, directly or through a header."""
    listed = subprocess.run(
        ["git", "-C", str(root), "ls-files", "src", "tests", "include"], capture_output=True, text=True, check=True
    ).stdout.split()
    inc = {}
    for f in listed:
        if not f.endswith((".h", ".cpp")) or f.startswith("src/mock/") or f in (cfg.HEADER, cfg.IMPL_HEADER):
            continue
        text = (root / f).read_text(errors="replace")
        inc[f] = [pathlib.PurePath(x).name for x in re.findall(r'#include\s+"([^"]+)"', text)]
    reach = {"moonraker_client_mock.h"}
    grew = True
    while grew:
        grew = False
        for f, names in inc.items():
            base = pathlib.PurePath(f).name
            if f.endswith(".h") and base not in reach and any(n in reach for n in names):
                reach.add(base)
                grew = True
    return sorted(f for f, names in inc.items() if any(n in reach for n in names) or pathlib.PurePath(f).name in reach)


def compute(root: pathlib.Path, stage: int, monolith: str) -> dict[str, str]:
    pl, shims = split.plan(monolith, stage)
    files: dict[str, str] = {}
    files[cfg.HEADER] = split.render_hub(pl, stage)
    files[cfg.IMPL_HEADER] = split.render_impl(pl, shims, stage, monolith)
    files[cfg.HUB_CPP] = split.render_hub_cpp(pl)
    for rel in mock_sources(root):
        text = (root / rel).read_text()
        new = rewrite.qualify(text, pl.impl_names, pl.hub_only, pl.renames)
        new = rewrite.self_impl(new, pl.impl_names, pl.hub_only)
        if rel == "src/mock/moonraker_client_mock.cpp":
            new = rewrite.ctor_dtor(new)
            new = rewrite.add_include(new, "core/timer_guard.h")
        if new != text or f"{cfg.CLASS}::Impl" in new:
            new = rewrite.add_include(new)
        files[rel] = new
    if stage >= 3:
        funcs = {n for n in pl.internal_public if n in pl.impl_names}
        for rel in caller_files(root):
            if rel == TEST_ACCESS_CPP or rel.startswith("tests/test_helpers/moonraker_client_mock_test_access"):
                continue
            text = (root / rel).read_text()
            skip = {n for f, n in cfg.CALLER_SKIPS if f == rel}
            new = rewrite.qualify(text, pl.impl_names, pl.hub_only, {})
            new = rewrite.callers(new, funcs, skip)
            if new != text:
                files[rel] = rewrite.add_include(new)
    if stage >= 4:
        reach = caller_files(root) + [str(p.relative_to(root)) for p in sorted((root / "src/mock").glob("*.[ch]*"))]
        for rel in reach:
            if rel in (cfg.HUB_CPP,):
                continue
            text = files.get(rel) or (root / rel).read_text()
            new = rewrite.stage4_includes(text)
            if new != text:
                files[rel] = new
    ta = (root / TEST_ACCESS_CPP).read_text()
    files[TEST_ACCESS_CPP] = rewrite.add_include(rewrite.test_access(ta))
    for rel in list(files):
        files[rel] = rewrite.special_edits(rel, files[rel])
    for rel in list(files):
        files[rel] = clang_format(root, rel, files[rel])
    return files


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--root", default=".")
    ap.add_argument("--stage", type=int, choices=(2, 3, 4), required=True)
    ap.add_argument("--monolith")
    ap.add_argument("--dry-run", action="store_true")
    args = ap.parse_args()
    root = pathlib.Path(args.root).resolve()
    files = compute(root, args.stage, load_monolith(root, args.monolith))
    total_add = total_del = changed = 0
    for rel, new in sorted(files.items()):
        path = root / rel
        old = path.read_text() if path.exists() else ""
        if old == new:
            continue
        changed += 1
        diff = list(difflib.unified_diff(old.splitlines(), new.splitlines(), lineterm="", n=0))
        add = sum(1 for d in diff if d.startswith("+") and not d.startswith("+++"))
        dele = sum(1 for d in diff if d.startswith("-") and not d.startswith("---"))
        total_add += add
        total_del += dele
        print(f"{'new ' if not old else ''}{rel}: +{add} -{dele}")
        if not args.dry_run:
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(new)
    print(f"{changed} file(s), +{total_add} -{total_del}{' (dry run)' if args.dry_run else ''}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
