#!/usr/bin/env python3
# Copyright (C) 2025-2026 356C LLC
# SPDX-License-Identifier: GPL-3.0-or-later
"""Run the suite in random order several times and name every case that fails in some runs and not others.

THE FAILURE MODE

A case that reads state another case left, or that breaks on state another
case left. In a sweep it passes or fails by luck: the shards are cut in
declaration order, so which cases share a process depends on the case count,
and a change nowhere near the case moves its neighbours around.

THE METHOD

Catch2 shuffles before it splits into shards (measured on 3.5.1: under another
--rng-seed the same shard holds other cases), so one seed picks both the order
inside every shard and which cases share a process. Each round runs the filter
in N shards, a process each, all under `--order rand --rng-seed S`, and every
shard writes a Catch2 XML report (its stderr goes to a log beside it). From the
reports each case gets, for that round, pass, fail or no verdict: no verdict when
its shard died before it (a signal, a timeout, a cut report), which is a finding
of its own.
A case that failed in at least one round is

  flaky        it passed in another round
  every round  it failed in each round that reached it

and each failure comes with the command that runs its shard again, the same
seed, count and index, so the same cases in the same order.

WHAT IT DOES NOT SEE

A case that needs one particular neighbour it never shared a process with:
raise --runs. A case that fails on wall-clock timing fails here too, under the
same name, and is not told apart. The [slow] and hidden cases are outside the
default filter.

Usage:
    make flake-hunt                                   # where the suite runs fast
    python3 scripts/flake_hunt.py --runs 6 --seed 1000
    python3 scripts/flake_hunt.py --dry-run

Exit: 0 when no case failed and no shard died, 1 when one did, 2 when nothing
could run. Tests: tests/python/test_flake_hunt.py
"""

from __future__ import annotations

import argparse
import contextlib
import io
import json
import os
import re
import shlex
import shutil
import signal
import subprocess
import sys
import time
import xml.sax.saxutils as saxutils
from collections import defaultdict
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_test_order_dependence import parse_report  # noqa: E402

DEFAULT_BINARY = "build/bin/helix-tests"
DEFAULT_FILTER = "~[.] ~[slow]"
# The sweep's layout on the test host. A hunt anywhere uses the same count, so
# a seed means the same shards on every machine.
DEFAULT_SHARDS = 216
DEFAULT_AT_ONCE = 36
DEFAULT_RUNS = 6
SHARD_TIMEOUT = 600
# Catch2's own refusals, a bad argument for one, start here. A run's verdict
# is read from its report, never from its exit status: a failing run's is the
# number of its failed assertions.
REFUSED = 200
# What Catch2's XML reporter writes inside a case for what failed there: an
# INFO message ahead of the assertion it belongs to, an expression with what it
# came to, or a message on its own (FAIL(), an exception). The report is a
# shard's only reporter, so no other file holds these lines. A dead shard's
# report is cut anywhere, so a case's block ends at the next case or there.
CASE_BLOCK = re.compile(
    r'<TestCase name="(?P<name>[^"]*)"[^>]*>(?P<body>.*?)(?=<TestCase |</Catch2TestRun>|\Z)', re.S)
REPORT_BLOCK = re.compile(
    r'<Info filename="[^"]*" line="\d+">\n(?P<info>.*?)\n\s*</Info>'
    r'|<Expression success="false" type="(?P<kind>[^"]*)" filename="(?P<file>[^"]*)"'
    r' line="(?P<line>\d+)">\n(?P<body>.*?)</Expression>'
    r'|<(?P<alone>Failure|Exception|FatalErrorCondition) filename="(?P<where>[^"]*)"'
    r' line="(?P<at>\d+)">\n(?P<message>.*?)\n\s*</(?P=alone)>', re.S)
EXPRESSION_TEXT = re.compile(r"<(?:Original|Expanded)>\n(.*?)\n\s*</", re.S)
EXPRESSION_MESSAGE = re.compile(
    r'<(?:Failure|Exception|FatalErrorCondition) filename="[^"]*" line="\d+">\n(.*?)\n\s*</', re.S)
HOW_IT_ENDED = {"Failure": "", "Exception": "unexpected exception: ",
                "FatalErrorCondition": "fatal error condition: "}


def round_seeds(runs: int, seed: int) -> list[int]:
    """The seed of each round: the first one, then the next integers."""
    return [seed + n for n in range(runs)]


def shard_command(binary, filt, seed, count, index, report) -> list[str]:
    return [binary, filt, "--order", "rand", "--rng-seed", str(seed), "--shard-count",
            str(count), "--shard-index", str(index), "--reporter", "xml", "--out", report]


def repro_command(binary, filt, seed, count, index) -> str:
    """The command that runs one shard again: same cases, same order."""
    return " ".join(shlex.quote(a) for a in
                   shard_command(binary, filt, seed, count, index, "REPORT")[:-4])


def run_shards(jobs, at_once: int, timeout: int):
    """Run (key, argv, log path) jobs, at most @p at_once at a time, and yield
    (key, exit status, timed out) as each ends. Every child is a process group
    of its own: one that outlives the timeout, or the end of this function, is
    killed with whatever it started."""
    queue = list(jobs)
    running = []

    def stop(proc):
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except OSError:
            pass
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            pass

    def on_signal(signum, _frame):
        for proc, *_ in running:
            stop(proc)
        sys.exit(128 + signum)

    previous = {s: signal.signal(s, on_signal)
                for s in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP)}
    try:
        while queue or running:
            while queue and len(running) < at_once:
                key, argv, log_path = queue.pop(0)
                log = open(log_path, "wb")
                proc = subprocess.Popen(argv, stdout=log, stderr=subprocess.STDOUT,
                                        start_new_session=True)
                running.append([proc, key, time.monotonic(), log])
            time.sleep(0.2)
            for item in list(running):
                proc, key, started, log = item
                status = proc.poll()
                timed_out = status is None and time.monotonic() - started > timeout
                if status is None and not timed_out:
                    continue
                if timed_out:
                    stop(proc)
                    status = proc.returncode
                log.close()
                running.remove(item)
                yield key, status, timed_out
    finally:
        for proc, *_ in running:
            stop(proc)
        for sig, handler in previous.items():
            signal.signal(sig, handler)


def shard_verdicts(report):
    """({case name: passed}, whole) from one shard's Catch2 report. A report
    that is not there or does not close was cut by a dead shard: what parsed
    still counts, and whole is false."""
    if not os.path.exists(report):
        return {}, False
    try:
        with open(report, "rb") as f:
            whole = f.read()[-400:].rstrip().endswith(b"</Catch2TestRun>")
    except OSError:
        return {}, False
    # A cut report is a dead shard's, expected here: the parser's note about
    # one is for the gate that borrowed it, so it is not echoed.
    with contextlib.redirect_stderr(io.StringIO()) if not whole else contextlib.nullcontext():
        parsed = parse_report(report, strict=False)
    return {name: passed for name, (_file, passed) in parsed.items()}, whole


def shard_status(status, timed_out, verdicts, whole) -> str:
    """Why a shard's run cannot be trusted, or '' when it can."""
    if timed_out:
        return "timeout"
    if status is not None and status < 0:
        return f"signal {-status}"
    if status is not None and status >= REFUSED:
        return f"exit {status}"
    if not whole:
        return "cut report"
    if not verdicts:
        return "no cases"
    return ""


def text_lines(path) -> list[str]:
    try:
        with open(path, errors="replace") as f:
            return [line.rstrip() for line in f.readlines()]
    except OSError:
        return []


def tail(path, lines=4) -> str:
    return "\n".join(text_lines(path)[-lines:])


def unescape(text) -> str:
    return saxutils.unescape(text, {"&quot;": '"', "&apos;": "'"})


def tidy(text) -> str:
    """A report's text with the indentation it was written under dropped."""
    return "\n".join(line.strip() for line in text.strip().splitlines())


def clipped(text, lines=3, width=200) -> str:
    """@p tidy text kept to @p lines lines of @p width characters, each after
    the first indented as the report prints it, and " ..." where it was cut.
    A golden compared whole is a finding's least useful thousand lines."""
    kept = [line[:width] for line in text.splitlines()[:lines]]
    if kept and (len(text.splitlines()) > len(kept) or any(
            len(line) > width for line in text.splitlines()[:lines])):
        kept[-1] += " ..."
    return "\n   ".join(kept)


def failures_in_report(report, case, groups=2) -> list[str]:
    """The first @p groups failed assertions @p case's block of a Catch2 XML
    report holds, each as the lines the console reporter prints for it, after
    the INFO messages that lead up to it."""
    try:
        with open(report, errors="replace") as f:
            text = f.read()
    except OSError:
        return []
    block = next((m["body"] for m in CASE_BLOCK.finditer(text)
                  if unescape(m["name"]) == unescape(case)), None)
    if block is None:
        return []
    found, lead, failed = [], [], 0
    for part in REPORT_BLOCK.finditer(block):
        if part["info"] is not None:
            lead.append("info: " + clipped(tidy(part["info"])))
            continue
        if part["kind"]:
            original, expanded = (tidy(t) for t in EXPRESSION_TEXT.findall(part["body"]))
            lines = [f'{part["file"]}:{part["line"]}: FAILED:', f'{part["kind"]}( {original} )']
            if expanded != original:
                lines.append("with expansion: " + clipped(expanded))
            message = EXPRESSION_MESSAGE.search(part["body"])
            if message:
                lines.append("with message: " + clipped(tidy(message[1])))
        else:
            lines = [f'{part["where"]}:{part["at"]}: FAILED:',
                     HOW_IT_ENDED[part["alone"]] + clipped(tidy(part["message"]))]
        found += lead + lines
        lead = []
        failed += 1
        if failed == groups:
            break
    return found


def classify(results):
    """[(case, kind, failed rounds)] for every case that failed at least once,
    from {case: {round: True, False or None for no verdict}}. flaky when it
    passed in another round, else every round."""
    found = []
    for case, verdicts in results.items():
        losses = sorted(number for number, passed in verdicts.items() if passed is False)
        if losses:
            kind = "flaky" if any(p is True for p in verdicts.values()) else "every round"
            found.append((case, kind, losses))
    return sorted(found, key=lambda f: (f[1] != "flaky", f[0].lower()))


def collect_round(binary, filt, number, seed, shards, at_once, folder, timeout):
    """One round: every case's verdict and the shard that held it, the shards
    that could not be trusted, and the seconds it took."""
    folder.mkdir(parents=True, exist_ok=True)
    jobs = [(index, shard_command(binary, filt, seed, shards, index,
                                  str(folder / f"shard-{index}.xml")),
             str(folder / f"shard-{index}.log")) for index in range(shards)]
    started = time.monotonic()
    verdicts, home, dead = {}, {}, []
    for index, status, timed_out in run_shards(jobs, at_once, timeout):
        shard, whole = shard_verdicts(str(folder / f"shard-{index}.xml"))
        why = shard_status(status, timed_out, shard, whole)
        if why:
            dead.append({"shard": index, "why": why, "log": tail(jobs[index][2])})
        for case, passed in shard.items():
            verdicts[case] = passed
            home[case] = index
    return verdicts, home, dead, time.monotonic() - started


def hunt(binary, filt, runs, seed, shards, at_once, out, timeout=SHARD_TIMEOUT,
         dry_run=False):
    """Run the rounds under @p out and return the summary, or None for a dry run."""
    seeds = round_seeds(runs, seed)
    if dry_run:
        print(f"{runs} round(s), {shards} shard(s) each, seeds {seeds[0]} to {seeds[-1]}, "
              f"at most {at_once} at once")
        print("first shard of the first round:")
        print("  " + " ".join(shlex.quote(a) for a in
                               shard_command(binary, filt, seeds[0], shards, 0, "REPORT")))
        return None
    out.mkdir(parents=True, exist_ok=True)

    results = defaultdict(dict)   # case -> {round: True, False or None}
    homes = defaultdict(dict)     # case -> {round: shard index}
    summary = {"binary": binary, "filter": filt, "shards": shards, "at_once": at_once,
               "runs": runs, "rounds": [], "findings": [], "dead": []}
    for number, round_seed in enumerate(seeds, 1):
        folder = out / f"round-{number}"
        verdicts, home, dead, seconds = collect_round(binary, filt, number, round_seed,
                                                      shards, at_once, folder, timeout)
        for case, passed in verdicts.items():
            results[case][number] = passed
            homes[case][number] = home[case]
        for verdicts_of_case in results.values():
            verdicts_of_case.setdefault(number, None)
        failed = sum(1 for passed in verdicts.values() if not passed)
        summary["rounds"].append({"number": number, "seed": round_seed,
                                  "seconds": round(seconds, 1), "cases": len(verdicts),
                                  "failed": failed, "dead": dead})
        summary["dead"] += [dict(round=number, seed=round_seed, **entry) for entry in dead]
        print(f"round {number} of {runs}, seed {round_seed}: {len(verdicts)} case(s) reached, "
              f"{failed} failed, {len(dead)} shard(s) dead, {seconds:.0f} s", flush=True)
        if len(dead) == shards:
            # Nothing ran, so the binary, the filter or the arguments is wrong.
            break

    for case, kind, losses in classify(results):
        entry = {"case": case, "kind": kind, "failed": [], "passed_rounds": sum(
            1 for passed in results[case].values() if passed is True)}
        for number in losses:
            index = homes[case].get(number)
            entry["failed"].append({
                "round": number, "seed": seeds[number - 1], "shard": index,
                "repro": repro_command(binary, filt, seeds[number - 1], shards, index),
                "failure": failures_in_report(out / f"round-{number}" / f"shard-{index}.xml", case)})
        summary["findings"].append(entry)
    (out / "summary.json").write_text(json.dumps(summary, indent=1) + "\n")
    return summary


def report(summary, out) -> int:
    """Print the verdict. 0 when no case failed and no shard died."""
    rounds = summary["rounds"]
    findings = summary["findings"]
    dead = summary["dead"]
    kinds = [entry["kind"] for entry in findings]
    ran = f"{len(rounds)} of {summary['runs']} round(s)"
    if rounds:
        ran += f", {summary['shards']} shard(s) each, seeds {rounds[0]['seed']} to {rounds[-1]['seed']}"
    if len(rounds) == 1 and len(rounds[0]["dead"]) == summary["shards"]:
        print(f"\u274c flake-hunt: nothing ran ({ran}); every shard of the first round is dead, "
              "so no later round was run")
    elif findings or dead:
        print(f"\u274c flake-hunt: {ran}: {kinds.count('flaky')} flaky, "
              f"{kinds.count('every round')} failing in every round, {len(dead)} dead shard(s)")
    else:
        print(f"\u2705 flake-hunt: {ran}: no case failed, no shard died")
    print(f"   filter {summary['filter']}; reports under {out} (summary.json, "
          "round-N/shard-I.xml and .log)")
    for entry in findings:
        where = ", ".join(f"round {f['round']} (seed {f['seed']}, shard {f['shard']})"
                          for f in entry["failed"][:4])
        if len(entry["failed"]) > 4:
            where += f" and {len(entry['failed']) - 4} more"
        print(f"\n{entry['kind'].upper()}  {entry['case']}")
        print(f"   failed in {where}; passed in {entry['passed_rounds']} round(s)")
        for line in entry["failed"][0]["failure"]:
            print(f"   {line}")
        print(f"   again: {entry['failed'][0]['repro']}")
    for entry in dead:
        print(f"\nDEAD SHARD  round {entry['round']}, shard {entry['shard']}: {entry['why']}")
        if entry["log"]:
            print("   " + entry["log"].replace("\n", "\n   "))
        print("   again: " + repro_command(summary["binary"], summary["filter"], entry["seed"],
                                          summary["shards"], entry["shard"]))
    return 1 if (findings or dead) else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--binary", default=DEFAULT_BINARY)
    ap.add_argument("--filter", default=DEFAULT_FILTER)
    ap.add_argument("--runs", type=int, default=DEFAULT_RUNS)
    ap.add_argument("--seed", type=int, help="the first round's; the next rounds take the next integers")
    ap.add_argument("--shards", type=int, default=DEFAULT_SHARDS)
    ap.add_argument("--at-once", type=int, default=DEFAULT_AT_ONCE)
    ap.add_argument("--out", help="where the reports go (default build/flake-hunt/<time>)")
    ap.add_argument("--shard-timeout", type=int, default=SHARD_TIMEOUT)
    ap.add_argument("--dry-run", action="store_true")
    args = ap.parse_args()
    if args.runs < 1 or args.shards < 1 or args.at_once < 1 or args.shard_timeout < 1:
        ap.error("--runs, --shards, --at-once and --shard-timeout are each at least 1")
    if not args.dry_run and not os.access(args.binary, os.X_OK) and not shutil.which(args.binary):
        print(f"flake-hunt: no {args.binary} to run here; make test first, or run this "
              "where the suite is built")
        return 2
    seed = args.seed if args.seed is not None else int(time.time()) % 1000000
    out = Path(args.out or f"build/flake-hunt/{time.strftime('%Y%m%d-%H%M%S')}")
    summary = hunt(args.binary, args.filter, args.runs, seed, args.shards, args.at_once, out,
                   args.shard_timeout, args.dry_run)
    return 0 if summary is None else report(summary, out)


if __name__ == "__main__":
    sys.exit(main())
