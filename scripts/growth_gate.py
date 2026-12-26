#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""What every growth gate shares (prestonbrown/helixscreen#2464): package_size.py and
runtime_cost.py measure different things and judge them by these rules.

THE KEPT NUMBERS are git notes, one "<row> <whole number>" line each, on the commit they
were measured on. A gate names its own ref. A row's name carries whatever makes two numbers
comparable (a platform, a compiler, a kind of machine), so numbers of different kinds never
meet. The baseline is searched from where the branch left origin/main: numbers kept on a
branch's own commits never answer for that branch.

THE LIMITS are a tracked file of "<row><tab><whole number>" lines, `#` for comments. A row
rises, or joins a file that has rows, only in a batch where some commit says `<Key>-ceiling: approved by Preston, <reason>`.

THE REASONS are `<Key>: +<amount> <unit>, <reason>` lines of the commit messages since the
baseline: `Memory: +500 KB, a cache of decoded thumbnails`. Growth passes up to the sum of
the amounts in its unit, and no further. MB is 1024 KB.
"""
from __future__ import annotations

import math
import os
import re
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


class CannotMeasure(Exception):
    """Something could not be measured or read: exit 2, never a verdict."""


def git(*args: str, check: bool = True, stdin: str | None = None) -> str:
    """git's output in ROOT; with check=False, "" when it fails."""
    r = subprocess.run(["git", *args], cwd=ROOT, capture_output=True, text=True, input=stdin,
                       errors="replace")
    if check and r.returncode:
        raise CannotMeasure(f"git {' '.join(args)}: {r.stderr.strip()}")
    return r.stdout if r.returncode == 0 else ""


def tree_clean() -> bool:
    """HEAD is what is in the tree, so a number measured here is HEAD's."""
    return not git("status", "--porcelain", "--untracked-files=no")


def branch_point() -> str:
    """Where HEAD left origin/main (HEAD itself on main), "" with no such history."""
    return git("merge-base", "origin/main", "HEAD", check=False).strip()


# the kept numbers

def read_note(ref: str, commit: str) -> dict[str, int]:
    text = git("notes", "--ref", ref, "show", commit, check=False)
    return {m[1]: int(m[2]) for m in re.finditer(r"^(\S.*) (\d+)$", text, re.M)}


def same_commit(measured: str) -> None:
    """Refuse numbers of another commit than HEAD, where they would be judged and kept."""
    head = git("rev-parse", "HEAD").strip()
    if measured != head:
        raise CannotMeasure(f"these numbers were measured on {measured[:10] or 'no commit'}, and "
                            f"HEAD is {head[:10]}: measure again")


def write_note(ref: str, commit: str, rows: dict[str, int]) -> None:
    """Add `rows` to the commit's numbers. Keep only numbers that passed, from a clean tree."""
    rows = {**read_note(ref, commit), **rows}
    git("notes", "--ref", ref, "add", "-f", "-F", "-", commit,
        stdin="".join(f"{k} {v}\n" for k, v in sorted(rows.items())))


def on_github() -> bool:
    return os.environ.get("GITHUB_ACTIONS") == "true"


def fetch_notes(ref: str, missing_ok: bool = False) -> None:
    """Bring origin's numbers here. A machine offline uses the ones it has, and says so. A
    GitHub runner has none, so there it is an error, and so is a ref origin does not have
    unless `missing_ok`."""
    env = {**os.environ, "GIT_TERMINAL_PROMPT": "0", "GIT_SSH_COMMAND": "ssh -oBatchMode=yes"}
    try:
        r = subprocess.run(["git", "fetch", "--no-tags", "-q", "origin", f"+{ref}:{ref}"],
                           cwd=ROOT, env=env, capture_output=True, text=True, timeout=60)
        absent = "couldn't find remote ref" in r.stderr
        if not r.returncode or (absent and (missing_ok or not on_github())):
            return
        why = f"origin has no {ref}" if absent else r.stderr.strip()
    except subprocess.TimeoutExpired:
        why = "no answer in 60 s"
    if on_github():
        raise CannotMeasure(f"could not fetch {ref} ({why}), so growth cannot be judged")
    print(f"! could not fetch {ref} ({why}); judging against the numbers already here")


def no_baseline(first_run: bool, what: str) -> None:
    """Say that growth is not judged. On GitHub it passes only as a declared first run."""
    if on_github() and not first_run:
        raise CannotMeasure(f"no kept number of {what} for an ancestor of HEAD, so growth cannot be "
                            "judged. If this is the first run ever, set the repository variable "
                            "GROWTH_GATE_FIRST_RUN to true until main has kept one")
    print(f"! no baseline: {what} was never measured on an ancestor of HEAD. Growth is not judged, "
          "only the ceilings")


def push_notes(ref: str, rows: dict[str, int]) -> None:
    """Keep `rows` on HEAD and push them, again when another workflow pushed first."""
    for _ in range(5):
        fetch_notes(ref, missing_ok=True)
        write_note(ref, "HEAD", rows)
        r = subprocess.run(["git", "push", "-q", "origin", f"{ref}:{ref}"], cwd=ROOT,
                           capture_output=True, text=True)
        if not r.returncode:
            print(f"kept {len(rows)} number(s) on {git('rev-parse', '--short', 'HEAD').strip()}")
            return
    raise CannotMeasure(f"could not push {ref}: {r.stderr.strip()}")


def noted(ref: str, start: str = "HEAD") -> list[str]:
    """`start` and its ancestors that have kept numbers, newest first."""
    have = {line.split()[1] for line in git("notes", "--ref", ref, "list", check=False).splitlines()}
    return [c for c in git("rev-list", start).splitlines() if c in have] if have else []


def baseline(ref: str, row: str) -> tuple[str, dict[str, int]]:
    """(commit, its numbers): the newest commit this branch took from origin/main whose
    numbers hold a row starting with `row`; ("", {}) when there is none. Never HEAD itself:
    a rerun on main is judged as its first run was."""
    head = git("rev-parse", "HEAD").strip()
    for commit in noted(ref, branch_point() or head):
        if commit == head:
            continue
        rows = read_note(ref, commit)
        if any(k.startswith(row) for k in rows):
            return commit, rows
    return "", {}


# the limits and the verdict

def parse_limits(text: str, name: str) -> dict[str, int]:
    out = {}
    for line in text.splitlines():
        if line.strip() and not line.startswith("#"):
            row, _, value = line.partition("\t")
            if not value.strip().isdigit():
                raise CannotMeasure(f"{name}: row '{row}' is not a whole number: '{value}'")
            out[row] = int(value)
    return out


def limits(path: str, parse=parse_limits) -> dict[str, int]:
    """The rows of a limits file, by its path in the repo."""
    return parse((ROOT / path).read_text(), path)


LISTED = 10

# "+1,200 KB, reason": the amount, its unit, and a reason after the comma
AMOUNT = re.compile(r"\+\s*(\d[\d,]*(?:\.\d+)?)\s*([A-Za-z][A-Za-z ]*?)\s*,\s*\S")


class Judge:
    """The limits file, checked for an unapproved raise since `base` (default: where the
    branch left main), and what the commits since then say: reasons[key] is every line
    after `<key>:`. `parse(text, name)` reads a file that is not row-tab-number.
    `failed` is the verdict."""

    def __init__(self, limits_path: str, keys: tuple[str, ...], base: str = "",
                 parse=parse_limits):
        self.failed = False
        self.base = base
        self.path = limits_path
        self.limit = limits(limits_path, parse)
        since = base or branch_point()
        said = git("log", "--format=%B", f"{since}..HEAD") if since else ""
        self.reasons = {k: re.findall(rf"^{k}:[ \t]*(\S.*)$", said, re.M) for k in keys}
        approved = [a for k in keys for a in re.findall(
            rf"^{k}-ceiling:[ \t]*(approved by Preston, *\S.*)$", said, re.M)]
        was = parse(git("show", f"{since}:{limits_path}", check=False), limits_path) \
            if since else {}
        for row, value in self.limit.items() if was else ():
            if row in was and value <= was[row]:
                continue
            what = f"raises {row} from {was[row]} to {value}" if row in was \
                else f"adds {row} at {value}"
            if approved:
                print(f"→ {limits_path} {what}: {'; '.join(approved)}")
            else:
                self.fail(f"{limits_path} {what} without a "
                          f"'{keys[0]}-ceiling: approved by Preston, <reason>' line in a commit.")

    def fail(self, text: str) -> None:
        self.failed = True
        print(f"✗ {text}")

    def allowed(self, key: str, unit: str) -> tuple[float, list[str]]:
        """What the `key` lines allow in `unit`, summed, and the lines that do."""
        total, lines = 0.0, []
        for line in self.reasons[key]:
            m = AMOUNT.match(line)
            if not m:
                continue
            n, its = float(m[1].replace(",", "")), m[2]
            if its == "MB":
                n, its = n * 1024, "KB"
            if its == unit:
                total += n
                lines.append(line)
        return total, lines

    def ask(self, key: str, grew: float, unit: str) -> str:
        """The line that would allow `grew`, to paste, a tenth over what is still missing."""
        have, _ = self.allowed(key, unit)
        need = (grew - have) * 1.1
        step = 10 ** max(0, len(str(int(need))) - 2)
        out = [f"    {key}: +{math.ceil(round(need / step, 6)) * step:,} {unit}, <why it is worth it>"]
        if have:
            out.append(f"      (the commits so far allow +{have:,.0f} {unit})")
        out += [f"      (`{key}: {line}` allows nothing: it names no amount)"
                for line in self.reasons[key] if not AMOUNT.match(line)]
        return "\n".join(out)

    def landings(self) -> str:
        """What came since the baseline: a red main may be several landings judged as one."""
        came = git("log", "--first-parent", "--format=    %h %s", f"{self.base}..HEAD").splitlines()
        more = [f"    and {len(came) - LISTED} more"] if len(came) > LISTED else []
        return "\n".join([f"  Judged together, since the last kept number ({self.base[:10]}):",
                          *(c[:110] for c in came[:LISTED]), *more,
                          "  When they are already on main, a follow-up commit with the line clears it."])

    def of(self, row: str) -> int:
        """The row's limit, in the file's own unit."""
        if row not in self.limit:
            raise CannotMeasure(f"{self.path} has no '{row}' row: everything measured needs one")
        return self.limit[row]
