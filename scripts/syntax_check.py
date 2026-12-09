#!/usr/bin/env python3
# Copyright (C) 2025-2026 356C LLC
# SPDX-License-Identifier: GPL-3.0-or-later
"""Compile one file the way the build compiles it, without building anything.

`make test` re-links the whole test binary, so asking "does this file compile"
costs minutes. This takes the file's own flags and runs the compiler with
-fsyntax-only, which answers the same question in a few seconds. It proves
nothing about behaviour: run the suite for that.

    scripts/syntax_check.py tests/unit/test_wifi_backend_netd.cpp
    scripts/syntax_check.py src/ui/*.cpp
    scripts/syntax_check.py --jobs 8 src/ui/*.cpp

--no-mocks drops -DHELIX_ENABLE_MOCKS from each file's flags, the way the release
builds (ENABLE_MOCKS=no) compile it; a file the release build leaves out can fail.

--jobs compiles that many files at once and still reports them in the order given.
It defaults to 1. A caller sizes it the way it sizes any non-make work: under
`scripts/helix-claim hold`, from JOBPOOL_SLOTS.

The flags come from scripts/compile_command.py, the helper the clang gate
(check_clang_diagnostics.py) uses, so the two agree on every file: a current
compile-database entry, else the command `make print-compile-command` prints for
it (which needs no prior build; the first such file makes `compile-prereqs`),
else, with no make rule, a neighbour's flags borrowed, which it says. An entry
recorded by another version is the last resort and is named as stale. A file no
native build compiles at all - firmware/, android/ - is reported as skipped
rather than failed: there are no flags to borrow, and the cross build in CI is
what gates it.
"""

import argparse
import concurrent.futures
import os
import pathlib
import subprocess
import sys
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from compile_command import (  # noqa: E402
    IGNORE_CLAIM_ENV,
    SIBLING,
    STALE,
    PrereqsFailed,
    PrereqsRefused,
    load_db,
    resolve,
)
from merge_compile_commands import entry_argv, recorded_version  # noqa: E402


def flags_for(entry: dict, no_mocks: bool = False) -> list[str]:
    argv = entry_argv(entry)
    if no_mocks:
        argv = [a for a in argv if a != "-DHELIX_ENABLE_MOCKS"]
    out: list[str] = []
    skip = False
    for arg in argv:
        if skip:
            skip = False
            continue
        if arg == "-o":
            skip = True
            continue
        if arg.endswith((".cpp", ".cc", ".cxx", ".mm", ".c")):
            continue
        out.append(arg)
    return out


def leading_guard(path: str) -> str | None:
    """The macro a whole file hangs on, or None.

    A file whose body sits inside `#ifdef HELIX_DISPLAY_DRM` preprocesses to
    nothing when that macro is off, and an empty translation unit compiles
    clean no matter what the file says. Finding the guard is what lets the
    caller compile the code instead of the void.
    """
    try:
        with open(path, encoding="utf-8", errors="replace") as fh:
            lines = fh.read().split("\n")
    except OSError:
        return None
    guard = None
    for line in lines[:30]:
        parts = line.split()
        if len(parts) >= 2 and parts[0] in ("#ifdef", "#if") and parts[1].startswith(
            ("HELIX_", "ENABLE_")
        ):
            guard = parts[1]
            break
    if guard is None:
        return None
    last_endif = max(
        (i for i, ln in enumerate(lines) if ln.startswith("#endif")), default=None
    )
    if last_endif is None or len(lines) - last_endif > 4:
        return None
    return guard


def check_unit(rel: str, choice, root: pathlib.Path, no_mocks: bool = False) -> tuple[str, str, str]:
    """Compile one file. Returns (outcome, its status line, the compiler's stderr)."""
    if choice is None:
        return "skipped", f"{rel}: skipped, no native build compiles it", ""
    entry = choice.entry
    borrowed = ""
    if choice.source == SIBLING:
        borrowed = f" (flags borrowed from {choice.borrowed_from})"
    elif choice.source == STALE:
        borrowed = f" (stale compile command, recorded at {recorded_version(entry)})"

    flags = flags_for(entry, no_mocks)
    # A file wholly inside a guard the native build never defines would
    # otherwise compile as an empty translation unit and pass regardless of
    # its contents. Turn the guard on so the code is what gets checked.
    guard = leading_guard(os.path.join(root, rel))
    forced = ""
    if guard and not any(f == f"-D{guard}" or f.startswith(f"-D{guard}=") for f in flags):
        flags = flags + [f"-D{guard}"]
        # Guarded code often includes headers the native build has no
        # reason to put on the search path. mk/cross.mk adds the same
        # directory for the device builds that do compile these files.
        for extra in ("/usr/include/libdrm",):
            if os.path.isdir(extra):
                flags = flags + ["-I" + extra]
        forced = f" (forced -D{guard})"

    cmd = flags + ["-fsyntax-only", rel]
    started = time.monotonic()
    result = subprocess.run(
        cmd, cwd=entry.get("directory", root), capture_output=True, text=True, check=False
    )
    elapsed = time.monotonic() - started

    # A guard that is off natively often gates headers this host has no
    # reason to carry. That is "not checked here", which is worth saying;
    # it is not a pass and it is not a defect in the file.
    missing_header = result.returncode != 0 and (
        "No such file or directory" in result.stderr or "file not found" in result.stderr
    )
    if forced and missing_header:
        return "skipped", (f"{rel}: UNCHECKED ({elapsed:.1f}s) - {guard} is off natively "
                           f"and its headers are unavailable here"), ""

    if result.returncode != 0:
        return "failed", f"{rel}: FAILED ({elapsed:.1f}s){borrowed}{forced}", result.stderr
    return "ok", f"{rel}: ok ({elapsed:.1f}s){borrowed}{forced}", ""


def main() -> int:
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("--jobs", type=int, default=1)
    parser.add_argument("--no-mocks", action="store_true")
    parser.add_argument("files", nargs="*")
    args = parser.parse_args()
    if not args.files:
        print(__doc__)
        return 2

    root = pathlib.Path(
        subprocess.run(
            ["git", "rev-parse", "--show-toplevel"], capture_output=True, text=True, check=False
        ).stdout.strip()
        or "."
    )
    db = load_db(str(root))
    targets = {}
    failures = 0
    for target in args.files:
        rel = os.path.relpath(os.path.abspath(target), root)
        if not os.path.exists(os.path.join(root, rel)):
            print(f"{rel}: no such file", file=sys.stderr)
            failures += 1
            continue
        targets[rel] = os.path.realpath(os.path.join(root, rel))
    try:
        choices = resolve(sorted(set(targets.values())), db, str(root))
    except PrereqsRefused as exc:
        print(f"another session is building in this tree, so make compile-prereqs did not run "
              f"(set {IGNORE_CLAIM_ENV}=1 to run it anyway):\n{exc}", file=sys.stderr)
        return 2
    except PrereqsFailed as exc:
        print(f"make compile-prereqs failed, so no make-derived command can run:\n{exc}",
              file=sys.stderr)
        return 2

    checked = 0
    skipped = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(args.jobs, 1)) as pool:
        # map yields in submission order, so a run's report reads the same at any --jobs.
        results = pool.map(
            lambda item: check_unit(item[0], choices.get(item[1]), root, args.no_mocks), targets.items()
        )
        for outcome, line, stderr in results:
            # Flushed so a unit's stderr lands under its own line when both share a log.
            print(line, flush=True)
            if outcome == "skipped":
                skipped += 1
                continue
            checked += 1
            if outcome == "failed":
                sys.stderr.write(stderr)
                sys.stderr.flush()
                failures += 1

    print(f"summary: {checked} compiled, {skipped} skipped, {failures} failed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
