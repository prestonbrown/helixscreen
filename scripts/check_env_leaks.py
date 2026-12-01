#!/usr/bin/env python3
# Copyright (C) 2025-2026 356C LLC
# SPDX-License-Identifier: GPL-3.0-or-later
"""Fail a test run whose cases left the process changed: an environment
variable, or the working directory.

The failure this exists to catch: a case sets a variable for its own body and
never puts it back. Every later case in the process then reads that value, and
which case runs later is the shard's choice, so the damage lands on an innocent
case under another split. The isolation listener (tests/unit/test_isolation_listener.cpp)
snapshots the environment and the working directory before each case, puts back
what the case left changed, and reports each one:
"[ISOLATION-LEAK] test "<case>" did not restore: HOME, LANG (auto-healed)".

The restore makes the cascade impossible. This gate makes the leak itself red
and names the case, wherever a suite log is read: after the shards of a sweep
(mk/tests.mk) and in the nightly's unsharded run.

No baseline. The suite was clean the day this was written (19,009 fast-tier
cases in 16 shards, no report), so every report is a new leak. A case that has
to leave a variable changed for the rest of the process does not exist: what
it wants is helix::ScopedEnv, which puts the value back when the case ends.

A log is believed only when it holds Catch2's own summary ("test cases:" or
"All tests passed"). A log without one is a run that was killed or cut short,
where a later leak went unseen: it is not trusted (exit 2), and the reports it
does hold are still printed. A report is a leak whatever its log looks like:
exit 1 whenever one was read.

The queue and thread reports of the same listener ("left N queued UpdateQueue
callback(s)", "leaked N thread(s)") are not read here: the first is
scripts/check_update_queue_leaks.py's, the second has no gate.

Usage:
    check_env_leaks.py run.log [shard-2.log ...]
    cat shard-*.log | check_env_leaks.py -

Exit: 0 clean, 1 a case left the process changed, 2 no leak and a log without
a summary.
"""

from __future__ import annotations

import argparse
import re
import sys

# One report starts its own line: the listener writes it that way, and a
# message that quotes the format is data.
VARIABLES = re.compile(
    r'^\[ISOLATION-LEAK\] test "(?P<test>.*)" did not restore(?:: (?P<names>[^()\n]*?)'
    r'| (?P<one>cwd): ".*") \(auto-healed\)', re.M)
SUMMARY = re.compile(r"^(test cases:.*|All tests passed.*)$", re.M)


def leaks_in(log: str):
    """(case, [what it left changed]) for every report in one log."""
    found = []
    for m in VARIABLES.finditer(log):
        names = [n.strip() for n in (m.group("names") or m.group("one") or "").split(",")]
        found.append((m.group("test"), [n for n in names if n]))
    return found


def read(path: str) -> str:
    if path == "-":
        return sys.stdin.read()
    with open(path, errors="replace") as f:
        return f.read()


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("logs", nargs="+", help="suite logs, - for stdin")
    args = ap.parse_args()

    leaks = []
    untrusted = []
    for path in args.logs:
        try:
            log = read(path)
        except OSError as e:
            untrusted.append(f"{path}: {e.strerror}")
            continue
        leaks += leaks_in(log)
        if not SUMMARY.search(log):
            untrusted.append(f"{path}: no Catch2 summary in the log")

    for test, names in leaks:
        print(f"   {test} left changed: {', '.join(names)}")
    if leaks:
        print(f"❌ {len(leaks)} case(s) left the process changed for later cases:")
        print("   A case puts back what it changes (helix::ScopedEnv in "
              "test_helpers/scoped_env.h), or its fixture does.")
    else:
        print("✅ Test environment leaks: no case left an environment variable or the "
              "working directory changed")
    for line in untrusted:
        print(f"❌ {line}")
    if leaks:
        return 1
    return 2 if untrusted else 0


if __name__ == "__main__":
    sys.exit(main())
