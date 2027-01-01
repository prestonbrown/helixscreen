#!/usr/bin/env python3
# Copyright (C) 2025-2026 356C LLC
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Mutation gate, scoped to the diff: does any test actually detect this change?
#
# THE FAILURE MODE
#
# A test that pins an ADJACENT invariant instead of the changed line. It has
# real assertions, real expansions, and executes the changed function -- so it
# is invisible to check_vacuous_tests.py and green under line coverage. It just
# never asserts on the thing that changed. Reverting the production change
# leaves the suite green, which is the only way to see it.
#
# That experiment, run by hand, is what found 11 such changes in this tree in
# one pass. This script is that experiment as a make target.
#
# THE OPERATOR
#
# The primary mutation is REVERTING THE HUNK ITSELF, not a synthetic token edit
# (flip >= to >, negate a return). Two reasons:
#
#   - It asks the real question. A synthetic mutant asks "would a test notice
#     if this operator were different"; a hunk revert asks "would a test notice
#     if this change had not been made", which is what a reviewer needs to know.
#   - It is far cheaper. One mutant per hunk, against dozens per function for
#     token mutation, and each mutant costs a compile plus a link of a 5 GB
#     binary. Cost is the reason mutation testing does not get run; scoping it
#     to the hunks in the diff is what makes it affordable.
#
# VERDICTS, and why "uncompilable" is not a kill
#
#   killed       reverting the hunk made a suite REPORT A FAILING TEST. A test
#                detects this change. This is the outcome you want. A runner
#                exiting non-zero is not enough on its own; see INCONCLUSIVE.
#                A mutant can also HANG a suite (a reverted lock ordering can
#                self-deadlock the binary) instead of failing it, and that is
#                a detection too: the whole process group is killed at a
#                limit and reported as `killed (timeout)`. The limit is the max
#                of 60s and 5x the baseline run of the same suite -- of the same
#                Catch2 shard, for the C++ suite -- or --timeout. The baseline
#                itself is untimed: it is the measurement the limit is derived
#                from. A suite that merely outruns the limit is not a
#                detection on its own -- a machine under load can stall with
#                nothing hung -- so the mutant is
#                re-run once at twice the limit and only a second hang
#                confirms the kill; the CLEAN line names how many kills
#                were confirmed that way.
#   SURVIVED     reverting the hunk left the suite green. NO test detects this
#                change. The change shipped untested, whatever the diff's test
#                files claim.
#   INCONCLUSIVE a suite ran and nothing it produced settles the question: it
#                exited non-zero without naming a failing test, or the build
#                reported success and left the test binary untouched, so the
#                suite that reddened was running a binary this mutant is not
#                in. Never a kill and never a survivor. It leaves the hunk
#                UNPROVEN, so it makes the run incomplete.
#   uncompilable reverting the hunk does not build (it removed a declaration
#                something else needs). Reported separately and NEVER counted
#                as a kill: a compiler error proves the code is load-bearing
#                for the build, not that any test checks its behaviour. It
#                leaves the hunk UNPROVEN, so it makes the run incomplete.
#                --inside N adds evidence beside this verdict without changing it:
#                see INSIDE MUTANTS.
#   unreversible the hunk does not apply in reverse against the working tree,
#                so no mutant exists to judge. Also unproven.
#   NOT COVERED  no strategy in this script can mutate the file at all. The
#                hunk is named, counted, and makes the run INCOMPLETE. This is
#                the verdict that must never be silent: a gate that answers
#                "clean" about a file it never opened launders an unproven
#                change as a proven one, and a clean run is what the commit
#                body cites as evidence.
#   SKIPPED      the hunk moves only comments or whitespace, so reverting it
#                cannot change behaviour and no test could ever kill it.
#                Dropped before it costs a build, and kept out of the tally
#                rather than padding it with unkillable survivors.
#                --no-skip-comments mutates them anyway.
#   skipped (declaration-only)
#                every changed line of a C/C++ hunk is a declaration whose
#                revert can only fail to compile: a forward declaration, a
#                non-virtual member function or destructor declaration, an
#                access specifier, a static_assert, #pragma once. A build
#                would spend minutes to reach `uncompilable`, which judges
#                nothing; the behaviour lives in the definition, whose own
#                hunk is mutated. Never a kill. These hunks do not stop a run
#                being CLEAN, and the CLEAN line says how many were not built
#                and so are unexamined. See DECLARATION-ONLY below for the
#                exact list. --no-skip-declarations mutates them anyway.
#   EXCLUDED     scripts/untestable_paths.txt names the file, with a reason.
#                A reviewed, in-tree decision rather than an omission.
#
# SCOPE
#
# A file is worth mutating when reverting it can change something a runnable
# suite observes, which is a property of the path. COVERAGE below maps paths to
# a strategy; its DEFAULT is "not covered", so a path nobody has classified is
# reported rather than dropped. Cost follows the strategy, not the file count:
# only a compiled hunk pays for a build, and only a hunk whose strategy names a
# suite pays for that suite. The one build a build-free strategy can still pay
# for is a C++ suite binary that is not on disk, since the suite judging a
# runtime data file is itself a compiled program.
#
# THE BASE
#
# The diff base decides what the run is ABOUT, and getting it wrong is silent:
# a branch cut from a maintenance branch, measured against main, hands the run
# that whole divergence as the change under test -- dozens of foreign hunks, a
# build apiece, every verdict about somebody else's code. Most come back
# `uncompilable`, which is correctly not a kill, so the only symptom is a long
# run of verdicts that reads as a property of the change rather than of the base.
#
# scripts/diff_base.py picks it, and scripts/cov_diff.py asks the same module the
# same question. What is mutate-diff's own is the price of being wrong: the base
# is printed first with the hunk count, and an implausible count on an
# automatically chosen base stops the run instead of spending an hour proving it.
# `--base` overrides all of it and is never second-guessed.
#
# THE DELTA SINCE A PROVEN COMMIT
#
# A run that finds nothing unexamined (every mutatable hunk killed or skipped)
# records the HEAD it proved as a git note under refs/notes/mutate-proven. Only
# when its base is the fork point or itself a proven commit, so nothing before
# the base goes uncertified; only when HEAD is still the commit the hunks came
# from, the tracked tree matches it, and nothing untracked sits under tests/,
# src/ or include/. The note lists the run's NOT COVERED paths, and a run that
# starts from that proof reports them again, so a CLEAN delta cannot stand in for
# the whole branch. The next run with no --base starts from the newest proven
# commit on the branch instead of the fork point, so landing a fix mutates the
# fix rather than the whole branch again. The proof holds only while the tests
# that killed those mutants do, so a delta that removes or edits a line under
# tests/ falls back to the fork point and says why. --since <sha> names the
# proven commit by hand (it must be an ancestor of HEAD, and a commit no run
# proved is accepted but records nothing); --whole-branch ignores the record;
# --no-record writes none.
#
# SAFETY
#
# The working tree is restored by writing back bytes saved in memory -- never by
# `git checkout`/`git restore`, which would also discard unrelated uncommitted
# work. Those bytes are read ONCE, before the first mutation. Reading them per
# hunk restores to whatever is on disk at that moment, so a restore that did not
# land becomes the next hunk's baseline and rides into that hunk's verdict;
# against a single capture, every file the run may mutate is compared after each
# restore, and a mismatch stops the run instead of judging a tree the run did
# not choose.
#
# Restored files are touch(1)ed, because make compares mtimes: a byte-identical
# restore with an older mtime leaves make nothing to do and the NEXT run
# silently tests the previous mutant's binary. That the binary actually changed
# is checked as well, either side of each mutant's build, because a build with
# nothing to do leaves the previous mutant's binary under this mutant's suite.
#
# SIGINT, SIGTERM and SIGHUP all stop the run the same way, from the moment it
# starts: every child the run launched (make and its compilers, git apply, the
# suites) leads its own process group, and each group is sent SIGTERM, then
# SIGKILL after a grace period, and reaped; only then is every file the run had
# mutated written back from the captured bytes, and the process exits 128+signo
# without unwinding further. The order matters: a `git apply` still running
# after the restore would write the mutant back. A second signal during that
# shutdown is ignored rather than allowed to cut the restore short. SIGKILL
# cannot be caught, so it alone can still strand a mutant.
#
# A run whose parent exits (a harness that reaps the shell but not its children)
# is reparented, and it stops before its next hunk instead of mutating a tree
# nobody is watching. --allow-orphan keeps it going for a deliberate detach.
#
# WHERE THE TIME GOES
#
# A compiled hunk costs a build (one translation unit and a relink, seconds)
# and a run of the scoped suite, which is as slow as its slowest shard. So the
# filter is cut into SHARDS_PER_SLOT shards per process allowed at once,
# started longest-first by their baseline time as slots free up, and a
# detection in any shard stops the others. --workers N mutates N hunks at once,
# each in its own reflink copy of the tree (PARALLEL WORKERS below). Every
# make and every extra process draws from the jobserver the run inherits, so
# none of this runs on top of the machine's job budget (THE JOB BUDGET).
#
# A file's own filter takes seconds where the whole suite takes minutes, so a run
# of many files is one child run per filter, each paying a diff, a no-op build, a
# baseline and tree copies, with workers only inside a group. --pool drops all of
# that for a long range: one build and one set of copies, each filter's baseline
# once, in the tree no mutant touches, and any free worker takes the next hunk.
# --first PATTERN says which files go ahead. --auto-tests-max and
# --confirm-survivors let a stem many test files name use those files: a kill is a
# kill whichever test made it, and a mutant green there faces the whole suite
# before it reads SURVIVED.
#
# Every filter leaves [slow] cases out, for the same reason it is cut into
# shards: a mutant costs what its slowest case costs. So a line only a [slow]
# case reaches would read SURVIVED with the test that pins it one flag away. A
# mutant green under its filter is therefore asked once more of the [slow] cases
# that filter leaves out (slow_companion); only a survivor pays for them, once
# per filter for the baseline and once per mutant for the run. A companion that
# selects no case (the filter's files hold no [slow] case) asks nothing, quietly.
#
# BOUNDS
#
# A run is sized to its change and its measured build, under a hard ceiling of
# MERGE_MAX_MINUTES (2 hours). Each run keeps, in build/mutate-run-cost.json, its
# setup (run start to the first mutant starting; time at the --max-hunks prompt is
# not setup) and, per kind of hunk (catch2-filtered, catch2-whole, bats, pytest, or
# a mix), the median wall seconds one worker spent on a judged hunk, each with when
# it was measured and how many workers ran. A kind is kept once two of its hunks
# were judged. A hunk that never ran its suites (its baseline was refused) is not a
# sample, and a hunk is timed from the moment its baseline is in hand; a [slow]
# companion baseline is taken inside the first hunk that needs it, so it stays in
# that hunk's time. A run cut off before its first mutant keeps its setup as a
# lower bound, never below what was kept.
#
# Before it builds, a run prints `projection: ~Xm (setup + baselines + each kind's
# hunks x seconds, over W workers; measured <age> ago)`: the kept setup, the kept
# seconds of the per-filter baselines a pooled run still has to establish, and each
# kind's hunks shared among the workers. A kind with no recorded cost adds nothing
# and is named. A merge-path run whose projection exceeds the ceiling is refused
# (exit 2) only when every kind in it has a recorded cost: narrow it (--only,
# --tests-for), run it anyway under the cap with --ignore-projection, or lift the
# ceiling with --release. A projection past the --max-minutes actually passed prints
# one warning line. During the run, once max(4, 2 per worker) hunks are judged, one
# line says when the measured pace passes the cap and about how many hunks will be
# left. A run split into serial groups projects and records nothing; each group
# child is capped by what is left.
#
# --max-minutes (default 120, the most the merge path accepts; 0 for none, with
# --release) caps the whole run, baseline included.
# At the cap the in-flight hunk's processes are stopped, its file is restored,
# and that hunk and every one after it are reported UNEXAMINED: the run is
# INCOMPLETE, never CLEAN, and the list says exactly what is left for a rerun
# (--since the last proven commit, or --only).
#
# Each filter's baseline time is kept in build/mutate-baseline-secs.json, and a
# baseline the deadline cut off is kept as a lower bound. A baseline whose kept
# time is more than what is left of --max-minutes is not started: its hunks are
# reported UNEXAMINED (unjudged in a pool) at once, so the fallback filter of a
# large batch cannot spend the whole cap before any mutant runs. Catch2 times are
# kept per --shards. A refusal marks its entry, and the next run measures that
# baseline again, so a time taken under load costs one refused run.
#
# EXIT CODES
#
#   0  every changed hunk was examined and every mutant was killed
#   1  at least one hunk SURVIVED
#   2  the harness could not produce a verdict: the baseline build failed, a
#      baseline suite is red (which would make every mutant read as killed), a
#      baseline suite could not report at all, the C++ suite has no binary and a
#      build did not leave one, or a file the run may mutate stopped matching
#      the tree the run started from
#   3  nothing survived, but the run did not examine the whole change -- an
#      uncovered path, a hunk deferred by --only/--limit, a hunk left unexamined
#      by --max-minutes or by the parent exiting, or a hunk whose suite exited
#      without a verdict
#      (--allow-incomplete downgrades this to 0 once a human has read why)
#   4  refused to start: the automatically chosen base yields more hunks than
#      --max-hunks, and nothing confirmed it. Not a verdict; nothing ran.
#
# Usage:
#   python3 scripts/mutate_diff.py --list-only          # what would be mutated
#   python3 scripts/mutate_diff.py                      # full run vs merge-base
#   python3 scripts/mutate_diff.py --tests "[ams]"      # scope the suite
#   python3 scripts/mutate_diff.py --base origin/release/1.0
#   python3 scripts/mutate_diff.py --since <proven-sha>  # only what changed since
#   python3 scripts/mutate_diff.py --whole-branch       # ignore the proven record
#   make mutate-diff

import argparse
import contextlib
import copy
import io
import json
import math
import os
import re
import select
import shutil
import signal
import stat
import statistics
import subprocess
import sys
import tempfile
import threading
import time
from fnmatch import fnmatch
from pathlib import Path

# The diff base is the same question scripts/cov_diff.py asks, and two
# hand-written copies of one rule agree by convention until they silently do
# not. scripts/diff_base.py is the single answer, and a fixture that copies this
# script has to copy that module beside it.
sys.path.insert(0, str(Path(__file__).resolve().parent))
from diff_base import base_line, resolve_base, short_sha  # noqa: E402

HUNK_RE = re.compile(r'^@@ -(\d+)(?:,\d+)? \+(\d+)(?:,(\d+))? @@')
RAW_RE = re.compile(r'^:(\d+) (\d+) [0-9a-f]+ [0-9a-f]+ (\w)\d*$')

_C_ESCAPES = {'a': 7, 'b': 8, 't': 9, 'n': 10, 'v': 11, 'f': 12, 'r': 13, '"': 34, '\\': 92}


def git_unquote(name):
    """A path as git prints it, with its C-style quoting undone.

    Git wraps a name holding a double quote, a backslash or a control byte (and,
    without core.quotePath=false, any non-ASCII byte) in double quotes, writing
    those bytes as `\\"`, `\\t` or octal `\\303\\251`. A bare name is returned as is.
    """
    if not name.startswith('"'):
        return name
    out, i = bytearray(), 1
    while i < len(name) and name[i] != '"':
        if name[i] == '\\' and i + 1 < len(name):
            nxt = name[i + 1]
            if nxt in '01234567':
                out.append(int(name[i + 1:i + 4], 8) & 0xFF)
                i += 4
                continue
            out.append(_C_ESCAPES.get(nxt, ord(nxt)))
            i += 2
            continue
        out += name[i].encode('utf-8', 'surrogateescape')
        i += 1
    return out.decode('utf-8', 'surrogateescape')


def patch_side(line):
    """(name, path) from a `--- a/X` or `+++ b/X` header line.

    `name` is the token exactly as git wrote it, quotes and prefix included;
    `path` is the real file name, or None for /dev/null. Git ends the line with
    a tab when the name holds a space; a name with a real tab in it is quoted.
    """
    name = line[4:].rstrip('\n')
    if name.endswith('\t'):
        name = name[:-1]
    if name == '/dev/null':
        return name, None
    return name, git_unquote(name)[2:]

# Files the suite physically cannot execute (no headless GL, no device). Shared
# with scripts/cov_diff.py so both tools agree on what is un-judgeable rather
# than each reporting it as a different kind of debt.
UNTESTABLE_LIST = 'scripts/untestable_paths.txt'

# STRATEGIES
#
# `build` is whether the mutant needs `make test-build` before a suite can see
# it. Only code compiled into a binary does. ui_xml/ and assets/config/ are read
# off the source tree at run time on a path relative to the process working
# directory, which is the repo root for both `make full-test-run` and this script, so
# a reverted XML attribute or JSON value is live on the next suite run with no
# build at all. That is what makes widening the scope affordable.
#
# `suites` names which suites can see this kind of file. A hunk pays only for
# the suites its own strategy lists, and the baseline is established only for
# the suites some hunk will actually use.
STRATEGIES = {
    'cxx':     {'build': True,  'suites': ('catch2',)},
    'data':    {'build': False, 'suites': ('catch2',)},
    'tooling': {'build': False, 'suites': ('bats', 'pytest')},
}

# (glob, strategy). First match wins. `*` crosses `/`, so `src/*` is the whole
# subtree. Order matters where subtrees overlap.
COVERAGE = (
    ('src/*',                'cxx'),
    ('include/*',            'cxx'),
    ('ui_xml/*.xml',         'data'),
    ('assets/config/*.json', 'data'),
    ('scripts/*.py',         'tooling'),
    ('scripts/*.sh',         'tooling'),
    ('scripts/*.bash',       'tooling'),
)

# Generated from other tracked sources. A mutant here reverts output its
# generator would write back; the change worth mutating is in the source it was
# generated from, and the regeneration gates pin the two together. Checked
# before COVERAGE, which would otherwise claim them as code.
GENERATED = (
    ('src/generated/*', 'generated output; mutate the source it is generated from'),
    ('ui_xml/translations/*', 'generated from translations/*.yml by generate_translations.py'),
)

# Content no mutant can judge: nothing executes it, or reverting it only swaps
# a string or a picture that the translation gates and screenshots look at. Named
# in the report and does not make the run incomplete. The bar is "there is no
# logic here", not "testing it would be awkward" -- anything else a program reads
# belongs in COVERAGE or in the not-covered default, where it stays visible.
NON_BEHAVIOURAL = (
    ('docs/*',           'documentation'),
    ('*.md',             'documentation'),
    ('LICENSE',          'project metadata'),
    ('COPYRIGHT',        'project metadata'),
    ('CONTRIBUTORS.txt', 'project metadata'),
    ('.gitignore',       'project metadata'),
    ('.gitattributes',   'project metadata'),
    ('translations/*',   'locale strings; the translation gates pin them'),
    ('assets/images/*',  'picture data'),
)

# Not covered, with a reason worth stating instead of the generic one. These
# still make a run incomplete: a stated reason is an explanation, not coverage.
UNMUTATABLE = (
    ('tests/*',        'a test is proven by mutating the code it pins, not by reverting itself'),
    ('lib/*',          'vendored or submodule code; a superproject diff carries no hunks for it'),
    ('patches/*',      'a patch against vendored code; the build applies the stack as a whole'),
    ('android/gradlew', 'the Gradle wrapper, which Gradle generates'),
)

# A shell script outside scripts/ (the plugin's installers, platform hooks, git
# hooks, scripts/helix-claim) takes the tooling strategy: a `.sh` or `.bash` file,
# or an extensionless one whose first line runs a shell. Checked after the rules
# above, so tests/, lib/ and patches/ keep their own verdicts.
SHELL_SUFFIXES = ('.sh', '.bash')
SHELL_SHEBANG = re.compile(rb'#!\s*\S*/(?:env\s+)?(?:ba|da|k|z)?sh\b')


def is_shell_script(path, root):
    """A shell script by name, or, with @p root, by the shebang of an extensionless file."""
    name = path.rsplit('/', 1)[-1]
    if name.endswith(SHELL_SUFFIXES):
        return True
    if root is None or '.' in name:
        return False
    try:
        with open(Path(root) / path, 'rb') as f:
            first = f.readline(128)
    except OSError:
        return False
    return SHELL_SHEBANG.match(first) is not None
DEFAULT_REASON = 'no mutation strategy covers this path'
# A run on the merge path. A longer run is a release check (--release).
# The most a merge-path run may take: --max-minutes defaults to it and may not
# exceed it. A run is sized to its change and measured build (projection_secs), and
# one that would not fit under this is refused before it builds.
MERGE_MAX_MINUTES = 120
GITLINK_REASON = 'a submodule pointer; run the gate inside the submodule'


def load_untestable(root):
    """[(path prefix, reason)] the tools must not judge."""
    out = []
    f = root / UNTESTABLE_LIST
    if not f.is_file():
        return out
    for line in f.read_text(errors='replace').splitlines():
        line = line.strip()
        if not line or line.startswith('#'):
            continue
        path, _, reason = line.partition('#')
        if path.strip():
            out.append((path.strip(), reason.strip()))
    return out


def classify(path, is_gitlink, root=None):
    """('mutate', strategy) | ('inert', reason) | ('uncovered', reason).

    The default is 'uncovered'. Every other outcome has to be claimed by a rule,
    which is what keeps a path nobody thought about out of a clean result.
    @p root, when given, lets an extensionless file be read for its shebang.
    """
    if is_gitlink:
        return 'uncovered', GITLINK_REASON
    for pattern, reason in GENERATED:
        if fnmatch(path, pattern):
            return 'inert', reason
    for pattern, strategy in COVERAGE:
        if fnmatch(path, pattern):
            return 'mutate', strategy
    for pattern, reason in NON_BEHAVIOURAL:
        if fnmatch(path, pattern):
            return 'inert', reason
    for pattern, reason in UNMUTATABLE:
        if fnmatch(path, pattern):
            return 'uncovered', reason
    if is_shell_script(path, root):
        return 'mutate', 'tooling'
    return 'uncovered', DEFAULT_REASON


def run(cmd, cwd, capture=True, timeout=None):
    return subprocess.run(cmd, cwd=cwd, timeout=timeout,
                          stdout=subprocess.PIPE if capture else None,
                          stderr=subprocess.STDOUT if capture else None,
                          # Same reason as run_tests(): a compiler echoing a source
                          # line, or a tool quoting one, can carry a byte that is not
                          # UTF-8, and a strict decode loses the whole run to it.
                          text=True, errors='replace')


def git_toplevel():
    """The worktree root, or None when the cwd is not inside a git repository."""
    r = run(['git', 'rev-parse', '--show-toplevel'], cwd='.')
    if r.returncode != 0 or not r.stdout.strip():
        return None
    return Path(r.stdout.strip())


def repo_root():
    root = git_toplevel()
    if root is None:
        sys.exit('not a git repository')
    return root


def default_log_path():
    """Run log named for the worktree it is run from.

    Every verdict, every suite's stdout and the diagnostics that quote this path
    go into one file opened with 'w'. A path shared between worktrees is
    truncated and then interleaved by whichever run starts next, and the
    per-hunk attribution the gate exists to produce is exactly what is lost --
    an inline SURVIVED beside a final-summary killed for the same hunk. Two runs
    in the SAME tree still share this path; they already cannot coexist, because
    they fight over the tree and the test binary.
    """
    root = git_toplevel()
    if root is None:
        return '/tmp/mutate-diff.log'
    return f'/tmp/mutate-diff-{root.name}.log'


def rotate_log(path):
    """Keep the last run's log beside the new one, as <path>.prev.

    A verdict is disputed after the run that produced it has ended, and this
    file is the only record of the output behind it. Opened 'w' with nothing
    kept, the next run is the one thing that has to happen for that record to be
    gone.
    """
    previous = Path(path)
    if previous.is_file():
        try:
            previous.replace(str(previous) + '.prev')
        except OSError:
            pass          # an unwritable directory costs the archive, not the run


def select_only(hunks, only_args):
    """The hunks whose file path contains any --only pattern.

    Each --only value may itself list several patterns separated by commas.
    """
    patterns = split_patterns(only_args)
    return [h for h in hunks if any(p in h['file'] for p in patterns)]


def split_patterns(args_):
    """The patterns of a repeatable, comma-separated option."""
    return [p.strip() for arg in args_ or () for p in arg.split(',') if p.strip()]


def first_rank(path, patterns):
    """The index of the first --first pattern `path` contains, else past them all."""
    return next((i for i, p in enumerate(patterns) if p in path), len(patterns))


# A mutant of a header recompiles every includer: about half a second of wall
# clock per includer at -j36, and a range's headers run from a dozen includers to
# thousands. Past this many, a hunk waits for every other hunk in the run.
HEADER_COSTLY_INCLUDERS = 100


def header_fanout(root):
    """{header path: translation units whose dependency file names it} from build/."""
    counts, prefix = {}, f'{root}/'
    name = re.compile(r'(?:^|\s)(?:' + re.escape(prefix) + r')?(include/[\w/.+-]+)')
    for dirpath, _dirs, names in os.walk(root / 'build'):
        for n in names:
            if not n.endswith('.d'):
                continue
            try:
                text = Path(dirpath, n).read_text(errors='replace')
            except OSError:
                continue
            for header in set(name.findall(text)):
                counts[header] = counts.get(header, 0) + 1
    return counts


# How much of its suites a hunk's filter runs: its own tests, all of Catch2, or
# all of bats and pytest. A run cut short by its cap has then judged the most.
SCOPE_NARROW, SCOPE_WHOLE_CATCH2, SCOPE_WHOLE_SCRIPTS = 0, 1, 2


def filter_scope(key, default_key, is_compiled):
    """Which SCOPE_* a group key is, given the defaults it falls back to."""
    filt, shell, python = key
    default_filter, default_shell, default_python = default_key
    if not is_compiled:
        whole = (shell and shell == default_shell) or (python and python == default_python)
        return SCOPE_WHOLE_SCRIPTS if whole else SCOPE_NARROW
    return SCOPE_WHOLE_CATCH2 if filt == default_filter else SCOPE_NARROW


# PER-FILE TEST FILTERS
#
# One filter for the whole run makes every hunk pay for the union of every
# file's tests, which is most of what a run costs. Each changed file gets its
# own: an explicit --tests-for GLOB=FILTER first, else the test files that reach
# it (Catch2's [#<test file>] tags): those naming its stem, the header a source
# implements, or that header's class (reach_names); a data file also by the tests
# reaching the sources DATA_CONSUMERS_MAP says read it; plus the cases elsewhere
# carrying a tag those files own (owned_tags). Else --tests. Hunks sharing a
# filter run together, as one child run each, so each filter gets the baseline
# its shard timings are measured from.
# A stem more test files name than this is a common word, not a file's own tests.
AUTO_TESTS_MAX_FILES = 12
# The tests reaching a class through its header or name: a class's own state
# is reached by under two dozen test files, while the mock client (~290) or the
# AMS backend base (~80) is reached by so much of the suite that it runs whole.
AUTO_TESTS_MAX_REACHED = 40
# The why of a filter auto_tests_filter chose.
AUTO_TESTS_WHY = 'test files reaching it'
# Data file glob -> the sources that read it, with the text proving they do.
DATA_CONSUMERS_MAP = 'scripts/mutate_data_consumers.tsv'


def parse_data_consumers(text):
    """[(glob, source, evidence, names)] from the consumer map's text; ValueError
    on a row without glob, source and evidence. `names` is the optional fourth
    field split on commas, () when absent."""
    out = []
    for n, line in enumerate(text.splitlines(), 1):
        if not line.strip() or line.lstrip().startswith('#'):
            continue
        fields = [f.strip() for f in line.split('\t')]
        if len(fields) not in (3, 4) or not all(fields):
            raise ValueError(f'{DATA_CONSUMERS_MAP}:{n}: expected '
                             'glob<TAB>source<TAB>evidence[<TAB>names]')
        names = tuple(x.strip() for x in fields[3].split(',') if x.strip()) \
            if len(fields) == 4 else ()
        out.append((fields[0], fields[1], fields[2], names))
    return out


def load_data_consumers(root):
    """The consumer map's rows, or [] when the repo has none."""
    f = root / DATA_CONSUMERS_MAP
    return parse_data_consumers(f.read_text(errors='replace')) if f.is_file() else []


def data_consumers(path, rows):
    """The sources whose reach_names judge `path`: those of its rows that name no
    reach of their own, in map order."""
    out = []
    for glob, source, _evidence, names in rows:
        if fnmatch(path, glob) and not names and source not in out:
            out.append(source)
    return out


def data_names(path, rows):
    """The words `path`'s rows name in place of their source's reach_names: a
    loader narrower than the file that holds it."""
    out = []
    for glob, _source, _evidence, names in rows:
        if fnmatch(path, glob):
            out += [n for n in names if n not in out]
    return out


def parse_tests_for(specs):
    """[(glob, filter)] from GLOB=FILTER strings; ValueError names a bad one."""
    out = []
    for spec in specs or ():
        glob, sep, filt = spec.partition('=')
        if not sep or not glob.strip() or not filt.strip():
            raise ValueError(f'--tests-for {spec!r}: expected GLOB=FILTER')
        out.append((glob.strip(), filt.strip()))
    return out


def read_or_empty(path):
    """A file's text, or '' when it cannot be read."""
    try:
        return path.read_text(errors='replace')
    except OSError:
        return ''


def _test_sources(root):
    """{test file stem: text} for the C++ unit tests."""
    out = {}
    for f in sorted((root / 'tests' / 'unit').rglob('test_*.cpp')):
        try:
            out[f.stem] = f.read_text(errors='replace')
        except OSError:
            continue
    return out


_QUOTED_INCLUDE = re.compile(r'^\s*#\s*include\s*"([^"]+)"', re.M)


def reach_names(path, source_text=''):
    """The words a test that reaches `path` names: its stem, and for a source file
    the header it implements and that header's class.

    A source implements the included header whose stem is its own or a `_`-prefix
    of it (the longest), so `foo_bar.cpp` split out of `foo.h`'s class is reached
    through `foo.h` by tests that never name `foo_bar`. The class is the header
    stem in CamelCase (`foo_bar` -> `FooBar`), counted only when the source
    defines a member of it (`FooBar::`), since tests reach a class by its name.
    """
    stem = path.rsplit('/', 1)[-1].rsplit('.', 1)[0]
    names = [stem]
    if path.endswith(HEADER_SUFFIXES) or not source_text:
        return names
    implemented = ''
    for inc in _QUOTED_INCLUDE.findall(source_text):
        h = inc.rsplit('/', 1)[-1].rsplit('.', 1)[0]
        if (h == stem or stem.startswith(h + '_')) and len(h) > len(implemented):
            implemented = h
    if not implemented:
        return names
    if implemented != stem:
        names.append(implemented)
    cls = ''.join(part[:1].upper() + part[1:] for part in implemented.split('_'))
    if re.search(r'(?<![A-Za-z0-9_])' + re.escape(cls) + r'\s*::', source_text):
        names.append(cls)
    return names


def auto_tests_filter(path, test_sources, max_files=AUTO_TESTS_MAX_FILES, source_text='',
                      consumers=(), extra_names=()):
    """`[#test_a]~[.]~[slow],...` for the test files naming any of `path`'s
    reach_names, those of a `consumers` (source, text) pair that reads it, or one
    of `extra_names`, or ''.

    Each name is matched as a whole word, so `foo` finds `foo.h`, `"foo"` and
    `foo_modal` callers' includes but not `foobar`. Names under four characters
    say nothing and are skipped. A stem more than `max_files` files name is a
    common word: the answer is '', unless consumers or extra_names give a reach,
    which then stands alone. The header and class a source implements
    may bring the total up to AUTO_TESTS_MAX_REACHED (or `max_files`, if larger);
    past that the answer is '' too: a filter missing some of the file's tests
    reports their kills as survivors, so the whole --tests judges it instead.
    """
    names = reach_names(path, source_text)
    for source, text in consumers:
        names += [n for n in reach_names(source, text) if n not in names]
    names += [n for n in extra_names if n not in names]
    hits = set()
    for i, name in enumerate(names):
        if len(name) < 4:
            continue
        word = re.compile(r'(?<![A-Za-z0-9_])' + re.escape(name) + r'(?![A-Za-z0-9_])')
        hits.update(t for t, text in test_sources.items() if word.search(text))
        if i == 0 and len(hits) > max_files:
            if not (consumers or extra_names):
                return ''
            # The map's declared reach is the evidence a common stem is not.
            hits = set()
    if not hits or len(hits) > max(max_files, AUTO_TESTS_MAX_REACHED):
        return ''
    # A required term makes Catch2 consider hidden cases too, so each term carries
    # the exclusions --tests' default has: [.] and [slow] stay out.
    return ','.join([f'[#{name}]~[.]~[slow]' for name in sorted(hits)]
                    + [f'[{tag}]~[.]~[slow]' for tag in owned_tags(hits, test_sources)])


def slow_companion(filt):
    """The [slow] cases a Catch2 filter leaves out, as a filter of their own.

    Every spec of `filt` that excludes [slow] comes back requiring it, so the
    companion selects exactly the cases the filter dropped and nothing it ran. A
    spec that does not exclude [slow] is left out of the companion, whether it
    requires [slow] or never names it: its slow cases already judged the
    mutant. '' when no spec excludes [slow].
    """
    return ','.join(spec.strip().replace('~[slow]', '[slow]')
                   for spec in re.split(r'(?<!\\),', filt) if '~[slow]' in spec)


def establish_slow_companion(root, args, needed, log):
    """() -> the Suites of the [slow] cases `args.tests` leaves out, in whatever
    tree asks; None when the run has no C++ suite, when the filter leaves none
    out, or when their baseline cannot judge (named on stdout, since a survivor
    then reads as it did before).
    """
    filt = slow_companion(args.tests)
    if not filt or 'catch2' not in needed:
        return None
    slow_args = copy.copy(args)
    slow_args.tests = filt
    slow = Suites(root, slow_args, log)
    try:
        establish_baseline(slow, {'catch2'})
    except NoCasesMatch:
        return None              # the filter's files hold no [slow] case: nothing to ask
    except BaselineRefused as e:
        print(f'  [slow] cases not judged: {e}', flush=True)
        return None
    return lambda tree_root, log: slow.for_tree(tree_root, log)


# TEST_CASE("name", "[tags]") and TEST_CASE_METHOD(Fixture, "name", "[tags]"): the
# tags string of each case. Adjacent string literals are not joined; no case
# here splits its tags across two.
_CASE_TAGS = re.compile(
    r'\b(?:TEST_CASE|TEST_CASE_METHOD|TEMPLATE_TEST_CASE)\s*\(\s*(?:[A-Za-z_][\w:<>]*\s*,\s*)?'
    r'"(?:[^"\\]|\\.)*"\s*,\s*"([^"]*)"')
# A tag whose cases the selected files hold at least this share of is about the
# code those files test, so its cases elsewhere reach that code too.
OWNED_TAG_SHARE = 2 / 3
# A tag in more unselected files than this is a theme, not one behaviour.
OWNED_TAG_MAX_OTHER_FILES = 3


def case_tags(test_sources):
    """{test file stem: {tag: number of cases carrying it}}, hidden and special
    tags ([.], [!...], [#...], [@...], [slow]) left out. About 0.3s for the suite."""
    out = {}
    for stem, text in test_sources.items():
        counts = {}
        for tags in _CASE_TAGS.findall(text):
            for tag in set(re.findall(r'\[([^\]]+)\]', tags)):
                if tag[0] not in '.!#@' and tag != 'slow':
                    counts[tag] = counts.get(tag, 0) + 1
        out[stem] = counts
    return out


def owned_tags(selected, test_sources):
    """The tags the `selected` test files own whose cases also sit in others, sorted.

    A test reaching the code through a header it shares with the whole suite
    names none of the file's words, but its case often carries the tag of the
    behaviour the selected files pin: [remap-restart] in a session-wiring test.
    A tag counts when the selected files hold at least OWNED_TAG_SHARE of its
    cases and no more than OWNED_TAG_MAX_OTHER_FILES other files carry it.
    """
    tags = case_tags(test_sources)
    inside = {}
    for stem in selected:
        for tag, n in tags.get(stem, {}).items():
            inside[tag] = inside.get(tag, 0) + n
    owned = []
    for tag, n in inside.items():
        others = [counts[tag] for stem, counts in tags.items()
                  if stem not in selected and tag in counts]
        if others and len(others) <= OWNED_TAG_MAX_OTHER_FILES \
                and n >= OWNED_TAG_SHARE * (n + sum(others)):
            owned.append(tag)
    return sorted(owned)


def suite_paths(spec):
    """The paths a --shell-tests / --python-tests value names (comma-separated)."""
    return [p for p in (x.strip() for x in (spec or '').split(',')) if p]


def _script_test_sources(root, sub, pattern):
    """{repo-relative path: text} for one script suite's test files."""
    out = {}
    for f in sorted((root / sub).glob(pattern)):
        try:
            out[f'{sub}/{f.name}'] = f.read_text(errors='replace')
        except OSError:
            continue
    return out


def auto_script_tests(path, sources):
    """The test files naming a script, as a sorted list, or [] for none.

    A script is named by its file name (`phase2.sh`, `mutate_diff.py`); a Python
    module also by its import stem (`mutate_diff`). Matched as a whole word, so
    `jobs.sh` does not find `myjobs.sh`. An import stem more than
    AUTO_TESTS_MAX_FILES files name is a common word and is ignored; a file name
    is never too common.
    """
    name = path.rsplit('/', 1)[-1]
    stem = name.rsplit('.', 1)[0]
    edge = r'A-Za-z0-9_.\-'

    def naming(word):
        r = re.compile(rf'(?<![{edge}]){re.escape(word)}(?![{edge}])')
        return {f for f, text in sources.items() if r.search(text)}

    # The file name, extension included, names that script and nothing else, so
    # every file using it is its test however many there are.
    hits = naming(name)
    if name.endswith('.py') and len(stem) >= 4:
        by_stem = naming(stem)
        if len(by_stem) <= AUTO_TESTS_MAX_FILES:
            hits |= by_stem
    return sorted(hits)


def script_tests_for(path, auto, shell_sources, python_sources, shell_default, python_default):
    """(shell spec, python spec, why) for a script. An empty spec skips that suite;
    a script no test file names keeps both whole suites."""
    if auto:
        bats = auto_script_tests(path, shell_sources)
        pys = auto_script_tests(path, python_sources)
        if bats or pys:
            return ','.join(bats), ','.join(pys), 'test files naming it'
    return shell_default, python_default, 'the whole bats and pytest suites'


def filter_for(path, tests_for, auto, test_sources, default, max_files=AUTO_TESTS_MAX_FILES,
               source_text='', consumers=(), extra_names=()):
    """(filter, why) for one changed file, whose text is `source_text`, read by
    the `consumers` (source, text) pairs."""
    for glob, filt in tests_for:
        if fnmatch(path, glob):
            return filt, f'--tests-for {glob}'
    if auto:
        filt = auto_tests_filter(path, test_sources, max_files, source_text, consumers,
                                 extra_names)
        if filt:
            return filt, AUTO_TESTS_WHY
    return default, '--tests'


def group_by_filter(paths, filter_of):
    """[(filter, [paths])] in first-seen order of the filters."""
    groups = {}
    for path in paths:
        groups.setdefault(filter_of[path], [])
        if path not in groups[filter_of[path]]:
            groups[filter_of[path]].append(path)
    return list(groups.items())


# Pytest runs with -x, so each baseline pass names at most one more failure;
# a suite this red is broken, not environment-dependent.
MAX_BASELINE_RED_PASSES = 25


def adopt_baseline_reds(suites, suite):
    """Record a script suite's baseline-red cases and re-run until it is green.

    Inside the test container some bats and pytest cases fail on the environment
    alone (root, no jobpool, no shellcheck). They can neither detect nor miss a
    mutant, so they are set aside by name and every other case judges. Returns the
    suite's state once they are: GREEN, or DETECTED/INCONCLUSIVE when it never
    settles. Catch2 is never adopted by name: establish_baseline asks it twice.
    """
    for _ in range(MAX_BASELINE_RED_PASSES):
        text = suites.last_output
        reds = failing_tests(suite, text)
        new = reds - suites.known_red.get(suite, set())
        if not new:
            return DETECTED
        suites.known_red.setdefault(suite, set()).update(new)
        state, _ = suites.run(suite)
        if state != DETECTED or RUN_STATE.out_of_time:
            names = sorted(suites.known_red[suite])
            shown = ', '.join(names[:8]) + (f' (+{len(names) - 8} more)' if len(names) > 8 else '')
            print(f'  {suite}: {len(names)} case(s) red at baseline here, set aside '
                  f'(they cannot judge a mutant): {shown}')
            return state
    return DETECTED


def describe_key(key):
    """One line naming what a group runs: its Catch2 filter and script test files."""
    filt, shell, python = key
    scripts = ' + '.join(x for x in (shell, python) if x)
    return f'{filt} | {scripts}' if scripts else filt


def combine_exits(codes):
    """One exit status for a run made of child runs: the worst of them.

    Survivors (1) outrank everything, then an error (2, 4, or a signal's
    128+n), then incomplete (3), then clean (0).
    """
    if 1 in codes:
        return 1
    errors = [c for c in codes if c not in (0, 1, 3)]
    if errors:
        return errors[0]
    return 3 if 3 in codes else 0


def changed_files(root, base):
    """[(path, is_gitlink)] for the whole diff.

    Read from `git diff --raw` rather than from the hunks, so a file the text
    diff has nothing to say about -- a binary asset, a submodule pointer, a mode
    change -- still reaches the report instead of vanishing between the two.
    `-z` hands every path over unquoted, each in its own NUL-separated field.
    """
    # Files: base against the working tree, so uncommitted edits count, but
    # with submodules ignored: git refuses a submodule path that is a symlink
    # in the working tree, which is how .githooks/pre-push's throwaway checkout
    # carries lib/. Submodule pointers: base against the working tree, so a
    # bump not yet staged counts; where git refuses that (the symlinked lib/),
    # base against HEAD, which never reads the working tree.
    seen = {}
    for args, gitlinks_only, fallback in ((['--ignore-submodules=all', base], False, None),
                                          ([base], True, [base, 'HEAD'])):
        r = run(['git', 'diff', '--raw', '-z', *args], cwd=root)
        if r.returncode != 0 and fallback:
            r = run(['git', 'diff', '--raw', '-z', *fallback], cwd=root)
        if r.returncode != 0:
            sys.exit(f'git diff --raw failed:\n{r.stdout}')
        fields, i = r.stdout.split('\0'), 0
        while i < len(fields):
            m = RAW_RE.match(fields[i])
            if not m:
                i += 1
                continue
            old_mode, new_mode, status = m.groups()
            npaths = 2 if status in 'RC' else 1
            path = fields[i + npaths]               # rename: destination is what exists now
            gitlink = '160000' in (old_mode, new_mode)
            if gitlink or not gitlinks_only:
                seen.setdefault(path, gitlink)
            i += 1 + npaths
    return list(seen.items())


def collect_hunks(root, base):
    """Split the diff into one reversible single-hunk patch per hunk.

    Each patch carries the original file headers plus exactly one @@ block, so
    `git apply -R` can undo that hunk alone while its siblings stay applied.
    The diff is taken over the WHOLE tree; what may be mutated is decided by
    classify(), which reports what it declines rather than filtering it away.

    A hunk is reverted in place, in the file as it exists now (in_place_header).
    `old_file` is where its pre-image lived at `base`, which differs from
    `file` only for a rename or copy. Both come from the `---`/`+++` lines,
    unquoted: the `diff --git a/X b/Y` line cannot be split reliably when a
    name holds ` b/` itself.
    """
    r = run(['git', '-c', 'core.quotePath=false', 'diff', '-U3', '--ignore-submodules=all', base],
            cwd=root)
    if r.returncode != 0:
        sys.exit(f'git diff failed:\n{r.stdout}')
    hunks, path, old_path, current, hdr_lines = [], None, None, None, []

    def flush():
        if (path or old_path) and current:
            hunks.append({'file': path or old_path, 'old_file': old_path or path,
                          'line': current['line'],
                          'old_line': current['old_line'],
                          'body': list(current['body']),
                          'patch': ''.join(in_place_header(hdr_lines) + current['body'])})

    for line in r.stdout.splitlines(keepends=True):
        if line.startswith('diff --git '):
            flush()
            current, old_path = None, None
            hdr_lines, path = [line], None
        elif current is None and line.startswith(('--- ', '+++ ')):
            side = patch_side(line)[1]
            if line.startswith('--- '):
                old_path = side
            else:
                path = side
            hdr_lines.append(line)
        elif current is None and (line.startswith(('index ',
                                                   'old mode', 'new mode',
                                                   'similarity', 'dissimilarity',
                                                   'rename ', 'copy ',
                                                   'new file', 'deleted file'))):
            hdr_lines.append(line)
        elif line.startswith('@@'):
            flush()
            m = HUNK_RE.match(line)
            current = {'old_line': int(m.group(1)) if m else 0,
                       'line': int(m.group(2)) if m else 0, 'body': [line]}
        elif current is not None:
            current['body'].append(line)
    flush()
    return hunks


# Headers that make `git apply -R` do more than undo the hunk's lines: it would
# move a renamed file back to its old path, or chmod the file, and restoring the
# bytes at the current path puts back neither. The mutant is the edit; a rename
# or mode change on its own is a compile-only question no suite answers.
_NOT_IN_PLACE = ('old mode ', 'new mode ', 'similarity index ', 'dissimilarity index ',
                 'rename from ', 'rename to ', 'copy from ', 'copy to ')


def in_place_header(hdr_lines):
    """A file header whose reversal touches only the file at its current path."""
    out = []
    for line in hdr_lines:
        if line.startswith(_NOT_IN_PLACE):
            continue
        if line.startswith('index '):
            # `index a..b 100644`: the mode suffix belongs to a mode change too.
            line = ' '.join(line.split()[:2]) + '\n'
        out.append(line)
    plus = next((ln for ln in out if ln.startswith('+++ ')), None)
    if plus is None or plus.startswith('+++ /dev/null'):
        return out                      # no text hunk, or a deletion: the old path IS the path
    name = patch_side(plus)[0]         # `b/<path>`, or `"b/<path>"` when quoted
    a_name = '"a/' + name[3:] if name.startswith('"') else 'a/' + name[2:]
    tail = plus[4 + len(name):]        # git's tab after a name with a space, and the newline
    return [f'diff --git {a_name} {name}\n' if ln.startswith('diff --git ')
            else f'--- {a_name}{tail}' if ln.startswith('--- ') and not ln.startswith('--- /dev/null')
            else ln for ln in out]


# Comment classification
#
# Every dialect resolves ambiguity toward CODE. Being wrong that way costs one
# wasted mutant; being wrong the other way silently drops a behavioural change,
# which is the whole failure this gate exists to prevent.
COMMENT_SYNTAX = {
    'c':    {'line': ('//',), 'block': ('/*', '*/'),    'raw': True,  'quotes': '"\''},
    'hash': {'line': ('#',),  'block': None,            'raw': False, 'quotes': '"\''},
    'xml':  {'line': (),      'block': ('<!--', '-->'), 'raw': False, 'quotes': ''},
    'none': {'line': (),      'block': None,            'raw': False, 'quotes': ''},
}

_EXT_SYNTAX = {
    'c': 'c', 'h': 'c', 'cc': 'c', 'cpp': 'c', 'cxx': 'c', 'hpp': 'c',
    'hh': 'c', 'inl': 'c', 'ipp': 'c', 'm': 'c', 'mm': 'c',
    'py': 'hash', 'sh': 'hash', 'bash': 'hash', 'bats': 'hash', 'mk': 'hash',
    'yml': 'hash', 'yaml': 'hash', 'cmake': 'hash',
    'xml': 'xml', 'html': 'xml', 'svg': 'xml',
}


def comment_syntax(path):
    """Which comment dialect a path is written in.

    An unknown extension gets 'none': nothing is treated as a comment, so a
    changed line can only be skipped when it differs by whitespace alone.
    """
    name = path.rsplit('/', 1)[-1]
    if name in ('Makefile', 'GNUmakefile'):
        return 'hash'
    ext = name.rsplit('.', 1)[-1].lower() if '.' in name else ''
    return _EXT_SYNTAX.get(ext, 'none')


def code_only_lines(text, syntax='c'):
    """Split source into lines with every comment blanked out.

    Two revisions of a file that differ only inside comments produce identical
    output here, which is what lets a comment-only hunk be recognised without
    guessing from the shape of a line (`*` starts a doxygen continuation AND a
    pointer store; `//` appears inside string literals).
    """
    return split_code_and_comments(text, syntax)[0]


def comment_only_lines(text, syntax='c'):
    """Split source into lines holding only each line's comment text.

    The complement of code_only_lines(): a line inside a block comment keeps
    its text, a string literal that looks like a comment keeps none.
    scripts/check_comment_archaeology.py reads comments through this.
    """
    return split_code_and_comments(text, syntax)[1]


def split_code_and_comments(text, syntax='c'):
    """(code lines, comment lines) of a source, one entry per line each.

    The scanner tracks block comments, string/char literals and C++11 raw
    strings. Comment openers and closers belong to neither side.
    """
    rules = COMMENT_SYNTAX[syntax]
    line_tokens, block, quotes = rules['line'], rules['block'], rules['quotes']
    hash_style = '#' in line_tokens
    out, line = [], []
    comments, comment = [], []
    state, raw_delim = 'code', ''
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        if c == '\n':
            out.append(''.join(line))
            line = []
            comments.append(''.join(comment))
            comment = []
            i += 1
            if state == 'line':
                state = 'code'
            continue
        if state == 'code':
            if rules['raw'] and c == 'R' and text.startswith('R"', i):
                j = text.find('(', i + 2)
                if j != -1 and '\n' not in text[i + 2:j]:
                    raw_delim = ')' + text[i + 2:j] + '"'
                    state = 'raw'
                    line.append(text[i:j + 1])
                    i = j + 1
                    continue
            tok = next((t for t in line_tokens if text.startswith(t, i)), None)
            # A hash is a comment only where a shell or python one can be: at
            # the start of a line or after whitespace. `${v#a}` and `$#` are
            # code, and blanking from there could make two different lines
            # compare equal and drop a real change. `#!` is a shebang, which
            # selects the interpreter and is therefore behaviour.
            if tok and hash_style and (text.startswith('#!', i)
                                       or (line and line[-1] not in ' \t')):
                tok = None
            if tok:
                state = 'line'
                i += len(tok)
                continue
            if block and text.startswith(block[0], i):
                state = 'block'
                i += len(block[0])
                continue
            line.append(c)
            if c in quotes:
                state = 'str' if c == '"' else 'chr'
            i += 1
            continue
        if state == 'line':
            comment.append(c)
            i += 1
            continue
        if state == 'block':
            if text.startswith(block[1], i):
                state = 'code'
                i += len(block[1])
                continue
            comment.append(c)
            i += 1
            continue
        if state == 'raw':
            if text.startswith(raw_delim, i):
                line.append(raw_delim)
                i += len(raw_delim)
                state = 'code'
                continue
            line.append(c)
            i += 1
            continue
        # 'str' / 'chr'
        if c == '\\' and i + 1 < n:
            line.append(text[i:i + 2])
            i += 2
            continue
        line.append(c)
        i += 1
        if (state == 'str' and c == '"') or (state == 'chr' and c == "'"):
            state = 'code'
    out.append(''.join(line))
    comments.append(''.join(comment))
    return out, comments


HEADER_SUFFIXES = ('.h', '.hpp', '.hh', '.hxx', '.inc')


def hunk_changed_lines(root, base, h, cache):
    """(pre, post, removed, added) for a hunk, or False.

    pre/post are both sides of the file with comments blanked (code_only_lines);
    removed/added are the 0-based indices, into pre and post respectively, of
    the hunk's changed lines that still hold code once comments are gone. Every
    cheap-skip predicate below asks this of a hunk, so the diff is walked once
    here. False means the walk hit a surprise -- unreadable pre-image, a body
    that does not line up with the files -- and the caller must mutate the hunk
    as usual rather than guess from a partial read.
    """
    path = h['file']
    old_path = h.get('old_file', path)
    syntax = comment_syntax(path)

    def sides(key, loader):
        if key not in cache:
            try:
                cache[key] = code_only_lines(loader(), syntax)
            except Exception:
                cache[key] = None
        return cache[key]

    def pre_loader():
        r = run(['git', 'show', f'{base}:{old_path}'], cwd=root)
        return r.stdout if r.returncode == 0 else ''

    pre = sides(('pre', old_path), pre_loader)
    post = sides(('post', path), lambda: (root / path).read_text(errors='replace'))
    if pre is None or post is None:
        return False

    removed, added = [], []
    old_i, new_i = h['old_line'] - 1, h['line'] - 1
    # A new file's hunk is `-0,0`, and its first line is still line 1.
    old_i, new_i = max(old_i, 0), max(new_i, 0)
    try:
        for raw in h['body'][1:]:          # body[0] is the @@ header
            if raw.startswith('\\'):        # "\ No newline at end of file"
                continue
            tag = raw[:1]
            if tag == ' ':
                old_i += 1
                new_i += 1
            elif tag == '-':
                if pre[old_i].strip():
                    removed.append(old_i)
                old_i += 1
            elif tag == '+':
                if post[new_i].strip():
                    added.append(new_i)
                new_i += 1
            else:
                return False
    except IndexError:
        return False
    return pre, post, removed, added


def hunk_is_comment_only(root, base, h, cache):
    """True when reverting this hunk could not change behaviour.

    The code that survives comment-stripping is identical on both sides, so the
    hunk moved only comments or whitespace. Building such a mutant costs a
    compile and a whole-program link to prove something no test could ever
    detect, so it is skipped rather than reported as a survivor.
    """
    sides_ = hunk_changed_lines(root, base, h, cache)
    if not sides_:
        return False
    pre, post, removed, added = sides_
    return [pre[i].strip() for i in removed] == [post[i].strip() for i in added]


# DECLARATION-ONLY
#
# A hunk qualifies when every changed code line, on both sides, belongs only to
# declarations whose revert can fail to compile but cannot compile into
# different behaviour. The scanner below is not a C++ parser: it splits a file
# into statements and brace blocks well enough to tell which scope a line is in
# (namespace, class body, or code), and every shape it does not recognise is
# CODE. The same rule as the comment scanner: a wrong "code" costs one build,
# a wrong "declaration" drops a behavioural change unexamined.
#
# The only shapes skipped, and why each is compile-or-nothing:
#
#   #pragma once              no behaviour
#   forward declaration       `class X;`, `enum class E : int;`: a name, whose
#                             absence is a compile error
#   access specifier,         access only gates what compiles
#   friend class
#   static_assert             a compile-time check by definition
#   member function or        the out-of-line definition needs a matching
#   destructor declaration    declaration, so removing one or changing its
#                             signature, `const` or `noexcept` fails to compile.
#                             `= delete` included. Never when it is `virtual`
#                             (pure or not) or `explicit`, which compile without
#                             it into different dispatch or conversions, nor when
#                             its static/constexpr/inline differ from the same
#                             declaration on the other side, touched or not
#   class head                no alignas, no base clause, and not changed
#                             between the sides (class <-> struct moves default
#                             access and aggregate-ness)
#
# Everything else is CODE, including: every #include (a dropped one can flip an
# #if, change which overload a call picks, or lose a specialisation), data
# members of any kind (a removed member lets an outer name take over in member
# bodies, and a base class's can shadow), namespace-scope prototypes, aliases
# and externs (another file's overload or outer alias can take over), friend
# functions and operators (found by ADL), explicit specialisations and
# instantiations, initialisers, default arguments, `= default`, inline bodies,
# enumerators and every other preprocessor line.
_PP_DECL = re.compile(r'^#\s*pragma\s+once\s*$')
_ACCESS = ('public', 'private', 'protected')
_FUNC_SPECS = frozenset(('virtual', 'explicit', 'static', 'constexpr', 'consteval', 'inline'))
_FUNDAMENTAL = frozenset((
    'const', 'volatile', 'mutable', 'static', 'unsigned', 'signed', 'short',
    'long', 'int', 'char', 'bool', 'float', 'double', 'wchar_t', 'char8_t',
    'char16_t', 'char32_t', 'size_t', 'ssize_t', 'ptrdiff_t', 'void'))
_FUNC_POST = re.compile(
    r'^(?:(?:const|volatile|noexcept(?:\s*\([^()]*\))?|override|final|&&|&'
    r'|->\s*[\w:\s*&]+?|=\s*0|=\s*delete)\s*)*$')
_OPERATOR = re.compile(
    r'\boperator\s*(?:\(\)|\[\]|new\b(?:\s*\[\])?|delete\b(?:\s*\[\])?'
    r'|[^\w\s(]+|[A-Za-z_][\w:\s<>*&]*?(?=\s*\())')
_IDENT = re.compile(r'[A-Za-z_]\w*')


class DeclAtom:
    """One statement, block head or brace, and whether it is a pure declaration."""
    __slots__ = ('first', 'last', 'ok', 'what', 'name', 'group', 'specs', 'scope')

    def __init__(self, first, last, ok, what, name=None, group=None, specs=frozenset(),
                 scope=None):
        self.first, self.last, self.ok, self.what = first, last, ok, what
        # group 'func': a member function declaration (the specifier rule);
        # group 'named': a class head (the name rule).
        self.name, self.group, self.specs, self.scope = name, group, specs, scope


def _strip_angles(t):
    """Template arguments removed, or None when brackets do not balance."""
    prev = None
    while prev != t:
        prev = t
        t = re.sub(r'<[^<>]*>', '', t)
    return None if ('<' in t or '>' in t) else t


def _strip_prefixes(t):
    """Leading attributes and template headers, which change nothing here."""
    t = re.sub(r'\[\[.*?\]\]', ' ', t)
    while True:
        m = re.match(r'^\s*template\s*<', t)
        if not m:
            break
        depth, i = 0, m.end() - 1
        while i < len(t):
            depth += {'<': 1, '>': -1}.get(t[i], 0)
            if depth == 0:
                break
            i += 1
        if depth:
            return None
        t = t[i + 1:]
    return ' '.join(t.split())


def _classify_statement(text, block, first, last):
    """DeclAtom for one `;`-terminated statement in a class or namespace scope."""
    # `template <>` and `template class X<int>;`: an explicit specialisation or
    # instantiation chooses which definition a call gets.
    if re.match(r'^\s*(?:\[\[.*?\]\]\s*)*template\s*(?:<\s*>|(?!<))', text, re.S):
        return DeclAtom(first, last, False, 'explicit specialisation or instantiation')
    t = _strip_prefixes(text.strip().rstrip(';'))
    if t is None:
        return DeclAtom(first, last, False, 'unbalanced template header')
    in_class = block['kind'] == 'class'
    if not t:
        return DeclAtom(first, last, True, 'empty statement')
    if t.startswith('static_assert'):
        return DeclAtom(first, last, True, 'static_assert')
    if t.startswith('friend'):
        # A friend function or operator is found by ADL; removing it can hand
        # the call to another overload. A friend class only gates access.
        if in_class and re.match(r'^friend\s+(?:class|struct|union)\s+[\w:]+$', t):
            return DeclAtom(first, last, True, 'access specifier')
        return DeclAtom(first, last, False, 'friend function')
    if re.match(r'^(?:class|struct|union)\s+[A-Za-z_]\w*$', t) or \
            re.match(r'^enum(?:\s+(?:class|struct))?\s+[A-Za-z_]\w*\s*:\s*[\w:\s]+$', t):
        return DeclAtom(first, last, True, 'forward declaration')
    if t.startswith(('using ', 'namespace ', 'typedef ')):
        # An alias or using-declaration removed lets an outer one take over.
        return DeclAtom(first, last, False, 'alias or using-declaration')

    t2 = _strip_angles(_OPERATOR.sub('operator_', t))
    if t2 is None or '?' in t2 or '{' in t2:
        return DeclAtom(first, last, False, 'expression')
    if '(' in t2:
        m = re.match(r'^(?P<pre>[^()=]*?)(?P<name>~?[A-Za-z_]\w*)\s*'
                     r'\((?P<args>(?:[^()]|\([^()]*\))*)\)\s*(?P<post>.*)$', t2)
        if not m or not _FUNC_POST.match(m.group('post')) or '=' in m.group('args'):
            return DeclAtom(first, last, False, 'not a plain function declaration')
        if re.search(r'::\s*~?[A-Za-z_]\w*\s*\($', m.group('pre') + m.group('name') + '('):
            return DeclAtom(first, last, False, 'qualified name')
        words = m.group('pre').replace('*', ' * ').replace('&', ' & ').split()
        specs = frozenset(w for w in words if w in _FUNC_SPECS)
        typed = [w for w in words if w not in _FUNC_SPECS and w != 'friend']
        name = m.group('name')
        if not typed:
            # No return type: a constructor or destructor, or a macro call.
            if not (in_class and name.lstrip('~') == block.get('name')):
                return DeclAtom(first, last, False, 'macro invocation')
        elif not all(re.match(r'^(?:[A-Za-z_][\w:]*|\*|&|&&)$', w) for w in typed):
            return DeclAtom(first, last, False, 'not a plain function declaration')
        if not in_class:
            # Removing a prototype can let a call compile against an overload
            # declared somewhere else.
            return DeclAtom(first, last, False, 'namespace-scope prototype')
        if specs & {'virtual', 'explicit'}:
            # Dispatch and implicit conversion: dropping either still compiles.
            return DeclAtom(first, last, False, 'virtual or explicit declaration')
        if re.search(r'=\s*0$', m.group('post')):
            return DeclAtom(first, last, False, 'pure virtual declaration')
        what = ('deleted function declaration' if re.search(r'=\s*delete$', m.group('post'))
                else 'destructor declaration' if name.startswith('~')
                else 'member function declaration')
        return DeclAtom(first, last, True, what, name, 'func', specs, block.get('name'))
    return DeclAtom(first, last, False, 'data or variable declaration')


def _classify_block_head(head, first, last):
    """(block kind, block name, DeclAtom) for the text before a `{`."""
    t = _strip_prefixes(head)
    if t is None:
        return 'code', None, DeclAtom(first, last, False, 'unbalanced template header')
    if re.match(r'^(?:inline\s+)?namespace(?:\s+[\w:]+)?$', t) or re.match(r'^extern\s+"C(?:\+\+)?"$', t):
        return 'namespace', None, DeclAtom(first, last, True, 'namespace')
    m = re.match(r'^(class|struct|union)(\s+alignas\s*\([^()]*\))?(?:\s+([A-Za-z_]\w*))?'
                 r'(?:\s+final)?\s*(:(?!:).*)?$', t)
    if m:
        kind, name = m.group(1), m.group(3)
        if m.group(2) or m.group(4):
            return 'class:' + kind, name, DeclAtom(first, last, False, 'class head with alignas or a base')
        # Named, so a head changed between class and struct (default access,
        # aggregate-ness) meets itself on both sides and is mutated.
        return 'class:' + kind, name, DeclAtom(first, last, True, 'class head', name, 'named')
    return 'code', None, DeclAtom(first, last, False, 'code block')


def cxx_decl_atoms(lines):
    """[DeclAtom] for a C/C++ file already passed through code_only_lines().

    Atoms cover every line holding code. A line inside a function body, an
    initializer or an enum is covered by a CODE atom; see DECLARATION-ONLY.
    """
    atoms = []
    lines = list(lines)
    i = 0
    while i < len(lines):                  # the preprocessor is line-based
        if lines[i].strip().startswith('#'):
            first = i
            while lines[i].rstrip().endswith('\\') and i + 1 < len(lines):
                i += 1
            ok = first == i and bool(_PP_DECL.match(lines[first].strip()))
            atoms.append(DeclAtom(first, i, ok, 'include' if ok else 'preprocessor directive'))
            for k in range(first, i + 1):
                lines[k] = ''
        i += 1

    src = '\n'.join(lines)
    n = len(src)
    code_lines = set()                     # lines holding anything inside a body
    stack = [{'kind': 'namespace', 'access': None, 'name': None}]
    code_depth, code_first, resume_stmt = 0, 0, False
    stmt_start, stmt_line, paren, tainted = None, 0, 0, False
    ln, i = 0, 0

    def skip_literal(i):
        """Index just past the string/char literal starting at src[i]."""
        nonlocal ln
        q = src[i]
        j = i - 1
        while j >= 0 and (src[j].isalnum() or src[j] == '_'):
            j -= 1
        prefix = src[j + 1:i]
        if q == "'" and prefix and prefix[0].isdigit():
            return i + 1                    # digit separator
        if q == '"' and prefix.endswith('R'):
            k = src.find('(', i)
            if k != -1:
                end = src.find(')' + src[i + 1:k] + '"', k)
                if end != -1:
                    stop = end + len(src[i + 1:k]) + 2
                    ln += src.count('\n', i, stop)
                    return stop
        k = i + 1
        while k < n and src[k] != q:
            if src[k] == '\\':
                k += 1
            elif src[k] == '\n':
                break                       # unterminated: stop at the line end
            k += 1
        return k + 1

    while i < n:
        c = src[i]
        if c == '\n':
            ln += 1
            i += 1
            continue
        if c in ' \t\r\f\v':
            i += 1
            continue
        if code_depth:
            code_lines.add(ln)
            if c in '"\'':
                start_ln = ln
                i = skip_literal(i)
                code_lines.update(range(start_ln, ln + 1))
                continue
            if c == '{':
                code_depth += 1
            elif c == '}':
                code_depth -= 1
                if not code_depth:
                    if resume_stmt:
                        resume_stmt = False     # back inside the statement it interrupted
                    else:
                        stmt_start, paren, tainted = None, 0, False
            i += 1
            continue
        block = stack[-1]
        if stmt_start is None:
            stmt_start, stmt_line = i, ln
        if c in '"\'':
            # Kept in the statement text: `extern "C" int f();` then fails the
            # declaration shapes and reads as code, a static_assert message
            # does not matter, and an initialising literal comes with an `=`.
            i = skip_literal(i)
            continue
        if c == '(':
            paren += 1
        elif c == ')':
            paren -= 1
        elif c == ':' and paren == 0 and block['kind'] == 'class' and \
                src[i - 1:i] != ':' and src[i + 1:i + 2] != ':' and \
                src[stmt_start:i].strip() in _ACCESS:
            block['access'] = src[stmt_start:i].strip()
            atoms.append(DeclAtom(stmt_line, ln, True, 'access specifier'))
            stmt_start = None
        elif c == ';' and paren == 0:
            text = src[stmt_start:i + 1]
            if tainted:
                atoms.append(DeclAtom(stmt_line, ln, False, 'statement with a body or literal'))
            else:
                atoms.append(_classify_statement(text, block, stmt_line, ln))
            stmt_start, tainted = None, False
        elif c == '{':
            if paren > 0:
                # A brace inside parentheses: a braced default argument or the
                # like. The statement is code; carry on scanning it afterwards.
                tainted, resume_stmt = True, True
                code_depth = 1
                atoms.append(DeclAtom(stmt_line, ln, False, 'braced expression'))
            else:
                kind, name, atom = _classify_block_head(src[stmt_start:i], stmt_line, ln)
                atoms.append(atom)
                if kind.startswith('class:'):
                    stack.append({'kind': 'class', 'name': name,
                                  'access': 'private' if kind == 'class:class' else 'public'})
                    stmt_start = None
                elif kind == 'namespace':
                    stack.append({'kind': 'namespace', 'access': None, 'name': None})
                    stmt_start = None
                else:
                    code_depth, resume_stmt = 1, False
        elif c == '}':
            if src[stmt_start:i].strip():
                atoms.append(DeclAtom(stmt_line, ln, False, 'unterminated statement'))
            closing = stack.pop() if len(stack) > 1 else None
            atoms.append(DeclAtom(ln, ln, closing is not None, 'closing brace'))
            stmt_start, tainted, paren = None, False, 0
        i += 1
    if stmt_start is not None and src[stmt_start:].strip():
        atoms.append(DeclAtom(stmt_line, ln, False, 'unterminated statement'))
    atoms += [DeclAtom(line, line, False, 'code') for line in sorted(code_lines)]
    return atoms


def declaration_only_reason(pre, post, removed, added, path=''):
    """Why this hunk is declaration-only, or None when it may carry behaviour.

    pre/post are the code-only lines of the two sides, removed/added the
    changed line indices into each (hunk_changed_lines). Pure, so the rule is
    testable without git or a build.
    """
    if not removed and not added:
        return None
    pre_atoms, post_atoms = cxx_decl_atoms(pre), cxx_decl_atoms(post)

    def touching(atoms, idx):
        by_line = {}
        for a in atoms:
            for line in range(a.first, a.last + 1):
                by_line.setdefault(line, []).append(a)
        hit = []
        for line in idx:
            over = by_line.get(line, [])
            if not over or not all(a.ok for a in over):
                return None
            hit += [a for a in over if a not in hit]
        return hit

    old, new = touching(pre_atoms, removed), touching(post_atoms, added)
    if old is None or new is None:
        return None

    named = lambda atoms: {a.name for a in atoms if a.group == 'named'}
    if named(old) & named(new):
        return None                         # a class head that changed form
    # A member function declaration whose specifiers differ from its
    # counterpart on the other side, touched by the hunk or not: a lone
    # `static` or `constexpr` line changes the declaration it belongs to.
    for side, other in ((old, post_atoms), (new, pre_atoms)):
        for a in side:
            if a.group != 'func':
                continue
            twins = {b.specs for b in other
                     if b.group == 'func' and b.name == a.name and b.scope == a.scope}
            if twins and a.specs not in twins:
                return None
    kinds = sorted({a.what for a in old + new
                    if a.what not in ('empty statement', 'closing brace', 'namespace', 'class head')})
    return ', '.join(kinds) if kinds else 'declaration scaffolding'


def hunk_declaration_only(root, base, h, cache):
    """The declaration-only reason for a C/C++ hunk, or None."""
    if comment_syntax(h['file']) != 'c':
        return None
    sides_ = hunk_changed_lines(root, base, h, cache)
    if not sides_:
        return None
    pre, post, removed, added = sides_
    try:
        return declaration_only_reason(pre, post, removed, added, h['file'])
    except Exception:
        return None                         # a scanner surprise is a mutant, never a skip


def apply_reverse(root, patch_text):
    # Tracked like a build: a stop must reap a `git apply` before restoring,
    # or the apply finishes afterwards and writes the mutant back.
    rc, out = run_tracked(['git', 'apply', '-R', '--recount', '-'], root, stdin=patch_text)
    return rc == 0, out


# WHAT A SUITE RUN ESTABLISHES
#
# A process exit code cannot say whether a test failed. A shard whose filter
# matched no case, a runner that could not start, and a process that aborts
# during static destruction after reporting every assertion green all exit
# non-zero, and none of them judged the change. `killed` is the verdict nobody
# re-checks, because it is the answer the operator was hoping for and it gets
# quoted in a commit body as proof, so it is the one that has to be earned: only
# a suite's own report of a failing test is a detection.
#
#   DETECTED      the suite named a failing test in its output
#   GREEN         the suite ran to completion and named none
#   INCONCLUSIVE  the suite exited non-zero and named none; it judged nothing
#                 (not a Catch2 shard whose every case was skipped: Catch2
#                 reports that and exits 4, and it is green)
DETECTED, GREEN, INCONCLUSIVE = 'detected', 'green', 'inconclusive'

# The reason that marks a detection-by-hang: the suite was killed at its
# timeout still running, so the mutant deadlocked it rather than failing it.
TIMED_OUT = 'timed out'

# How each runner reports a failing test. A pattern with a capture group is
# evidence only when the count it captures is non-zero, which keeps a summary
# line that counts no failures -- Catch2's "failed as expected" for a
# [!shouldfail] case, bats' "0 failures" -- from reading as one.
SUITE_FAILURE_EVIDENCE = {
    'catch2': (re.compile(r'^.+:\d+: FAILED:', re.M),
               re.compile(r'^(?:test cases|assertions):.*?(\d+) failed(?! as expected)',
                          re.M)),
    'bats':   (re.compile(r'^not ok \d+', re.M),
               re.compile(r'^\s*\d+ tests?, (\d+) failures?', re.M)),
    'pytest': (re.compile(r'^FAILED ', re.M),
               re.compile(r'^=*\s*(\d+) failed', re.M)),
}


# The failing cases a script suite names, so a case red at baseline can be told
# from one a mutant turned red. A bats line is `not ok N <name>[ # directive]`;
# pytest summarises each failure as `FAILED <node id>[ - reason]`.
# Catch2's exit code when it ran cases and every one of them was skipped. The
# summary line is its own report of that, and what tells it from a process
# that happened to die with the same status.
CATCH2_ALL_SKIPPED = 4
_CATCH2_ALL_SKIPPED = re.compile(r'^test cases:\s*\d+\s*\|\s*0 passed\s*\|\s*\d+ skipped\s*$',
                                 re.M)

_BATS_NOT_OK = re.compile(r'^not ok \d+ (.*?)(?:[ \t]+#[ \t].*)?$', re.M)
_PYTEST_FAILED = re.compile(r'^FAILED (\S+)', re.M)
_BATS_FILE_HOOK_ORIGIN = re.compile(r"# \(from function `\w+' in test file (.+?), line \d+\)")


def failing_tests(name, output):
    """The set of failing cases a bats or pytest run names; empty for Catch2.

    A failed setup_file or teardown_file is reported under the same name by every
    file, so it is named after its file: set aside, it must not hide another
    file's setup failing under a mutant.
    """
    if name == 'bats':
        names = set()
        for m in _BATS_NOT_OK.finditer(output):
            case = m.group(1)
            if case in ('setup_file failed', 'teardown_file failed'):
                origin = _BATS_FILE_HOOK_ORIGIN.match(output, m.end() + 1)
                if origin:
                    case += f' in {os.path.basename(origin.group(1))}'
            names.add(case)
        return names
    if name == 'pytest':
        return set(_PYTEST_FAILED.findall(output))
    return set()


def suite_detected(name, output):
    """True when a suite's own output reports a failing test."""
    for rx in SUITE_FAILURE_EVIDENCE[name]:
        for m in rx.finditer(output):
            if rx.groups == 0 or int(m.group(1)) > 0:
                return True
    return False


def catch2_all_skipped(returncode, output):
    """Catch2's own report that it ran cases and skipped every one: a case
    generated over data it cannot judge says so and skips. A shard cut so
    narrowly that it holds only such cases reports that and exits 4, and it
    names no failure, as the same cases do inside a run that passes."""
    return returncode == CATCH2_ALL_SKIPPED and _CATCH2_ALL_SKIPPED.search(output) is not None


def suite_outcome(name, returncode, output, who=''):
    """(state, reason) for one runner process, read from what it printed."""
    if suite_detected(name, output):
        return DETECTED, ''
    if returncode != 0 and not catch2_all_skipped(returncode, output):
        return INCONCLUSIVE, (f'{who or name} exited {returncode} without '
                              f'naming a failing test')
    return GREEN, ''


class BaselineRefused(RuntimeError):
    """A filter's suites cannot judge a mutant: red, silent, or matching nothing."""


class BaselineUnaffordable(BaselineRefused):
    """A baseline took longer on an earlier run here than this run has left."""


class NoCasesMatch(BaselineRefused):
    """The filter selects no case. A typo in a filter someone asked for; for a
    [slow] companion, only that the filter's files hold no [slow] case."""


BASELINE_RECORD = 'build/mutate-baseline-secs.json'
_BASELINE_RECORD_LOCK = threading.Lock()


def baseline_record_key(suite, args, shards=None):
    """What a baseline's time is recorded under: the suite and the filter it ran,
    and for catch2 the --shards it was asked for (`shards`, default args.shards),
    since how many shards run at once sets its wall time."""
    if suite == 'catch2':
        return f'catch2 shards={args.shards if shards is None else shards} {args.tests}'
    spec = {'bats': args.shell_tests, 'pytest': args.python_tests}.get(suite, '')
    return f'{suite} {spec}'


def read_baseline_record(root):
    """{key: {'secs': float, 'refused': bool}} from earlier runs in this checkout."""
    try:
        data = json.loads((root / BASELINE_RECORD).read_text())
    except (OSError, ValueError):
        return {}
    if not isinstance(data, dict):
        return {}
    out = {}
    for k, v in data.items():
        if isinstance(v, dict) and isinstance(v.get('secs'), (int, float)):
            out[k] = {'secs': float(v['secs']), 'refused': bool(v.get('refused'))}
    return out


def _write_json_atomic(path, data):
    """Replace `path` with `data` as JSON in one rename; a missing build/ is no error."""
    try:
        tmp = path.with_name(path.name + '.tmp')
        tmp.write_text(json.dumps(data, indent=1, sort_keys=True) + '\n')
        tmp.replace(path)
    except OSError:
        pass                       # no build/ here: the next run just measures again


def _store_baseline_record(root, data):
    _write_json_atomic(root / BASELINE_RECORD, data)


def write_baseline_record(root, key, secs, at_least=False):
    """Keep `secs` for `key`, measured by a run that started this baseline.
    `at_least`: a lower bound, which never lowers a time kept. Either way the
    entry is no longer marked refused: it has been run again."""
    with _BASELINE_RECORD_LOCK:
        data = read_baseline_record(root)
        kept = data.get(key, {}).get('secs', 0)
        data[key] = {'secs': round(max(kept, secs) if at_least else secs, 1),
                     'refused': False}
        _store_baseline_record(root, data)


RUN_COST_RECORD = 'build/mutate-run-cost.json'
# Judged hunks of one kind a run needs before it keeps that kind's cost.
KIND_MIN_SAMPLES = 2
# Judged hunks needed before a run projects its own finish from them: at least
# this many, and at least TRUST_PER_WORKER for each worker.
TRUST_MIN_HUNKS = 4
TRUST_PER_WORKER = 2


def hunk_kind(suites, key, default_key):
    """What a hunk costs like: the suites that judge it, and for Catch2 whether its
    filter is the whole suite. `key` is its (Catch2 filter, bats, pytest) key."""
    parts = []
    if 'catch2' in suites:
        parts.append('catch2-whole' if key[0] == default_key[0] else 'catch2-filtered')
    if 'bats' in suites and (key[1] or not key[2]):
        parts.append('bats')
    if 'pytest' in suites and (key[2] or not key[1]):
        parts.append('pytest')
    return '+'.join(parts)


def _cost_entry(v):
    if (isinstance(v, dict) and isinstance(v.get('secs'), (int, float)) and v['secs'] >= 0
            and isinstance(v.get('at'), (int, float))):
        return {'secs': float(v['secs']), 'at': float(v['at']),
                'workers': int(v['workers']) if isinstance(v.get('workers'), int) else 1}
    return None


def read_run_cost(root):
    """{'setup': entry or None, 'kinds': {kind: entry}} kept by earlier runs in this
    checkout; an entry is {'secs', 'at' (epoch), 'workers'}: what was measured, when,
    and with how many workers at once."""
    out = {'setup': None, 'kinds': {}}
    try:
        data = json.loads((root / RUN_COST_RECORD).read_text())
    except (OSError, ValueError):
        return out
    if not isinstance(data, dict):
        return out
    out['setup'] = _cost_entry(data.get('setup'))
    kinds = data.get('kinds')
    for k, v in (kinds.items() if isinstance(kinds, dict) else ()):
        if _cost_entry(v):
            out['kinds'][k] = _cost_entry(v)
    return out


def write_run_cost(root, workers, setup_secs=None, kind_secs=None, at_least=False, now=None):
    """Keep what a run measured: its setup (run start to the first mutant starting)
    and each kind's per-hunk cost (the median wall seconds one worker spent on a
    judged hunk). What the run did not measure keeps its earlier entry. `at_least`:
    `setup_secs` is a lower bound, which never lowers the kept time."""
    now = time.time() if now is None else now
    with _RUN_COST_LOCK:
        data = read_run_cost(root)
        if setup_secs is not None:
            kept = data['setup']['secs'] if data['setup'] else 0
            secs = max(kept, setup_secs) if at_least else setup_secs
            data['setup'] = {'secs': round(secs, 1), 'at': now, 'workers': workers}
        for kind, secs in (kind_secs or {}).items():
            data['kinds'][kind] = {'secs': round(secs, 1), 'at': now, 'workers': workers}
        _write_json_atomic(root / RUN_COST_RECORD, data)


def trusted_hunk_count(workers):
    """How many judged hunks make a run's own pace worth projecting from."""
    return max(TRUST_MIN_HUNKS, TRUST_PER_WORKER * workers)


def format_age(secs):
    """'5m', '3h' or '2d': how long ago a cost was measured."""
    secs = max(secs, 0)
    if secs < 3600:
        return f'{secs / 60:.0f}m'
    if secs < 86400:
        return f'{secs / 3600:.0f}h'
    return f'{secs / 86400:.0f}d'


def project_run(record, counts, workers, baseline_secs=0.0):
    """The projection of a run with `counts` hunks of each kind, `workers` at once:
    {'total' (wall seconds), 'setup', 'baselines', 'parts': [(kind, n, secs)],
    'unmeasured': {kind: n}, 'oldest' (epoch of the oldest cost used, or None)}.
    Kinds with no recorded cost add nothing and are named in 'unmeasured'."""
    setup = record['setup']['secs'] if record['setup'] else 0.0
    parts, unmeasured, stamps = [], {}, [record['setup']['at']] if record['setup'] else []
    hunk_total = 0.0
    for kind in sorted(counts):
        entry = record['kinds'].get(kind)
        if entry is None:
            unmeasured[kind] = counts[kind]
            continue
        parts.append((kind, counts[kind], entry['secs']))
        stamps.append(entry['at'])
        hunk_total += counts[kind] * entry['secs'] / max(workers, 1)
    return {'total': setup + baseline_secs + hunk_total, 'setup': setup,
            'baselines': baseline_secs, 'parts': parts, 'unmeasured': unmeasured,
            'oldest': min(stamps) if stamps else None}


def projection_minutes(projection):
    """Whole minutes, rounded up, so a run over the ceiling never reads as at it."""
    return math.ceil(projection['total'] / 60 - 1e-9)


def format_projection(projection, workers, now=None):
    """The line printed before a run builds anything."""
    now = time.time() if now is None else now
    pieces = [f'setup ~{projection["setup"] / 60:.0f}m']
    if projection['baselines'] >= 30:
        pieces.append(f'baselines ~{projection["baselines"] / 60:.0f}m')
    pieces += [f'{n} {kind} x {secs:.0f}s' for kind, n, secs in projection['parts']]
    tail = f' over {workers} workers'
    if projection['oldest'] is not None:
        tail += f'; measured {format_age(now - projection["oldest"])} ago'
    partial = projection['unmeasured']
    text = (f'projection: ~{projection_minutes(projection)}m'
            f'{" at least" if partial else ""} ({" + ".join(pieces)},{tail})')
    if partial:
        text += ('; no cost recorded yet for ' +
                 ', '.join(f'{kind} ({n} hunk(s))' for kind, n in sorted(partial.items())))
    return text


def start_refusal(projection, workers, ceiling_minutes, now=None):
    """The text refusing a run whose projection exceeds the ceiling, or '' when it
    fits or the record does not cover every kind of hunk in the run."""
    if projection['unmeasured'] or projection['total'] <= ceiling_minutes * 60:
        return ''
    return (f'{format_projection(projection, workers, now)} is over the '
            f'{ceiling_minutes:g}-minute ceiling of a merge-path run. Narrow it (--only, '
            f'--tests-for), pass --ignore-projection to run it anyway under the cap, or '
            f'--release for a release check.')


def hunks_left_at_cap(elapsed_secs, remaining, hunk_secs, workers, cap_secs):
    """How many of `remaining` hunks a run `elapsed_secs` in cannot reach before
    `cap_secs`, at `hunk_secs` per hunk per worker; 0 when they all fit."""
    room = max(cap_secs - elapsed_secs, 0)
    reachable = int(room * max(workers, 1) // hunk_secs) if hunk_secs > 0 else remaining
    return max(remaining - reachable, 0)


def pace_cost(kind, samples, kept, overall):
    """Per-hunk seconds to project a kind of hunk by mid-run: this run's median for
    it, else the kept cost, else the median of everything judged so far."""
    own = samples.get(kind, ())
    if len(own) >= KIND_MIN_SAMPLES:
        return statistics.median(own)
    if kind in kept['kinds']:
        return kept['kinds'][kind]['secs']
    return overall


def baseline_secs_to_establish(root, args, needed):
    """Seconds an earlier run here kept for each baseline in `needed`, {(Catch2
    filter, bats, pytest): suites}, that this run still has to establish."""
    kept = read_baseline_record(root)
    total = 0.0
    for (filt, shell, python), suites in needed.items():
        probe = copy.copy(args)
        probe.tests, probe.shell_tests, probe.python_tests = filt, shell, python
        total += sum(kept.get(baseline_record_key(suite, probe), {}).get('secs', 0.0)
                     for suite in suites)
    return total


def record_run_cost(root, started, workers):
    """Keep this run's setup and, for each kind with enough judged hunks, its median."""
    with _RUN_COST_LOCK:
        began = RUN_STATE.first_mutant_at
        samples = {k: list(v) for k, v in RUN_STATE.hunk_secs.items()}
    if began is None:
        return
    write_run_cost(root, workers, setup_secs=began - started,
                   kind_secs={k: statistics.median(v) for k, v in samples.items()
                              if len(v) >= KIND_MIN_SAMPLES})


def record_setup_floor(root, started, workers):
    """A run cut off before its first mutant: what it spent is a lower bound on setup."""
    write_run_cost(root, workers, setup_secs=time.monotonic() - started, at_least=True)


def check_baseline_affordable(root, suite, args):
    """Raise BaselineUnaffordable when the kept time for this baseline exceeds what is
    left before the deadline. A run with no deadline, or no kept time, always starts it.

    A refusal is made once per measurement: it marks the entry, and the next run
    that would refuse it runs the baseline instead, whose time replaces the entry.
    A time measured under load therefore costs one refused run, never every run
    after it, and a baseline that truly does not fit is re-measured every other run.
    """
    if RUN_STATE.deadline_at is None:
        return
    key = baseline_record_key(suite, args)
    with _BASELINE_RECORD_LOCK:
        data = read_baseline_record(root)
        kept = data.get(key)
        left = RUN_STATE.deadline_at - time.monotonic()
        if kept is None or kept['secs'] < left:
            return
        if kept['refused']:
            print(f'  {suite}: refused last time at {kept["secs"]:.0f}s, so measured again '
                  f'with {max(left, 0):.0f}s left', flush=True)
            return
        kept['refused'] = True
        _store_baseline_record(root, data)
    spec = key.split(' ', 2 if suite == 'catch2' else 1)[-1]
    raise BaselineUnaffordable(
        f'the {suite} baseline for {spec!r} took {kept["secs"]:.0f}s on an earlier run here '
        f'({BASELINE_RECORD}), more than the {max(left, 0):.0f}s left of --max-minutes '
        f'(the next run measures it again); give those files a narrower --tests-for, '
        f'or run them alone with --only')


class BuildUnavailable(RuntimeError):
    """The Catch2 binary is not there, so no verdict about a mutant is possible.

    Raised rather than reported as a red suite: a suite that could not start is
    not evidence about the change, and letting it read as a kill is the
    laundering this gate exists to stop.
    """


def make_bin():
    """A `make` this tree's Makefile accepts, by the name to invoke it as.

    Plain `make` is preferred whenever it is GNU make 4.2+ — including when
    PATH resolves it to the jobpool shim, whose whole point is that builds go
    through the pool. Only when the resolved make is too old (Apple's
    /usr/bin/make is 3.81; the Makefile hard-errors below 4.2) does a gmake
    take over.
    """
    probe = shutil.which('make')
    if probe:
        r = run([probe, '--version'], cwd=None)
        m = re.search(r'GNU Make (\d+)\.(\d+)', r.stdout or '')
        if r.returncode == 0 and m:
            major, minor = int(m.group(1)), int(m.group(2))
            if major > 4 or (major == 4 and minor >= 2):
                return 'make'
    return shutil.which('gmake') or 'make'


def build(root, jobs, log, make=None, mutant=False):
    t = time.time()
    # Under an inherited jobserver (a jobpool) make leaves the pool when its
    # command line carries any -j, so the pool bounds the build instead.
    jflag = [] if '--jobserver-auth=' in os.environ.get('MAKEFLAGS', '') else [f'-j{jobs}']
    # A mutant build skips the compile_commands.json merge: it costs seconds a
    # build, and the database a mutant would write differs from the baseline's
    # in nothing (scripts/syntax_check.py reads the baseline's).
    extra = ['SKIP_COMPILE_COMMANDS=1'] if mutant else []
    # `make` is injectable because the bats tests drive this through a PATH
    # mock named `make`; make_bin()'s own probe would sidestep the mock on any
    # host that also has a gmake.
    rc, out = run_tracked([make or make_bin(), *jflag, 'test-build', *extra], root)
    log.write(out)
    return rc == 0, time.time() - t


# THE JOB BUDGET
#
# A run is one consumer of the machine's job budget however many hunks it has
# in flight. Under a GNU make jobserver (the test host's jobpool, or a make
# recipe that hands its descriptors down) every make the run starts joins it,
# and every other process it runs at once -- a test shard beside another, a
# second worker's build -- holds a token while it runs. One slot is the run's
# own, as one is any make's; the rest come from the jobserver, so neither the
# workers nor their shards run on top of it.
#
# A token is taken without blocking, except the one slot a worker needs before
# it starts a hunk, and that worker holds nothing while it waits: no two waiters
# can each hold what the other needs.
#
# With no jobserver, a serial run sizes itself as it always has (--jobs for the
# build, --shards for the suite). A parallel run makes its own jobserver of
# --jobs slots, so its workers share that budget instead of each taking it.
JOBSERVER_AUTH = re.compile(r'\s*--jobserver-(?:auth|fds)=(?:(\d+),(\d+)|fifo:(\S+))')

OWN_SLOT = object()        # the run's implicit slot, not a token
UNPOOLED = object()        # a slot with no jobserver behind it


class JobBudget:
    def __init__(self):
        self.pass_fds = ()
        self._rfd = self._wfd = None
        self._own = threading.Semaphore(1)
        self._held = []
        # Reentrant: a stop handler gives tokens back from the main thread,
        # which may be inside try_token() when the signal lands.
        self._lock = threading.RLock()

    @property
    def pooled(self):
        """Whether tokens can be taken here; otherwise slots are unbounded."""
        return self._rfd is not None

    def join_inherited(self, env):
        """Join the jobserver MAKEFLAGS names, if this process can reach it."""
        flags = env.get('MAKEFLAGS', '')
        found = list(JOBSERVER_AUTH.finditer(flags))
        if not found:
            return
        m = found[-1]                       # make obeys the last one
        if m.group(3):
            try:
                self._rfd = os.open(m.group(3), os.O_RDONLY | os.O_NONBLOCK)
                self._wfd = os.open(m.group(3), os.O_WRONLY)
            except OSError:
                self._rfd = self._wfd = None
            return
        r, w = int(m.group(1)), int(m.group(2))
        try:
            if not all(stat.S_ISFIFO(os.fstat(fd).st_mode) for fd in (r, w)):
                raise OSError('not a pipe')
        except OSError:
            # Named but not handed down (make passes its descriptors only to a
            # recipe it runs as recursive). A child make would warn and build
            # at -j1, so the stale word goes and the build takes --jobs.
            env['MAKEFLAGS'] = JOBSERVER_AUTH.sub('', flags)
            return
        self.pass_fds = (r, w)
        self._wfd = w
        # A descriptor of our own, so non-blocking reads leave the one make
        # shares untouched.
        try:
            self._rfd = os.open(f'/proc/self/fd/{r}', os.O_RDONLY | os.O_NONBLOCK)
        except OSError:
            self._rfd = None

    def make_private(self, slots, env):
        """A jobserver of `slots` slots for this run alone; False if impossible."""
        r, w = os.pipe()
        try:
            rfd = os.open(f'/proc/self/fd/{r}', os.O_RDONLY | os.O_NONBLOCK)
        except OSError:
            os.close(r)
            os.close(w)
            return False
        os.write(w, b'+' * max(0, slots - 1))
        self.pass_fds, self._rfd, self._wfd = (r, w), rfd, w
        env['MAKEFLAGS'] = (JOBSERVER_AUTH.sub('', env.get('MAKEFLAGS', ''))
                            + f' -j --jobserver-auth={r},{w}')
        return True

    def try_token(self):
        """A token if one is free right now, else None. UNPOOLED when unbounded."""
        if not self.pooled:
            return UNPOOLED
        try:
            b = os.read(self._rfd, 1)
        except OSError:
            return None
        if not b:
            return None
        with self._lock:
            self._held.append(b)
        return b

    def take_base(self, abort):
        """The slot a worker needs to start a hunk: the run's own when free,
        else a token. Blocks; raises OutOfTime when `abort()` turns true."""
        while True:
            if self._own.acquire(blocking=False):
                return OWN_SLOT
            if not self.pooled:
                return UNPOOLED
            tok = self.try_token()
            if tok is not None:
                return tok
            if abort():
                raise OutOfTime()
            try:
                select.select([self._rfd], [], [], 0.2)
            except OSError:
                time.sleep(0.2)

    def give(self, tok):
        if tok is OWN_SLOT:
            self._own.release()
        elif tok is not UNPOOLED and tok is not None:
            with self._lock:
                try:
                    self._held.remove(tok)
                except ValueError:
                    return
            os.write(self._wfd, tok)

    def give_back_all(self):
        """Every token still held, for a run that is exiting. Never raises."""
        with self._lock:
            held, self._held = self._held, []
        for b in held:
            try:
                os.write(self._wfd, b)
            except OSError:
                pass


JOBS = JobBudget()


def header_includer(root, path):
    """The source of the same stem as a header, relative to `root`, or None."""
    stem = Path(path).name.rsplit('.', 1)[0]
    found = sorted((root / 'src').rglob(f'{stem}.cpp')) if (root / 'src').is_dir() else []
    return str(found[0].relative_to(root)) if found else None


def syntax_rejects(root, path, log):
    """True when the reverted file does not even compile on its own.

    A full mutant build is a compile plus a whole-program link; -fsyntax-only on
    the one file is seconds, and a hunk that removes a declaration its own file
    still uses is rejected there. It is a negative filter only: passing says
    nothing, because a revert can break a DIFFERENT translation unit, which only
    the real build sees. A header is asked of the source of its own stem, its
    likeliest user, since a failing rebuild of its includers costs minutes.
    """
    if path.endswith(HEADER_SUFFIXES):
        path = header_includer(root, path)
        if path is None:
            return False
    checker = root / 'scripts' / 'syntax_check.py'
    if not checker.exists():
        return False
    rc, out = run_tracked([sys.executable, str(checker), path], root)
    log.write(out)
    # A failed compile only. A reverted new file leaves nothing to compile, and
    # flags the checker could not get judge nothing: the real build decides those.
    return rc != 0 and f'{path}: FAILED' in out


# Every child that builds, runs a suite or writes the tree leads its own
# session, so one killpg reaches everything under it: helix-tests runs shards as
# children, bats farms files out to workers, make runs compilers, and reaping
# only the leader leaves orphans holding the tree.
#
# Each thread that mutates (the main thread, or one worker per tree copy) keeps
# its own list, so a suite that hangs in one worker is killed without taking
# down a build in another. A stop or the deadline reaches every list.
# _spawn_lock spans Popen and the append in a worker thread, where blocking the
# stop signals cannot keep the main thread's handler from running in between;
# the handler takes it before signalling, so no child it cannot see is ever
# alive behind it. Reentrant, because in a serial run the handler can interrupt
# the main thread while that thread holds it.
_spawn_lock = threading.RLock()
_live_procs = []
_proc_lists = [_live_procs]
_thread_state = threading.local()


def _current_procs():
    return getattr(_thread_state, 'procs', _live_procs)


def _in_worker_thread():
    return hasattr(_thread_state, 'procs')


def note(text):
    """An aside on the current hunk's progress line: printed now in a serial
    run, kept for the line a worker prints when its hunk is done."""
    notes = getattr(_thread_state, 'notes', None)
    if notes is None:
        print(text, end='', flush=True)
    else:
        notes.append(text)


class OutOfTime(RuntimeError):
    """--max-minutes ran out: start nothing new, report what is left."""


class _RunState:
    out_of_time = False
    # time.monotonic() at which --max-minutes runs out, or None for no cap.
    deadline_at = None
    # A stop signal is being handled: nothing new may start.
    stopping = False
    # time.monotonic() when the first mutant began, and each judged hunk's wall seconds.
    first_mutant_at = None
    projection_warned = False

    def __init__(self):
        # Per kind of hunk: each judged hunk's wall seconds.
        self.hunk_secs = {}
    # Assertions this run stopped trusting; a group child leaves them in a file too.
    flaky_sites = set()
    flaky_file = None


RUN_STATE = _RunState()
_RUN_COST_LOCK = threading.Lock()


def note_mutant_started():
    """The first call marks where the run's setup ends."""
    with _RUN_COST_LOCK:
        if RUN_STATE.first_mutant_at is None:
            RUN_STATE.first_mutant_at = time.monotonic()


def note_hunk_judged(kind, secs):
    with _RUN_COST_LOCK:
        RUN_STATE.hunk_secs.setdefault(kind, []).append(secs)


def set_flaky_aside(plan, sites):
    """These assertions judge no mutant of `plan` from now on, and the report says so."""
    plan.flaky |= sites
    RUN_STATE.flaky_sites |= sites
    if RUN_STATE.flaky_file:
        with open(RUN_STATE.flaky_file, 'a') as f:
            f.write(''.join(f'{site}\n' for site in sorted(sites)))


def flaky_lines():
    """The report's lines naming every assertion set aside, or none."""
    if not RUN_STATE.flaky_sites:
        return []
    return ['\nset aside as flaky, failing once and passing when asked again; they judged '
            'no later mutant:'] + [f'  {site}' for site in sorted(RUN_STATE.flaky_sites)]


def flaky_clause():
    """What a CLEAN line has to admit."""
    n = len(RUN_STATE.flaky_sites)
    return f' ({n} flaky assertion{"s" if n != 1 else ""} set aside)' if n else ''


def tracked_proc(cmd, cwd, stdin=False, stdout=None):
    """Start one child as its own process-group leader, and remember it.

    Refuses once the run is out of time, so nothing new starts between the
    deadline and the loop noticing it. `stdout` is a file to write to instead
    of a pipe the caller must drain.
    """
    procs = _current_procs()
    if _in_worker_thread():
        # A worker thread never blocks the stop signals, so its children
        # inherit an empty mask and need no preexec_fn, which is unsafe in a
        # threaded process. The lock closes the same window the mask closes
        # for the main thread.
        with _spawn_lock:
            if RUN_STATE.out_of_time or RUN_STATE.stopping:
                raise OutOfTime()
            p = _popen_tracked(cmd, cwd, stdin, stdout, preexec=None)
            procs.append(p)
        return p
    # A stop signal between Popen returning and the append would leave a child
    # the handler cannot see, still writing after the restore. The signals are
    # held across both; the child unblocks them before exec, or it would start
    # deaf to the SIGTERM a stop sends it.
    old_mask = signal.pthread_sigmask(signal.SIG_BLOCK, STOP_SIGNALS)
    try:
        with _spawn_lock:
            p = _popen_tracked(cmd, cwd, stdin, stdout, preexec=_unblock_stop_signals)
            procs.append(p)
    finally:
        signal.pthread_sigmask(signal.SIG_SETMASK, old_mask)
    return p


@contextlib.contextmanager
def normal_priority():
    """Lift this thread to normal CPU priority for the body, then put it back.

    test-host-run.sh starts mutate at SCHED_IDLE and nice 19, where a gate on
    the same host can starve a suite past any limit with nothing hung. Linux
    keeps the scheduling class and niceness per thread, and a child inherits
    its spawning thread's, so one worker can lift its own children without
    touching the others. A thread already at normal priority, or one not
    allowed to raise itself, is left as it is.
    """
    if not hasattr(os, 'sched_getscheduler'):
        yield
        return
    policy = os.sched_getscheduler(0)
    niceness = os.getpriority(os.PRIO_PROCESS, 0)
    lifted = False
    if policy == os.SCHED_IDLE or niceness > 0:
        try:
            if policy == os.SCHED_IDLE:
                os.sched_setscheduler(0, os.SCHED_OTHER, os.sched_param(0))
            if niceness > 0:
                os.setpriority(os.PRIO_PROCESS, 0, 0)
            lifted = True
        except OSError:
            pass
    try:
        yield
    finally:
        if lifted:
            os.setpriority(os.PRIO_PROCESS, 0, niceness)
            os.sched_setscheduler(0, policy, os.sched_param(0))


def _unblock_stop_signals():
    signal.pthread_sigmask(signal.SIG_UNBLOCK, STOP_SIGNALS)


def _popen_tracked(cmd, cwd, stdin, stdout, preexec):
    return subprocess.Popen(
        cmd,
        # errors='replace': a mutant can make the code under test dump raw
        # bytes into a Catch2 failure message, and a strict decode turns that
        # into a crash that loses the verdict for the one hunk most likely
        # to be killed. A compiler quoting a source line can do the same.
        cwd=cwd, stdout=stdout if stdout is not None else subprocess.PIPE,
        stderr=subprocess.STDOUT, text=True,
        stdin=subprocess.PIPE if stdin else subprocess.DEVNULL,
        # The jobserver's descriptors, when make handed them down: without
        # them every make this run starts falls back to -j1.
        pass_fds=JOBS.pass_fds,
        errors='replace', start_new_session=True, preexec_fn=preexec)


def untrack_proc(p):
    """Forget a finished child, so a later kill cannot hit a reused pid."""
    try:
        _current_procs().remove(p)
    except ValueError:
        pass



def run_tracked(cmd, cwd, stdin=None):
    """(returncode, output) of a child that dies with the run."""
    p = tracked_proc(cmd, cwd, stdin=stdin is not None)
    try:
        out, _ = p.communicate(input=stdin)
    finally:
        untrack_proc(p)
    return p.returncode, out or ''


def _all_live_procs():
    return [p for procs in list(_proc_lists) for p in list(procs)]


def _signal_procs(procs, sig):
    for p in procs:
        try:
            os.killpg(p.pid, sig)
        except (ProcessLookupError, PermissionError):
            pass          # already gone; the signal is for the ones that are not


def signal_live_procs(sig):
    """Send `sig` to every live child's whole group, in every thread."""
    _signal_procs(_all_live_procs(), sig)


def kill_live_procs():
    """SIGKILL every child this thread started, group and children together.

    Only this thread's: a hung suite in one worker says nothing about another
    worker's build.
    """
    procs = _current_procs()
    _signal_procs(list(procs), signal.SIGKILL)
    procs.clear()


def terminate_live_procs(grace=5.0):
    """Stop every child and reap each leader, for a run that is exiting.

    SIGTERM first, so make deletes the half-written target it was building
    instead of leaving a truncated object with a fresh mtime for the next
    build to trust; SIGKILL for whatever is still there after `grace`. The
    leaders are reaped with waitpid directly: this runs from a signal handler
    that may have interrupted Popen.communicate() on the same object, and
    Popen's own wait would block on the lock that call holds.
    """
    leaders = [p.pid for p in _all_live_procs()]
    signal_live_procs(signal.SIGTERM)
    deadline = time.monotonic() + grace
    pending = set(leaders)
    while pending and time.monotonic() < deadline:
        for pid in list(pending):
            try:
                done, _ = os.waitpid(pid, os.WNOHANG)
            except ChildProcessError:
                done = pid
            if done:
                pending.discard(pid)
        if pending:
            time.sleep(0.05)
    for pid in leaders:                    # stragglers in a group whose leader left
        try:
            os.killpg(pid, signal.SIGKILL)
        except (ProcessLookupError, PermissionError):
            pass
    for pid in pending:
        try:
            os.waitpid(pid, 0)
        except ChildProcessError:
            pass
    for procs in list(_proc_lists):
        procs.clear()


def catch2_argv(test_bin, filt):
    """The binary and filter, plus `-#` when the filter names file tags.

    Catch2 adds a `[#<source file stem>]` tag to every case only under `-#`;
    without it a `[#test_foo]` filter matches nothing at all.
    """
    return [str(test_bin), filt] + (['-#'] if '[#' in filt else [])


def count_catch2_cases(root, test_bin, filt):
    """How many cases `filt` selects, or None when the binary cannot say."""
    p = subprocess.run(catch2_argv(test_bin, filt) + ['--list-tests'], cwd=root,
                       capture_output=True, text=True)
    m = re.search(r'^(\d+) matching test cases?\s*$', p.stdout, re.M)
    return int(m.group(1)) if m else None


def fit_shards(requested, matched):
    """Shards to run for a filter selecting `matched` cases.

    A shard that matches no case exits non-zero and names no failure, which
    reads as a suite that judged nothing, so a narrow filter gets one shard per
    case and no more. A filter that selects nothing is an operator error, not
    a baseline: raises ValueError.
    """
    if matched == 0:
        raise ValueError('matches no test case')
    return max(1, min(requested, matched))


# A filter is cut into this many Catch2 shards per test process allowed at
# once. A mutant's suite is as slow as its slowest shard, and a few heavy cases
# decide that: small shards, dispatched longest first as slots free up, keep
# one heavy shard from leaving the rest of the slots idle behind it.
SHARDS_PER_SLOT = 4


_CATCH2_FAILURE_SITE = re.compile(r'^(.+:\d+): FAILED:', re.M)


def catch2_failure_sites(output):
    """The `file:line` of every failing assertion a Catch2 run names."""
    return set(_CATCH2_FAILURE_SITE.findall(output))


class Catch2Plan:
    """How the C++ suite is split, and what the baseline measured of each part.

    The split is fixed for the whole run, so every mutant runs the same shards,
    with the same cases side by side, as the baseline that was green.
    """

    def __init__(self, shards, width):
        self.shards = max(1, shards)       # Catch2 --shard-count
        self.width = max(1, width)         # shards run at once, at most
        self.secs = {}                     # shard -> baseline wall seconds
        self.limits = None                 # shard -> mutant timeout seconds
        self.failed_sites = set()          # what the last baseline run named
        # Assertions that failed one baseline run and passed the next. They fail
        # under load with nothing wrong, so they cannot judge a mutant.
        self.flaky = set()

    def order(self):
        """Shard indices, longest baseline first; index order before one."""
        return sorted(range(self.shards), key=lambda i: (-self.secs.get(i, 0.0), i))


def run_catch2(root, test_bin, filt, plan, log, scale=1.0):
    """(state, reason, who) for the C++ suite. Stops at the first failing case.

    Every shard is read for a failing assertion of its own. One that names one
    has detected the mutant whatever the others did, so the shards still
    running are stopped then; one that exits non-zero and names none has
    judged nothing, and the run says so rather than inferring a detection from
    its exit code. A shard still running at its limit (`plan.limits`, times
    `scale`) has deadlocked rather than failed, which is a detection of its own.
    `who` names that shard. Each shard's wall time goes to `plan.secs` when the
    plan has no limits yet: that run is the baseline.

    The first shard runs on the slot the caller already holds; each one beside
    it takes a jobserver token, without waiting, and gives it back when no
    shard is left to start.
    """
    argv = catch2_argv(test_bin, filt) + ['-x', '1']
    pending = [(i, 'the catch2 suite' if plan.shards <= 1 else f'catch2 shard {i}',
                argv if plan.shards <= 1
                else argv + ['--shard-count', str(plan.shards), '--shard-index', str(i)])
               for i in plan.order()]
    measuring = plan.limits is None
    running, tokens = [], []
    detected, unexplained, hung = None, '', ''

    def reap(entry, kill=False):
        i, who, p, out_f, t0, _ = entry
        if kill:
            _signal_procs([p], signal.SIGKILL)
        p.wait()
        untrack_proc(p)
        out_f.seek(0)
        out = out_f.read()
        out_f.close()
        log.write(out)
        if measuring and not kill:
            plan.secs[i] = time.monotonic() - t0
        return out

    try:
        while (pending or running) and not RUN_STATE.out_of_time:
            while pending and len(running) < plan.width:
                if len(running) >= 1 + len(tokens):
                    tok = JOBS.try_token()
                    if tok is None:
                        break
                    tokens.append(tok)
                i, who, cmd = pending.pop(0)
                # A file, not a pipe: a shard nobody is reading yet must never
                # stall on a full pipe and read as a hang.
                out_f = tempfile.TemporaryFile(mode='w+', encoding='utf-8',
                                               errors='replace')
                p = tracked_proc(cmd, root, stdout=out_f)
                limit = None if measuring else plan.limits[i] * scale
                running.append((i, who, p, out_f, time.monotonic(), limit))
            finished = [e for e in running if e[2].poll() is not None]
            for entry in finished:
                running.remove(entry)
                out = reap(entry)
                state, why = suite_outcome('catch2', entry[2].returncode, out, entry[1])
                sites = catch2_failure_sites(out)
                if measuring:
                    plan.failed_sites |= sites
                if state == DETECTED and sites and sites <= plan.flaky:
                    state = GREEN
                if state == DETECTED:
                    detected = (entry[0], sites)
                elif state == INCONCLUSIVE and not unexplained:
                    unexplained = why
            if detected:
                break
            now = time.monotonic()
            late = [e for e in running if e[5] is not None and now - e[4] > e[5]]
            if late:
                hung = f'{late[0][1]} ({late[0][5]:.0f}s)'
                break
            while tokens and len(tokens) > max(0, len(running) - 1) and not pending:
                JOBS.give(tokens.pop())
            if not finished:
                time.sleep(0.05)
    finally:
        # A detection or a hang settles the suite, and a deadline or a stop
        # ends it: whatever is still running is about nothing now.
        for entry in running:
            reap(entry, kill=True)
        for tok in tokens:
            JOBS.give(tok)
    if hung:
        return DETECTED, TIMED_OUT, hung
    if detected:
        return DETECTED, '', detected
    return (INCONCLUSIVE, unexplained, '') if unexplained else (GREEN, '', '')


REPEATED, NOT_REPEATED, REPEAT_UNEXPLAINED = 'repeated', 'not repeated', 'unexplained'


def detection_repeats(root, test_bin, filt, plan, shard, sites):
    """Whether the shard that detected a mutant fails again at the same assertions.

    A wall-clock budget in a test can run out on a machine a pool is loading, with
    the mutant nowhere near it, and `killed` is the verdict nobody re-checks. Run
    at normal CPU priority (its I/O class and any peer's load stay as they are, so
    a flake can still repeat) under twice the shard's limit. A failure elsewhere
    leaves these assertions unconfirmed, and the suite's re-run judges the other.
    A crash or a stall names no failure, so it says nothing either way.
    """
    argv = catch2_argv(test_bin, filt) + ['-x', '1']
    if plan.shards > 1:
        argv += ['--shard-count', str(plan.shards), '--shard-index', str(shard)]
    with normal_priority(), tempfile.TemporaryFile(mode='w+', encoding='utf-8',
                                                   errors='replace') as out_f:
        p = tracked_proc(argv, root, stdout=out_f)
        try:
            p.wait(timeout=plan.limits[shard] * 2)
        except subprocess.TimeoutExpired:
            _signal_procs([p], signal.SIGKILL)
            p.wait()
            return REPEAT_UNEXPLAINED
        finally:
            untrack_proc(p)
        out_f.seek(0)
        out = out_f.read()
    if suite_detected('catch2', out):
        return REPEATED if not sites or catch2_failure_sites(out) & sites else NOT_REPEATED
    return REPEAT_UNEXPLAINED if p.returncode != 0 else NOT_REPEATED


def run_confirmed(suites, name):
    """One suite run, and a second one when the first judged nothing.

    The mutant is still in the working tree, so a re-run costs a suite and no
    build -- the cheap half of a mutant. A runner that exits without naming a
    failing test is most often hiding a green run, and a green re-run is the
    verdict that FAILS the gate, so asking again resolves the common case in the
    safe direction. A second non-verdict is reported as one rather than guessed.
    """
    state, why = suites.run(name)
    if state != INCONCLUSIVE:
        return state, why
    note(f'[{why}; confirming] ')
    again, why_again = suites.run(name)
    if again != INCONCLUSIVE:
        return again, why_again
    return INCONCLUSIVE, f'{why}, and again on a re-run'


def judge(suites, names):
    """(state, reason) over every suite that can see one hunk.

    A detection anywhere is a kill and ends the question. Otherwise a runner
    that judged nothing outranks the ones that came back green: a suite that
    could not report cannot contribute a pass.
    """
    unexplained = ''
    for name in names:
        state, why = run_confirmed(suites, name)
        if state == DETECTED:
            return DETECTED, why
        if state == INCONCLUSIVE and not unexplained:
            unexplained = why
    return (INCONCLUSIVE, unexplained) if unexplained else (GREEN, '')


class Suites:
    """The runnable suites, and which of them this machine actually has.

    A missing runner is reported, never treated as a pass: `bats not installed`
    reaching the report as a green tooling mutant would be the same laundering
    this gate exists to stop.
    """

    def __init__(self, root, args, log):
        self.args, self.log = args, log
        self._set_root(root)
        self.jobs = max(1, args.jobs)
        self._pytest_gap = None
        # suite name -> seconds one suite run may take. Empty until the
        # baseline has run that suite, so the baseline itself is untimed: it
        # is the measurement the limit is derived from. The C++ suite's limits
        # are per shard, in its plan.
        self.timeouts = {}
        self.catch2 = Catch2Plan(args.shards, args.shards)
        # suite -> cases already red at baseline here (bats, pytest). They cannot
        # judge a mutant, so a mutant is detected only by a case that was green.
        self.known_red = {}
        # Wall seconds of the last suite run, excluding any binary-recovery
        # build before it: what adopt_baseline() measures.
        self.last_secs = None
        self.last_output = ''             # what the last bats/pytest run printed
        # (tree_root, log) -> Suites for the whole of --tests, in that tree; or None.
        self.wider = None
        # (tree_root, log) -> Suites for the [slow] cases this filter leaves
        # out, in that tree; or None when it leaves none out.
        self.slow = None

    def _set_root(self, root):
        self.root = root
        self.catch2_bin = root / 'build' / 'bin' / 'helix-tests'
        # The python gates are run from the repo venv, which is where their
        # dependencies are installed; a bare python3 misses them and reports the
        # import failure as a red baseline.
        venv = root / '.venv' / 'bin' / 'python3'
        self.python = str(venv) if venv.is_file() else 'python3'

    def for_tree(self, root, log):
        """The same suites, limits and plan, run in another copy of the tree."""
        other = copy.copy(self)
        other.log = log
        other._set_root(root)
        return other

    def missing(self, name):
        """Why this suite cannot run here, or '' when it can.

        Each check asks after the runner the way `run()` will invoke it. `bats`
        is executed as itself, so finding it on PATH is the whole question;
        pytest is executed as a module of an interpreter, so an interpreter
        existing answers nothing about it.
        """
        if name == 'catch2':
            # Always available: the binary is a thing this machine can make, and
            # ensure_catch2_binary() makes it for any hunk that finds it absent.
            return ''
        if name == 'bats':
            if not suite_paths(self.args.shell_tests):
                return ''                     # this group has no bats file to run
            if not shutil.which('bats'):
                return 'bats is not installed'
            gone = [t for t in suite_paths(self.args.shell_tests) if not (self.root / t).exists()]
            return f'no {gone[0]}' if gone else ''
        if name == 'pytest':
            if not suite_paths(self.args.python_tests):
                return ''
            gap = self._pytest_gap_reason()
            if gap:
                return gap
            gone = [t for t in suite_paths(self.args.python_tests) if not (self.root / t).exists()]
            return f'no {gone[0]}' if gone else ''
        return f'unknown suite {name}'

    def _pytest_gap_reason(self):
        """'' when `<python> -m pytest` can actually start, else why it cannot.

        An interpreter without pytest installed fails at import, which the run
        would otherwise read as a RED BASELINE and blame on the change. The
        answer cannot move during a run, so the probe is taken once.
        """
        if self._pytest_gap is None:
            if self.python == 'python3' and not shutil.which('python3'):
                self._pytest_gap = 'python3 is not installed'
            elif run([self.python, '-c', 'import pytest'], cwd=self.root).returncode != 0:
                self._pytest_gap = f'pytest is not importable by {self.python}'
            else:
                self._pytest_gap = ''
        return self._pytest_gap

    def ensure_catch2_binary(self):
        """Build the binary when it is absent, and say so. Returns seconds, or None.

        The Catch2 suite needs the binary even for a hunk whose strategy needs no
        build: a `data` mutant is live off the source tree, but the suite that
        judges it is still a compiled program. The binary can also go missing for
        reasons this run did not cause, at any point in a run that lasts hours,
        so the question is asked before every Catch2 run rather than once.

        Rebuilding is the recovery, not just a check. The link never leaves the
        binary missing (it renames a complete one into place), but a peer make
        in this tree can remove it after this one linked: prune-orphan-test-objs
        deletes it whenever a test source is gone, and clean-tests deletes it
        outright. The next build links it again and keeps it.
        """
        if self.catch2_bin.is_file():
            return None
        _, secs = build(self.root, self.jobs, self.log)
        if RUN_STATE.out_of_time:
            raise OutOfTime()                 # the deadline stopped this build
        if not self.catch2_bin.is_file():
            raise BuildUnavailable(
                f'{self.catch2_bin} is not there after a build, so the Catch2 '
                f'suite cannot start.\n'
                f'  In {self.args.log}, "[LD] helix-tests" then "Unit test binary '
                f'ready" with no\n'
                f'  "Test linking failed!" means the link succeeded and something '
                f'removed the\n'
                f'  output since: prune-orphan-test-objs or clean-tests '
                f'(mk/tests.mk) in a peer make against this tree.\n'
                f'  Rerun with no other make running here.\n'
                f'  Anything else in that log means the build itself failed, and '
                f'it says how.')
        # Named where it happens: a hunk whose strategy is meant to cost no build
        # paying for one is a fact about the tree, not about the hunk.
        note(f'[test binary rebuilt, {secs:.0f}s] ')
        return secs

    def adopt_baseline(self, name, secs):
        """Set a suite's mutant timeout from its measured baseline run; returns
        (shortest, longest) limit.

        Five times a green baseline absorbs the confirming re-run and shard
        scheduling noise while staying far from hang territory; the 60s floor
        keeps a fast baseline from making every mutant twitchy. The C++ suite
        is timed shard by shard, so a hang is measured against its own shard
        however many slots the mutant's run happens to get.
        """
        def limit(t):
            return self.args.timeout or max(60.0, 5.0 * t)
        if name == 'catch2':
            plan = self.catch2
            plan.limits = {i: limit(plan.secs.get(i, secs)) for i in range(plan.shards)}
            return min(plan.limits.values()), max(plan.limits.values())
        self.timeouts[name] = limit(secs)
        return self.timeouts[name], self.timeouts[name]

    def _run_group(self, cmd, name, who, timeout):
        """(state, reason) for one runner process, a hang included.

        The runner is killed with its whole group at the timeout: bats farms
        files out to workers, and a runner killed alone leaves them running.
        """
        p = tracked_proc(cmd, self.root)
        try:
            out, _ = p.communicate(timeout=timeout)
        except subprocess.TimeoutExpired:
            kill_live_procs()
            out, _ = p.communicate()
            self.log.write(out or '')
            return DETECTED, TIMED_OUT
        finally:
            untrack_proc(p)
        out = out or ''
        self.log.write(out)
        self.last_output = out
        known = self.known_red.get(name)
        if known:
            failing = failing_tests(name, out)
            if failing - known:
                return DETECTED, ''
            if failing:
                return GREEN, ''          # only the cases red at baseline failed
        return suite_outcome(name, p.returncode, out, who)

    def _dispatch(self, name, scale):
        """(state, reason, who) for one runner invocation, no recovery around it.

        `who` names what hung when the reason is a timeout."""
        if name == 'catch2':
            return run_catch2(self.root, self.catch2_bin, self.args.tests,
                              self.catch2, self.log, scale=scale)
        limit = self.timeouts.get(name)
        timeout = None if limit is None else limit * scale
        if name in ('bats', 'pytest') and not suite_paths(
                self.args.shell_tests if name == 'bats' else self.args.python_tests):
            # Nothing of this suite names the file: the group's other suite judges it.
            return GREEN, '', ''
        if name == 'bats':
            cmd = ['bats']
            extra = []
            if shutil.which('parallel'):
                # Slots beyond the one this run holds are jobserver tokens.
                extra = [t for t in (JOBS.try_token() for _ in range(self.jobs - 1))
                         if t is not None]
                # bats refuses --no-parallelize-within-files below --jobs 2.
                if extra:
                    cmd += ['--jobs', str(1 + len(extra)), '--no-parallelize-within-files']
            cmd += suite_paths(self.args.shell_tests)
            try:
                state, why = self._run_group(cmd, name, 'the bats suite', timeout)
            finally:
                for t in extra:
                    JOBS.give(t)
            return state, why, f'{name} ({timeout:.0f}s)' if why == TIMED_OUT else ''
        if name == 'pytest':
            state, why = self._run_group(
                [self.python, '-m', 'pytest', *suite_paths(self.args.python_tests), '-q', '-x',
                 *[a for node in sorted(self.known_red.get('pytest', ()))
                   for a in ('--deselect', node)]],
                name, 'pytest', timeout)
            return state, why, f'{name} ({timeout:.0f}s)' if why == TIMED_OUT else ''
        raise AssertionError(name)

    def _run_once(self, name, scale):
        """One suite run, timed. The binary-recovery build sits outside the
        clock, so a relink does not read as suite time and inflate the limit
        derived from it."""
        if name == 'catch2':
            self.ensure_catch2_binary()
        t0 = time.monotonic()
        state, why, who = self._dispatch(name, scale)
        self.last_secs = time.monotonic() - t0
        return state, why, who

    def run(self, name):
        """(state, reason): what one run of this suite establishes.

        A run that hits its timeout is asked once more at twice the limit: a
        machine under load can outrun a deadline with nothing hung, so one
        stall is not a detection. Only a second hang confirms the kill, and
        a re-run that completes is judged by what it actually reported. The
        re-run goes at normal priority: a run yielding to everything else on
        the host has no bound on how long it can be starved.
        """
        state, why, who = self._run_repeated(name, 1.0)
        if why != TIMED_OUT:
            return state, why
        note(f'[{who} hit its limit; re-running at 2x] ')
        with normal_priority():
            state, why, _ = self._run_repeated(name, 2.0)
        return state, why

    def _run_repeated(self, name, scale):
        """One suite run whose detection, if any, has repeated.

        A failure that does not repeat judges nothing from then on, and the shards
        stopped at it have still to run, so the suite runs again. Each pass sets
        aside at least one more assertion, so this ends.
        """
        while True:
            state, why, who = self._run_once(name, scale)
            if (state != DETECTED or why or name != 'catch2' or not self.catch2.limits
                    or RUN_STATE.out_of_time):
                return state, why, who
            shard, sites = who
            outcome = detection_repeats(self.root, self.catch2_bin, self.args.tests,
                                        self.catch2, shard, sites)
            if outcome == REPEATED:
                return state, why, who
            named = ', '.join(sorted(sites)) or 'a failure naming no assertion'
            if outcome == REPEAT_UNEXPLAINED or not sites:
                return INCONCLUSIVE, f'{named} failed, and its repeat named no failure', ''
            set_flaky_aside(self.catch2, sites)
            note(f'[{named} failed once and not again] ')


def establish_baseline(suites, needed):
    """Run `needed` once on the baseline and adopt their limits.

    Raises BaselineRefused when a suite cannot judge a mutant: a red one makes
    every mutant read as killed, and one that cannot report judges nothing.
    """
    args = suites.args
    started = {}
    # fit_shards narrows args.shards below; the record is keyed on what was asked for.
    asked_shards = args.shards
    if 'catch2' in needed:
        # Counting the cases is part of what the catch2 baseline costs.
        check_baseline_affordable(suites.root, 'catch2', args)
        started['catch2'] = time.monotonic()
        suites.ensure_catch2_binary()
        matched = count_catch2_cases(suites.root, suites.catch2_bin, args.tests)
        if RUN_STATE.out_of_time:
            write_baseline_record(suites.root, baseline_record_key('catch2', args, asked_shards),
                                  time.monotonic() - started['catch2'], at_least=True)
            raise OutOfTime()
        if matched is not None:
            try:
                args.shards = fit_shards(args.shards, matched)
                suites.catch2 = Catch2Plan(
                    fit_shards(args.shards * SHARDS_PER_SLOT, matched), args.shards)
            except ValueError as e:
                raise NoCasesMatch(
                    f'--tests {args.tests!r} {e}. Check the tag spelling '
                    f'with: build/bin/helix-tests {args.tests!r} --list-tests') from e
            print(f'  catch2: {matched} case(s) match {args.tests!r}, '
                  f'{suites.catch2.shards} shard(s), up to {args.shards} at once')
    for suite in sorted(needed):
        if suite not in started:
            check_baseline_affordable(suites.root, suite, args)
            started[suite] = time.monotonic()
        state, why = suites.run(suite)
        if RUN_STATE.out_of_time:
            write_baseline_record(suites.root, baseline_record_key(suite, args, asked_shards),
                                  time.monotonic() - started[suite], at_least=True)
            raise OutOfTime()
        if state == DETECTED and suite == 'catch2':
            # A wall-clock budget in a test can run out on a machine this run
            # shares, and one such case must not cost a night's run its filter.
            # Asked once more, at normal priority; red twice is a red tree.
            plan = suites.catch2
            seen, plan.failed_sites = plan.failed_sites, set()
            with normal_priority():
                state, why = suites.run(suite)
            if RUN_STATE.out_of_time:
                raise OutOfTime()
            if state == GREEN:
                set_flaky_aside(plan, seen)
                print(f'  catch2: red once and green on a re-run, so these judge no mutant: '
                      f'{", ".join(sorted(seen))}', flush=True)
        if state == DETECTED and suite in ('bats', 'pytest'):
            state = adopt_baseline_reds(suites, suite)
            if RUN_STATE.out_of_time:
                raise OutOfTime()
        if state == DETECTED:
            raise BaselineRefused(f'baseline {suite} suite is RED. Fix it first, or every '
                                  f'mutant will read as killed. See {args.log}')
        if state == INCONCLUSIVE:
            # No re-run here: the baseline exists to show the harness works, and
            # a runner that cannot report is a reason to stop rather than to ask
            # a second time.
            raise BaselineRefused(f'baseline {suite} suite judged nothing - {why}. Every '
                                  f'mutant would be measured by a suite that cannot report. '
                                  f'See {args.log}')
        # From the start of this baseline: the case count and any re-run are its cost too.
        write_baseline_record(suites.root, baseline_record_key(suite, args, asked_shards),
                              time.monotonic() - started[suite])
        lo, hi = suites.adopt_baseline(suite, suites.last_secs)
        span = f'{lo:.0f}s' if round(lo) == round(hi) else f'{lo:.0f}-{hi:.0f}s'
        per = ' per shard' if suite == 'catch2' and suites.catch2.shards > 1 else ''
        print(f'  {suite} green ({suites.last_secs:.0f}s; mutant timeout {span}{per})', flush=True)


class FilterBaselines:
    """One baseline per filter for a --pool run, taken the first time a hunk needs it.

    Each runs in the tree the run started in, which no mutant ever touches, so a
    worker can take one between mutants whatever its own copy holds. A refusal is
    kept: every hunk of that filter is unjudged, and every other filter carries on.
    """

    def __init__(self, root, args, log, key_of, needed_of):
        self.root, self.args, self.log = root, args, log
        self.key_of, self.needed_of = key_of, needed_of
        self.whole_key = (args.tests, '', '')
        needed_of.setdefault(self.whole_key, {'catch2'})
        self.slow_key_of = {}
        for key in list(needed_of):
            companion = slow_companion(key[0])
            if companion:
                self.slow_key_of[key] = (companion, '', '')
                needed_of.setdefault(self.slow_key_of[key], {'catch2'})
        self.locks = {key: threading.Lock() for key in needed_of}
        self.results = {}
        self._log_lock = threading.Lock()

    def _establish(self, key):
        args = copy.copy(self.args)
        args.tests, args.shell_tests, args.python_tests = key
        buf = io.StringIO()
        suites = Suites(self.root, args, buf)
        try:
            establish_baseline(suites, self.needed_of[key])
        except BaselineUnaffordable as e:
            print(f'  not started for {describe_key(key)}: {e}', flush=True)
            return e
        except NoCasesMatch as e:
            # A [slow] companion selecting nothing means the files hold no [slow]
            # case, which is no failure; a filter someone asked for is a typo.
            if key not in self.slow_key_of.values():
                print(f'  FAIL for {describe_key(key)}: {e}', flush=True)
            return e
        except BaselineRefused as e:
            print(f'  FAIL for {describe_key(key)}: {e}', flush=True)
            return e
        finally:
            with self._log_lock:
                self.log.write(f'\n===== baseline {describe_key(key)} =====\n')
                self.log.write(buf.getvalue())
                self.log.flush()
        return suites

    def suites_for(self, h):
        """The established Suites judging this hunk; raises BaselineRefused."""
        return self._established(self.key_of[h['file']])

    def _established(self, key):
        with self.locks[key]:
            if key not in self.results:
                self.results[key] = self._establish(key)
        if isinstance(self.results[key], BaselineRefused):
            raise self.results[key]
        return self.results[key]

    def take_whole_suite_first(self, hunks):
        """The whole suite's baseline now, when any hunk or survivor will need it."""
        if self.args.confirm_survivors or any(self.key_of[h['file']] == self.whole_key
                                              for h in hunks):
            try:
                self._established(self.whole_key)
            except BaselineUnaffordable:
                pass              # named by _establish; its hunks read unjudged

    def wider_for(self, h, plan, tree_root, log):
        """() -> the whole suite's Suites in this tree, or None when `h` has it already.

        A callable, so a run with no survivor never pays that baseline.
        """
        if ('catch2' not in plan['suites'] or not self.args.confirm_survivors
                or self.key_of[h['file']] == self.whole_key):
            return None
        return lambda: self._established(self.whole_key).for_tree(tree_root, log)

    def slow_for(self, h, plan):
        """(tree_root, log) -> the Suites of the [slow] cases this hunk's filter
        leaves out, in that tree; None when it leaves none out, or when no C++
        suite judges the hunk at all.

        A callable for the same reason as wider_for(): a filter's companion
        baseline is taken the first time one of its mutants is green.
        """
        slow_key = self.slow_key_of.get(self.key_of[h['file']])
        if 'catch2' not in plan['suites'] or slow_key is None:
            return None

        def slow(tree_root, log):
            try:
                return self._established(slow_key).for_tree(tree_root, log)
            except BaselineRefused:
                return None              # named by _establish
        return slow


# THE TREE AND THE BINARY A VERDICT IS ABOUT
#
# A mutant's verdict is only about that mutant if the suite ran against a tree
# holding exactly its reversion, and a binary built from that tree. Two things
# can silently break that, and both borrow the PREVIOUS hunk's red: a restore
# that does not land leaves the previous reversion in a source file, and a build
# that reports success without relinking leaves the previous mutant's binary in
# place. Neither is visible in the verdict, so each is checked directly.
UNBUILT_MUTANT = ('the build reported success and left the test binary '
                  'untouched, so the suite ran a binary this mutant is not in')
# A source file gone from the tree does not make the binary out of date, so make
# keeps the old object linked and any suite would judge the unreverted code.
DELETED_SOURCE = 'its revert deletes a new source file, which no build takes out of the binary'


class TreeDrift(RuntimeError):
    """A file the run may mutate stopped matching the tree the run started from.

    A reversion left in place makes the NEXT hunk's suite red for the PREVIOUS
    hunk's reason, and the verdict is recorded against the wrong hunk. There is
    no verdict left worth reporting, so this stops the run.
    """


def binary_fingerprint(path):
    """What identifies this build of the test binary, or None when it is absent.

    Size and modification time rather than a content digest: the question is
    whether the build wrote a new binary at all, which is precisely what a make
    with nothing to do answers differently from a link, and digesting gigabytes
    twice per mutant buys nothing over that.
    """
    try:
        st = path.stat()
    except OSError:
        return None
    return st.st_size, st.st_mtime_ns


def file_mode(path):
    """The permission bits of `path`, or None when it is not a file."""
    return stat.S_IMODE(path.stat().st_mode) if path.is_file() else None


def restore_file(root, rel, original, mode=None):
    """Put one file back the way the run found it: its bytes, and its `mode`
    when given, since `git apply` writes a file anew with the umask's bits.

    touch(1)ed because make compares mtimes: a byte-identical restore with an
    older mtime leaves make nothing to do, and the next mutant's suite runs the
    previous mutant's binary.

    Returns whether anything had to be written. A file already holding its
    original bytes and mode is left alone, mtime included: it never held a
    mutant, so no build has seen one, and touching it would only recompile it.
    """
    target = root / rel
    current = target.read_bytes() if target.is_file() else None
    if current == original and (mode is None or file_mode(target) in (None, mode)):
        return False
    if original is None:
        target.unlink(missing_ok=True)
        return True
    if current != original:
        target.write_bytes(original)
        os.utime(target, None)
    if mode is not None:
        target.chmod(mode)
    return True


def verify_pristine(root, pristine, when):
    """Raise unless every mutable file still matches what the run captured.

    Checked across ALL of them rather than the one last mutated: a restore that
    did not land is invisible in the file the next hunk is about.

    Nothing is written back. What is on disk may be a reversion this run failed
    to undo or an edit another session made to a shared tree mid-run, and from
    here the two are indistinguishable -- overwriting would destroy the second to
    repair the first.
    """
    drift = [rel for rel, want in sorted(pristine.items())
             if ((root / rel).read_bytes() if (root / rel).is_file() else None) != want]
    if drift:
        raise TreeDrift(
            f'{", ".join(drift)} no longer matches the tree this run started '
            f'from ({when}).\n'
            f'  A reversion left in place makes the next hunk\'s suite red for '
            f'this hunk\'s reason,\n'
            f'  so no verdict from here on would be about its own hunk.\n'
            f'  Nothing was written back: check `git diff` against what you '
            f'expect before rerunning.')


class TreeGuard:
    """The bytes every mutable file held when the run started, and which of
    those files may hold a mutant right now.

    A file is marked before its hunk is reversed and cleared after it is put
    back, so a stop at any instant in between, a signal handler included,
    knows exactly what to restore.
    """

    def __init__(self, root):
        self.root, self.pristine, self.dirty = root, {}, set()
        self.lock = threading.RLock()  # the stop handler may interrupt its holder
        self.modes = {}
        # A restored source leaves its mutant in the binary until the next build.
        self.binary_holds_mutant = False

    def capture(self, rel):
        target = self.root / rel
        self.pristine.setdefault(rel, target.read_bytes() if target.is_file() else None)
        self.modes.setdefault(rel, file_mode(target))

    def mark(self, rel):
        self.dirty.add(rel)

    def restore(self, rel):
        with self.lock:
            restore_file(self.root, rel, self.pristine[rel], self.modes.get(rel))
            self.dirty.discard(rel)

    def restore_all(self):
        """Restore every marked file; the paths that needed writing."""
        written = [rel for rel in sorted(self.dirty)
                   if restore_file(self.root, rel, self.pristine[rel], self.modes.get(rel))]
        self.dirty.clear()
        return written


# THE PROVEN-COMMIT RECORD (see "THE DELTA SINCE A PROVEN COMMIT")
PROOF_REF = 'refs/notes/mutate-proven'


def proven_commits(root):
    """Every commit a run has recorded as proven."""
    r = run(['git', 'notes', '--ref', PROOF_REF, 'list'], cwd=root)
    if r.returncode != 0:
        return set()
    return {parts[1] for parts in (ln.split() for ln in r.stdout.splitlines())
            if len(parts) == 2}


def latest_proven(root, base):
    """The newest proven commit in base..HEAD, or None."""
    proven = proven_commits(root)
    if not proven:
        return None
    r = run(['git', 'rev-list', 'HEAD', f'^{base}'], cwd=root)
    if r.returncode != 0:
        return None
    return next((sha for sha in r.stdout.split() if sha in proven), None)


def tests_weakened_since(root, sha):
    """True when the tree removes or edits a line under tests/ that `sha` had.

    A proof is the record that tests killed each mutant. A delta that only adds
    tests leaves those kills standing; one that edits or deletes a test can
    undo one, and only the full range would show it.
    """
    r = run(['git', 'diff', '-U0', sha, '--', 'tests/'], cwd=root)
    return any(ln.startswith('-') and not ln.startswith('---')
               for ln in r.stdout.splitlines())


NOTE_UNCOVERED = 'not-covered: '


def proof_uncovered(root, sha):
    """The NOT COVERED paths a proof was recorded with, from its note."""
    r = run(['git', 'notes', '--ref', PROOF_REF, 'show', sha], cwd=root)
    if r.returncode != 0:
        return []
    return [ln[len(NOTE_UNCOVERED):].strip() for ln in r.stdout.splitlines()
            if ln.startswith(NOTE_UNCOVERED)]


def proof_message(summary, uncovered_paths):
    """A note body: the summary line, then one line per NOT COVERED path."""
    return '\n'.join([summary] + [NOTE_UNCOVERED + p_ for p_ in sorted(set(uncovered_paths))])


def record_proof(root, message, head):
    """(recorded, why not) for noting `head`, the commit the hunks came from.

    Refused when HEAD moved during the run (the hunks were not that commit's),
    when the tracked tree differs from it, or when an untracked file sits where
    a build or a suite would read it: any of those means what was proven is not
    the commit the note would name.
    """
    now = run(['git', 'rev-parse', 'HEAD'], cwd=root).stdout.strip()
    if now != head:
        return False, f'HEAD moved during the run ({head[:12]} -> {now[:12]})'
    if run(['git', 'diff', '--quiet', '--ignore-submodules=all', 'HEAD'], cwd=root).returncode != 0:
        return False, 'the tracked tree differs from HEAD, so HEAD is not what was proven'
    untracked = run(['git', 'ls-files', '--others', '--exclude-standard', '--',
                     'tests', 'src', 'include'], cwd=root).stdout.split()
    if untracked:
        return False, (f'untracked files under tests/, src/ or include/ ({untracked[0]}'
                       f'{" ..." if len(untracked) > 1 else ""}) were part of what ran')
    r = run(['git', 'notes', '--ref', PROOF_REF, 'add', '-f', '-m', message, head], cwd=root)
    if r.returncode != 0:
        return False, (r.stdout.strip().splitlines() or ['git notes failed'])[-1]
    return True, ''


# EXTRACTIONS
#
# A refactor that moves code into a new file reverts badly. Each hunk that swaps
# inline code for a call into the new file restores, when reverted, the code that
# moved, which behaves the same, so it survives; each hunk of the new file is
# uncompilable, since its callers still need it. Neither verdict says whether a
# test watches the moved logic. The summary names that shape: a survivor that
# introduces a name an added file declares (one the file's pre-image does not
# have), grouped by the added file, with that file's hunks no revert could judge
# and the --inside run that mutates its added lines instead.
_IDENT = re.compile(r'[A-Za-z_]\w*')
_DECLARED_FUNC = re.compile(
    r'^\s*(?!(?:return|else|new|delete|throw|co_return|case|goto)\b)[\w:<>,]+'
    r'(?:\s*[*&]+\s*|\s+)(?:\w+::)*(\w+)\s*\(', re.M)
_DECLARED_TYPE = re.compile(r'\b(?:class|struct|enum(?:\s+class)?|namespace|using)\s+(\w+)')
# A member or variable: `std::optional<bool> motion_detected;`, `int n = 0;`.
_DECLARED_VAR = re.compile(
    r'^\s*(?!(?:return|else|delete|throw|co_return|case|goto|using|typedef)\b)'
    r'[\w:]+(?:<[^;()]*>)?(?:\s*[*&]+\s*|\s+)(\w+)\s*(?:=[^;]*|\{[^;]*\})?;', re.M)


def text_at(root, rev, path):
    """`path`'s text at `rev`, or '' when it did not exist there."""
    r = run(['git', 'show', f'{rev}:{path}'], cwd=root)
    return r.stdout if r.returncode == 0 else ''


def added_files(hunks):
    """The paths whose hunks the diff adds from nothing."""
    return {h['file'] for h in hunks if '\n--- /dev/null' in '\n' + h['patch']}


def declared_names(text):
    """The functions, types, members and variables a source declares."""
    return (set(_DECLARED_FUNC.findall(text)) | set(_DECLARED_TYPE.findall(text))
            | set(_DECLARED_VAR.findall(text)))


def extraction_targets(survivors, added_texts, pre_texts):
    """{survivor label: added file} for each survivor hunk that replaces code (it
    removes a line as well as adding one) and whose added lines bring in a name
    (four characters or more) the file did not have and an added file declares.
    A hunk that only adds a call is new behaviour, not moved code. A name an added
    header declares is credited to the added source of the same stem, the file
    whose lines --inside can mutate. `added_texts` and `pre_texts` map paths to
    their text."""
    by_kind = sorted(added_texts, key=lambda p: (p.endswith(HEADER_SUFFIXES), p))
    declared = [(path, declared_names(added_texts[path])) for path in by_kind]
    sources = {Path(p).stem: p for p in by_kind if not p.endswith(HEADER_SUFFIXES)}
    out = {}
    for h in survivors:
        pre = pre_texts.get(h['file'])
        if h['file'] in added_texts or not pre:
            continue
        if not any(line.startswith('-') and line[1:].strip() for line in h['body'][1:]):
            continue
        had = set(_IDENT.findall(pre))
        new_names = {n for line in h['body'] if line.startswith('+')
                     for n in _IDENT.findall(line[1:]) if len(n) >= 4 and n not in had}
        for path, names in declared:
            if new_names & names:
                out[f"{h['file']}:{h['line']}"] = sources.get(Path(path).stem, path)
                break
    return out


def extraction_report(targets, unjudged):
    """The summary's lines for `targets` (extraction_targets), given the label of
    every hunk its revert could not judge; [] when there are none."""
    if not targets:
        return []
    lines = [f'EXTRACTION: {len(targets)} survivor(s) replace code with a call into a file '
             'this diff adds. A revert restores the code it replaced, which likely '
             'behaves the same, so their survival says little about whether a test '
             'watches the moved logic:']
    for added in sorted(set(targets.values())):
        callers = sorted((label for label, t in targets.items() if t == added),
                         key=lambda x: (x.rsplit(':', 1)[0], int(x.rsplit(':', 1)[1])))
        lines.append(f'  {added} <- {", ".join(callers)}')
        inside = [u for u in unjudged if u.rsplit(':', 1)[0] == added]
        if inside:
            lines.append(f'    {len(inside)} hunk(s) inside {added} cannot be judged by a '
                         'revert.')
        lines.append(f'    --inside N --only {added} mutates the lines it adds instead.')
    return lines


# The progress line each verdict gets. `killed` is deliberately the quiet one:
# it is the expected outcome, and everything else wants reading.
LOUD_VERDICT = {'survived': 'SURVIVED', 'inconclusive': 'INCONCLUSIVE'}


def verdict_line(verdict, note):
    if verdict == 'unreversible':
        return 'unreversible (hunk would not reverse cleanly)'
    if verdict == 'uncompilable':
        return f'uncompilable ({note})'
    if verdict == 'survived':
        return 'SURVIVED  <-- no test detects this change'
    if verdict == 'inconclusive':
        return f'INCONCLUSIVE  <-- {note}'
    if verdict == 'killed (timeout)':
        return 'killed (timeout)  <-- the suite hung, which is a detection'
    return 'killed'


STOP_SIGNALS = (signal.SIGINT, signal.SIGTERM, signal.SIGHUP)

# How long a deadline stop gives make and the suites to exit on SIGTERM before
# they are sent SIGKILL.
STOP_GRACE_SECS = 10.0


def install_stop_handlers(guards, log_holder):
    """SIGINT, SIGTERM and SIGHUP: stop children, restore the tree, exit.

    Installed before anything is built, so no window exists in which a signal
    takes the interpreter down without restoring. The handler does the restore
    itself and leaves with os._exit rather than unwinding: an exception raised
    into an arbitrary frame can land inside the restore it is meant to protect,
    and `finally` blocks downstream of that frame would start new work.
    """
    def stop(signum, _frame):
        for sig in STOP_SIGNALS:
            signal.signal(sig, signal.SIG_IGN)       # a second Ctrl-C cannot cut this short
        signal.setitimer(signal.ITIMER_REAL, 0)
        RUN_STATE.stopping = True
        # Held while signalling: a worker thread between Popen and its append
        # finishes first, and every one after it refuses to start a child.
        with _spawn_lock:
            terminate_live_procs()
        # Never released: a worker's own restore must not be half written at the exit.
        for g in list(guards):
            g.lock.acquire()
        restored = [str(g.root / rel) if g.root != guards[0].root else rel
                    for g in list(guards) for rel in g.restore_all()]
        JOBS.give_back_all()
        name = signal.Signals(signum).name
        where = ', '.join(restored) if restored else 'nothing was mutated at the time'
        try:
            print(f'\n\nSTOPPED by {name}: child processes stopped, tree restored '
                  f'({where}).\n'
                  f'  The test binary may hold a mutant: run `make test-build` before '
                  f'trusting it.', flush=True)
            if log_holder:
                log_holder[0].flush()
        except (OSError, ValueError):
            pass          # a closed stdout must not keep the exit from happening
        os._exit(128 + signum)

    for sig in STOP_SIGNALS:
        # nohup's ignored SIGHUP is a deliberate detach; keep honouring it.
        if sig == signal.SIGHUP and signal.getsignal(sig) == signal.SIG_IGN:
            continue
        signal.signal(sig, stop)


def arm_deadline(seconds):
    """Mark the run out of time at `seconds`, and stop its children.

    The handler raises nothing: it sets a flag and sends SIGTERM to every child
    group, so whatever the main flow is waiting on returns, and the loop then
    discards that hunk's result rather than judging it. A child that ignores
    SIGTERM is sent SIGKILL STOP_GRACE_SECS later.
    """
    def on_deadline(_signum, _frame):
        if not RUN_STATE.out_of_time:
            RUN_STATE.out_of_time = True
            signal.setitimer(signal.ITIMER_REAL, STOP_GRACE_SECS)
            signal_live_procs(signal.SIGTERM)
        else:
            signal_live_procs(signal.SIGKILL)

    signal.signal(signal.SIGALRM, on_deadline)
    RUN_STATE.deadline_at = time.monotonic() + max(seconds, 0.001)
    signal.setitimer(signal.ITIMER_REAL, max(seconds, 0.001))


def disarm_deadline():
    signal.setitimer(signal.ITIMER_REAL, 0)
    RUN_STATE.deadline_at = None


class RunBase:
    """What a run measures against, and whether its result may be recorded.

    A proof certifies HEAD, so it may only be written when everything before
    the base is already certified: the base is the fork point, or itself a
    proven commit. Anything else (an arbitrary --base, a --since nobody proved)
    would certify commits the run never mutated.
    """

    def __init__(self, base, why, auto, recordable=True, not_recordable='', carried=()):
        self.base, self.why, self.auto = base, why, auto
        self.recordable, self.not_recordable = recordable, not_recordable
        # NOT COVERED paths the proof this run starts from was recorded with:
        # still unexamined, so they are reported again rather than dropped.
        self.carried = list(carried)


def _same_commit(root, a, b):
    ra = run(['git', 'rev-parse', '--verify', '-q', f'{a}^{{commit}}'], cwd=root).stdout.strip()
    rb = run(['git', 'rev-parse', '--verify', '-q', f'{b}^{{commit}}'], cwd=root).stdout.strip()
    return bool(ra) and ra == rb


def resolve_run_base(root, args):
    """RunBase for this run, or (None, error) when the arguments cannot stand.

    `auto` is whether nothing the author typed chose the base, which is what the
    --max-hunks guard asks.
    """
    fork, fork_why = resolve_base(root, None)
    fork_ok = fork != 'HEAD'
    no_fork = 'no fork point resolved, so the run cannot cover the branch'
    proven_set = proven_commits(root)

    def proven_sha(ref):
        sha = run(['git', 'rev-parse', '--verify', '-q', f'{ref}^{{commit}}'], cwd=root).stdout.strip()
        return sha if sha in proven_set else None

    if args.since:
        if run(['git', 'merge-base', '--is-ancestor', args.since, 'HEAD'],
               cwd=root).returncode != 0:
            return None, (f'--since {args.since} is not an ancestor of HEAD, so the '
                          f'delta since it is not this branch\'s change. Pass the '
                          f'commit the last clean run proved, or --base.')
        why = f'--since {args.since} (only what changed after it)'
        sha = proven_sha(args.since)
        if sha:
            return RunBase(args.since, why, False, carried=proof_uncovered(root, sha))
        return RunBase(args.since, why, False, False,
                       f'--since {args.since} is not a proven commit, so the commits '
                       f'before it were never mutated')
    if args.base:
        base, why = resolve_base(root, args.base)
        sha = proven_sha(base)
        if sha:
            return RunBase(base, why, False, carried=proof_uncovered(root, sha))
        if fork_ok and _same_commit(root, base, fork):
            return RunBase(base, why, False)
        return RunBase(base, why, False, False,
                       f'--base {args.base} is neither the fork point nor a proven commit')
    if args.whole_branch or not fork_ok:
        return RunBase(fork, fork_why, True, fork_ok, no_fork)
    proven = latest_proven(root, fork)
    if not proven:
        return RunBase(fork, fork_why, True)
    if tests_weakened_since(root, proven):
        print(f'proven commit {short_sha(root, proven)} not used: tests/ has lines removed '
              f'or edited since it, which can undo the kills it recorded')
        return RunBase(fork, fork_why, True)
    return RunBase(proven, (f'last commit proven by mutate-diff on this branch '
                            f'(--whole-branch for everything since {short_sha(root, fork)})'),
                   True, carried=proof_uncovered(root, proven))


# INSIDE MUTANTS
#
# Over a long range most hunks of a busy file cannot be reverted alone: one adds
# a helper another calls, one renames a member the rest of the file uses, one
# drops a definition a header still declares. `uncompilable` is the true answer
# to "does this revert build" and says nothing about whether a test watches the
# code. --inside N asks that with a small edit to a line the hunk ADDED, which
# keeps every name in place: negate an `if`, drop a call statement, flip a logical
# or comparison operator or a boolean literal. An edit that does not build is
# passed over for the next, up to INSIDE_MAX_TRIES.
#
# The hunk's verdict stands and the run stays incomplete: one edit
# to one line is not the question a revert asks. Each mutant is reported on its
# own line, and a survivor fails the run like any other survivor. Headers are
# left out, since a mutant there costs every includer's rebuild.
INSIDE_MAX_TRIES = 6
# Nothing a test should pin (logging) or nothing a token edit can compile into a
# different program (compile-time code, declarations of operators).
_INSIDE_SKIP = re.compile(r'\b(?:spdlog|LOG_\w+|assert|static_assert|constexpr|operator|template'
                          r'|lv_tr|HELIX_\w+)\b')
_INSIDE_CALL = re.compile(r'^\s*(?!(?:return|if|for|while|switch|else|case|delete|throw|co_\w+)\b)'
                          r'[A-Za-z_][\w:.\->\[\]]*(?:\(\))?(?:(?:\.|->)\w+)*\s*\(.*\);\s*$')
# (name, pattern, replacement), most telling first; each applies at its first match.
_INSIDE_TOKENS = (
    ('&& to ||', re.compile(r'&&'), '||'),
    ('|| to &&', re.compile(r'\|\|'), '&&'),
    ('== to !=', re.compile(r'=='), '!='),
    ('!= to ==', re.compile(r'!='), '=='),
    ('<= to >', re.compile(r' <= '), ' > '),
    ('>= to <', re.compile(r' >= '), ' < '),
    ('< to >=', re.compile(r' < '), ' >= '),
    ('> to <=', re.compile(r' > '), ' <= '),
    ('true to false', re.compile(r'\btrue\b'), 'false'),
    ('false to true', re.compile(r'\bfalse\b'), 'true'),
)


def code_mask(line):
    """`line` with literal contents blanked and any comment cut, same offsets, or None.

    None for a line a one-line scan cannot read: a raw string, a block comment.
    """
    if 'R"' in line or '/*' in line or '*/' in line:
        return None
    out, quote, i = [], '', 0
    while i < len(line):
        c = line[i]
        if quote:
            if c == '\\':
                out.append('  ')
                i += 2
                continue
            if c == quote:
                quote = ''
                out.append(c)
            else:
                out.append(' ')
        elif line.startswith('//', i):
            break
        else:
            if c in '"\'' and not (c == "'" and i and line[i - 1].isalnum()):
                quote = c
            out.append(c)
        i += 1
    return None if quote else ''.join(out)


def _balanced_close(mask, opening):
    """The index of the `)` closing the `(` at `opening`, or None on this line."""
    depth = 0
    for i in range(opening, len(mask)):
        depth += {'(': 1, ')': -1}.get(mask[i], 0)
        if depth == 0:
            return i
    return None


def inside_edits(line):
    """[(operator name, rewritten line)] for one added line, most telling first."""
    mask = code_mask(line.rstrip('\n'))
    if mask is None or not mask.strip() or mask.lstrip().startswith('#') or _INSIDE_SKIP.search(mask):
        return []
    edits = []
    m = re.search(r'\bif\s*\(', mask)
    if m:
        close = _balanced_close(mask, m.end() - 1)
        if close is not None:
            edits.append(('negate if', f'{line[:m.end()]}!({line[m.end():close]}){line[close:]}'))
    if _INSIDE_CALL.match(mask) and mask.count('(') == mask.count(')'):
        indent = line[:len(line) - len(line.lstrip())]
        edits.append(('drop call', f'{indent};\n'))
    for name, rx, to in _INSIDE_TOKENS:
        m = rx.search(mask)
        if m:
            edits.append((name, f'{line[:m.start()]}{to}{line[m.end():]}'))
    return edits


INSIDE_CALL_MAX_LINES = 12


def multiline_call_end(lines, first):
    """The index of the line ending the call statement that opens at `first`, or None.

    A call whose `(` stays open at the end of its first line: notice and request
    posts are mostly written this way, and dropping one is what a test should see.
    """
    head = code_mask(lines[first].rstrip('\n'))
    if head is None or _INSIDE_SKIP.search(head) or head.count('(') <= head.count(')'):
        return None
    masks = [head]
    for at in range(first + 1, min(first + INSIDE_CALL_MAX_LINES, len(lines))):
        mask = code_mask(lines[at].rstrip('\n'))
        if mask is None or _INSIDE_SKIP.search(mask):
            return None
        masks.append(mask)
        joined = ' '.join(m.strip() for m in masks)
        if joined.count('(') == joined.count(')'):
            return at if _INSIDE_CALL.match(joined) else None
    return None


def hunk_inside_mutants(h, lines):
    """[(1-based line, operator, rewritten line, lines it replaces)] for added lines.

    Ordered by operator so a negated `if` anywhere in the hunk goes before a
    flipped literal, then by line. `lines` is the file as it stands.
    """
    rank = ['negate if', 'drop call'] + [t[0] for t in _INSIDE_TOKENS]
    out = []
    at = h['line'] - 1
    for raw in h['body'][1:]:
        tag = raw[:1]
        if tag == '+':
            if at < len(lines):
                out += [(at + 1, name, text, 1) for name, text in inside_edits(lines[at])]
                end = multiline_call_end(lines, at)
                if end is not None:
                    indent = lines[at][:len(lines[at]) - len(lines[at].lstrip())]
                    out.append((at + 1, 'drop call', f'{indent};\n', end - at + 1))
            at += 1
        elif tag == ' ':
            at += 1
    return sorted(out, key=lambda m: (rank.index(m[1]), m[0]))


def spread_mutants(mutants, n):
    """`mutants`, reordered so the first `n` are spaced across the hunk.

    A new file is one hunk, and its first `n` mutants by operator would all sit in
    its first function. One mutant per line, the most telling on that line, evenly
    spaced; everything else follows as the fallback when one does not build.
    """
    if n <= 1:
        return list(mutants)
    best = {}
    for m in mutants:
        best.setdefault(m[0], m)
    by_line = [best[line] for line in sorted(best)]
    picked = [by_line[i * len(by_line) // n] for i in range(n)] if len(by_line) > n else by_line
    return picked + [m for m in mutants if m not in picked]


def mutate_inside(root, guard, suites, h, plan, args, log):
    """Judge up to --inside mutants of a hunk's added lines; returns whether one built.

    Appends (line, operator, verdict, note) to h['inside'].
    """
    h['inside'] = []
    target = root / h['file']
    built_any, tried = False, 0
    if not target.is_file():
        note('[inside: the change deleted this file] ')
        return False
    lines = target.read_text(errors='surrogateescape').splitlines(keepends=True)
    mutants = spread_mutants(hunk_inside_mutants(h, lines), args.inside)
    if not mutants:
        note('[inside: no operator applies to its added lines] ')
    for line_no, op, text, span in mutants:
        if tried >= INSIDE_MAX_TRIES or len(h['inside']) >= args.inside or RUN_STATE.out_of_time:
            break
        tried += 1
        try:
            guard.mark(h['file'])
            mutated = list(lines)
            mutated[line_no - 1:line_no - 1 + span] = [text]
            target.write_text(''.join(mutated), errors='surrogateescape')
            verdict, note_, built = build_and_judge(root, suites, h['file'], plan, args, log)
            built_any = built_any or built
            # What the deadline cut off is not a verdict, whatever it returned.
            if RUN_STATE.out_of_time:
                break
            if verdict and verdict != 'uncompilable':
                h['inside'].append((line_no, op, verdict, note_))
                note(f'[inside :{line_no} {op}: {verdict}] ')
        except OutOfTime:
            break
        finally:
            guard.restore(h['file'])
    if mutants and not h['inside'] and not RUN_STATE.out_of_time:
        note('[inside: no mutant of its added lines built] ')
    return built_any


def inside_report(hunks):
    """(lines of the report, survivors as labels) for every inside mutant judged."""
    lines, survived, tally = [], [], {}
    for h in hunks:
        for line_no, op, verdict, _ in h.get('inside', ()):
            label = f'{h["file"]}:{line_no}'
            mark = LOUD_VERDICT.get(verdict, verdict)
            lines.append(f'  {mark:<13} {label}  {op}  (the revert of the hunk at '
                         f':{h["line"]} judged nothing)')
            tally[verdict] = tally.get(verdict, 0) + 1
            if verdict == 'survived':
                survived.append(f'{label}  {op}')
    if lines:
        lines.append(f'{sum(tally.values())} inside mutant(s): '
                     + ', '.join(f'{v}={n}' for v, n in sorted(tally.items())))
    return lines, survived


# ONE HUNK
def build_and_judge(root, suites, rel, plan, args, log):
    """(verdict, note, built) for the mutant now in `root`.

    `verdict` is '' when the deadline cut it off. A mutant green under its
    filter is asked of the [slow] cases that filter leaves out (`suites.slow`),
    then of the whole suite (`suites.wider`), each when set, before it reads as
    a survivor.
    """
    verdict, note_, built_any = '', '', False
    # Only a mutant whose strategy builds, judged by the suite that
    # binary IS, can be measured against the wrong one.
    fingerprinted = plan['build'] and 'catch2' in plan['suites']
    rebuilt = True
    if plan['build'] and syntax_rejects(root, rel, log):
        verdict, note_ = 'uncompilable', 'syntax'
    elif plan['build']:
        built_any = True
        was = binary_fingerprint(suites.catch2_bin)
        built, secs = build(root, args.jobs, log, mutant=True)
        if not built:
            verdict, note_ = 'uncompilable', f'{secs:.0f}s'
        elif fingerprinted:
            rebuilt = binary_fingerprint(suites.catch2_bin) != was
    if not verdict and not RUN_STATE.out_of_time:
        state, unexplained = judge(suites, plan['suites'])
        if state == GREEN and suites.slow and not RUN_STATE.out_of_time:
            slow = suites.slow(suites.root, log)
            if slow is not None:
                state, unexplained = judge(slow, ('catch2',))
                if state == DETECTED:
                    note('[only [slow] cases detected it] ')
        if state == GREEN and suites.wider and not RUN_STATE.out_of_time:
            state, unexplained = judge(suites.wider(), ('catch2',))
            if state == DETECTED:
                note('[only the whole suite detected it] ')
        if state == DETECTED and not rebuilt:
            state, unexplained = INCONCLUSIVE, UNBUILT_MUTANT
        verdict = {DETECTED: 'killed', GREEN: 'survived',
                   INCONCLUSIVE: 'inconclusive'}[state]
        if verdict == 'killed' and unexplained == TIMED_OUT:
            verdict = 'killed (timeout)'
        note_ = unexplained
    return verdict, note_, built_any


def clean_binary_for(root, guard, suites, plan, args, log):
    """Why this tree's binary cannot judge a hunk that does not build, or ''.

    A hunk with no build of its own runs on whatever binary the last mutant left,
    whose failure would read as this hunk's kill. Every source is restored by now,
    so a build gives back the baseline.
    """
    if plan['build'] or 'catch2' not in plan['suites'] or not guard.binary_holds_mutant:
        return ''
    was = binary_fingerprint(suites.catch2_bin)
    built, _ = build(root, args.jobs, log, mutant=True)
    if not built or binary_fingerprint(suites.catch2_bin) == was:
        return 'the previous mutant is still in the test binary: rebuilding it failed'
    guard.binary_holds_mutant = False
    return ''


def mutate_hunk(root, guard, suites, h, plan, args, log):
    """(verdict, note, built) for one hunk reverted in `root`, then restored.

    `verdict` is '' when the deadline cut the hunk off, and `built` says whether
    a mutant build ran, so the binary in `root` may hold a mutant.
    """
    verdict, note_, built_any = '', '', False
    try:
        # A pristine entry of None means the change deletes the file: reverting
        # recreates it, and restoring means removing it again (TreeGuard).
        guard.mark(h['file'])
        not_clean = clean_binary_for(root, guard, suites, plan, args, log)
        applied, why = (False, '') if not_clean else apply_reverse(root, h['patch'])
        if not_clean:
            verdict, note_ = 'inconclusive', not_clean
        elif not applied:
            verdict, note_ = 'unreversible', why.strip().splitlines()[:1]
        elif (plan['build'] and not (root / h['file']).exists()
              and not h['file'].endswith(HEADER_SUFFIXES)):
            verdict, note_ = 'inconclusive', DELETED_SOURCE
        else:
            verdict, note_, built_any = build_and_judge(root, suites, h['file'], plan, args, log)
    except OutOfTime:
        pass
    finally:
        guard.restore(h['file'])
    revert_judged_nothing = (verdict in ('uncompilable', 'unreversible')
                             or note_ in (UNBUILT_MUTANT, DELETED_SOURCE))
    if (args.inside and revert_judged_nothing and plan['build']
            and not h['file'].endswith(HEADER_SUFFIXES) and not RUN_STATE.out_of_time):
        built_any = mutate_inside(root, guard, suites, h, plan, args, log) or built_any
    if built_any:
        guard.binary_holds_mutant = True
    return verdict, note_, built_any


# PARALLEL WORKERS
#
# --workers N mutates N hunks at once, each worker in its own copy of the tree:
# its own sources, its own build/ and its own test binary, so no two mutants
# ever share a file and none touches the tree the run was started in. A copy
# is taken after the baseline is green, so each starts from the very build that
# was judged, and only a reflink copy is cheap enough to take: a copy that
# duplicates the bytes of a multi-gigabyte build/ per worker costs more than
# it saves, so without reflink the run stays serial and says why.
#
# The build/ a copy carries names the original tree's absolute path in its
# dependency and compile-command files; those are rewritten to the copy's own
# path, or a copy's make would read the original tree's headers. The
# sanitizer object trees (build/obj-*) are left out: test-build never reads
# them.
#
# What stays the same is everything a verdict rests on: the same captured
# bytes restore every file, a copy that drifts from them stops the run, the
# same suites judge each mutant, and the deadline, a stop signal or the
# parent exiting reach every worker. Only the order in which verdicts arrive
# changes; the report lists them in hunk order.
WORKER_MARK = '.mutate-diff-worker'
# Left out of a copy: other worktrees, and object trees test-build never reads.
WORKER_SKIP_TOP = ('.worktrees', 'build')
WORKER_SKIP_BUILD = re.compile(r'^obj-')
WORKER_REWRITE_MAX = 4 << 20


def plan_workers(root, args):
    """(workers, why) for this run: why is '' unless parallel was asked for and
    cannot be had here."""
    if args.workers == 'auto':
        want = max(1, min(12, (os.cpu_count() or 1) // 6))
    else:
        try:
            want = int(args.workers)
        except ValueError:
            sys.exit(f'--workers must be a number or auto, not {args.workers!r}')
    if want <= 1 or args.list_only:
        return 1, ''
    if not (root / '.git').is_dir():
        return 1, (f'{root} is a linked worktree; a copy would share its git '
                   f'directory, so --workers needs a standalone clone')
    probe_dir = worker_parent(root, args)
    try:
        probe_dir.mkdir(parents=True, exist_ok=True)
        probe = probe_dir / f'.{root.name}.mutate-reflink-probe'
        r = subprocess.run(['cp', f'--reflink={copy_mode()}', str(root / '.git' / 'HEAD'),
                            str(probe)], capture_output=True, text=True)
        probe.unlink(missing_ok=True)
    except OSError as e:
        return 1, f'{probe_dir} is not writable ({e})'
    if r.returncode != 0:
        return 1, (f'{probe_dir} cannot take a reflink copy, and copying build/ '
                   f'per worker costs more than parallel saves')
    return want, ''


def copy_mode():
    # The tests' tmp directories rarely reflink; a fixture tree is small enough
    # to copy outright.
    return 'auto' if os.environ.get('MUTATE_DIFF_PLAIN_COPY') == '1' else 'always'


def worker_parent(root, args):
    return Path(args.worker_dir).resolve() if args.worker_dir else root.parent


class WorkerTree:
    def __init__(self, root, guard, suites):
        self.root, self.guard, self.suites = root, guard, suites


def _copy_tree(src, dst):
    """Reflink-copy `src` into a fresh `dst`, minus WORKER_SKIP_*."""
    if dst.exists():
        mark = dst / WORKER_MARK
        if not mark.is_file() or mark.read_text().strip() != str(src):
            raise RuntimeError(f'{dst} exists and is not a worker copy of {src}: '
                               f'move it, or pass --worker-dir')
        shutil.rmtree(dst)
    dst.mkdir(parents=True)
    (dst / WORKER_MARK).write_text(f'{src}\n')
    mode = f'--reflink={copy_mode()}'
    top = sorted(e for e in os.listdir(src) if e not in WORKER_SKIP_TOP)
    if top:
        r = subprocess.run(['cp', '-a', mode, *[str(src / e) for e in top], str(dst)],
                           capture_output=True, text=True)
        if r.returncode != 0:
            raise RuntimeError(f'copying {src} to {dst}: {r.stderr.strip()}')
    if (src / 'build').is_dir():
        (dst / 'build').mkdir()
        inner = sorted(e for e in os.listdir(src / 'build') if not WORKER_SKIP_BUILD.match(e))
        if inner:
            r = subprocess.run(['cp', '-a', mode, *[str(src / 'build' / e) for e in inner],
                                str(dst / 'build')], capture_output=True, text=True)
            if r.returncode != 0:
                raise RuntimeError(f'copying {src}/build to {dst}: {r.stderr.strip()}')
        shutil.copystat(src / 'build', dst / 'build')
    if (dst / 'build' / 'bin' / 'helix-tests').is_symlink():
        # A worker's link would write through it into a binary it does not own.
        raise RuntimeError(f'{src}/build/bin/helix-tests is a symlink')
    rewrite_tree_paths(src, dst)


def rewrite_tree_paths(src, dst):
    """Point every text file under dst/build, and its compile_commands.json, at
    `dst` instead of `src`, keeping each file's mtime so make sees no change."""
    old = str(src).encode()
    rx = re.compile(re.escape(old) + rb'(?=[^A-Za-z0-9._+-]|$)')
    new = str(dst).encode()
    paths = [dst / 'compile_commands.json']
    for dirpath, _dirs, names in os.walk(dst / 'build'):
        paths.extend(Path(dirpath) / n for n in names)
    for path in paths:
        try:
            st = path.lstat()
        except OSError:
            continue
        if not path.is_file() or path.is_symlink():
            continue
        if path.name != 'compile_commands.json' and st.st_size > WORKER_REWRITE_MAX:
            continue
        data = path.read_bytes()
        if old not in data or b'\0' in data:
            continue
        path.write_bytes(rx.sub(new, data))
        os.utime(path, ns=(st.st_atime_ns, st.st_mtime_ns))


def make_worker_trees(root, args, n, guard, suites):
    """n copies of `root`, each checked against the bytes the run captured."""
    parent = worker_parent(root, args)
    dsts = [parent / f'.{root.name}.mutate-w{i}' for i in range(1, n + 1)]
    errors = []

    def one(dst):
        try:
            _copy_tree(root, dst)
        except (OSError, RuntimeError) as e:
            errors.append(str(e))

    threads = [threading.Thread(target=one, args=(d,), daemon=True) for d in dsts]
    for t in threads:
        t.start()
    for t in threads:
        while t.is_alive():
            t.join(0.5)
    if errors:
        raise TreeDrift(f'could not make the worker copies: {errors[0]}')
    trees = []
    for dst in dsts:
        verify_pristine(dst, guard.pristine, f'in the worker copy {dst}')
        g = TreeGuard(dst)
        g.pristine, g.modes = dict(guard.pristine), dict(guard.modes)
        trees.append(WorkerTree(dst, g, suites.for_tree(dst, io.StringIO())))
    return trees


def remove_worker_trees(trees):
    for t in trees:
        if (t.root / WORKER_MARK).is_file():
            shutil.rmtree(t.root, ignore_errors=True)


def run_parallel(trees, mutable, verdict_of, args, log, pristine, stop_why, progress,
                 baselines=None, kind_of=None):
    """(results, unexamined, stop_reason, judged_by), one worker per tree.

    `baselines` (FilterBaselines) gives each hunk the suites of its own filter.
    `kind_of(hunk)` names what a hunk costs like; only a hunk that ran its suites
    has its wall time kept, counted from the moment its baseline is in hand (a
    [slow] companion baseline, taken inside the hunk, is part of it).
    """
    lock = threading.Lock()
    queue = list(enumerate(mutable))
    in_flight, done, failures = {}, {}, []
    state = {'stop': '', 'n': 0}

    def halted():
        return bool(RUN_STATE.out_of_time or RUN_STATE.stopping or failures)

    def work(tree):
        procs = []
        with _spawn_lock:
            _proc_lists.append(procs)
        _thread_state.procs = procs
        try:
            while True:
                with lock:
                    if not queue or state['stop'] or halted():
                        return
                    idx, h = queue.pop(0)
                    in_flight[idx] = h
                plan = STRATEGIES[verdict_of[h['file']][1]]
                label = f'{h["file"]}:{h["line"]}'
                tok = None
                buf = io.StringIO()
                note_mutant_started()
                hunk_began, ran = None, False
                _thread_state.notes = []
                try:
                    tok = JOBS.take_base(halted)
                    try:
                        if baselines:
                            tree.suites = baselines.suites_for(h).for_tree(tree.root, buf)
                            tree.suites.wider = baselines.wider_for(h, plan, tree.root, buf)
                            tree.suites.slow = baselines.slow_for(h, plan)
                        tree.suites.log = buf
                        hunk_began = time.monotonic()
                        verdict, note_, _built = mutate_hunk(
                            tree.root, tree.guard, tree.suites, h, plan, args, buf)
                        ran = True
                    except BaselineRefused as e:
                        verdict, note_ = 'inconclusive', f'no baseline to judge it by: {e}'
                    if RUN_STATE.out_of_time or not verdict:
                        return
                    verify_pristine(tree.root, pristine,
                                    f'after restoring {label} in {tree.root.name}')
                except OutOfTime:
                    return
                except (TreeDrift, BuildUnavailable) as e:
                    with lock:
                        failures.append(e)
                    return
                finally:
                    JOBS.give(tok)
                if ran:
                    note_hunk_judged(kind_of(h) if kind_of else '', time.monotonic() - hunk_began)
                with lock:
                    del in_flight[idx]
                    done[idx] = (label, verdict, note_, plan['suites'])
                    state['n'] += 1
                    log.write(f'\n===== {label} ({tree.root.name}) =====\n')
                    log.write(buf.getvalue())
                    log.flush()
                    print(f'[{state["n"]}/{len(mutable)}] {label} ... '
                          + progress(state['n'], label, verdict, note_,
                                     ''.join(_thread_state.notes), f'  ({tree.root.name})'),
                          flush=True)
        finally:
            tree.guard.restore_all()

    threads = [threading.Thread(target=work, args=(t,), daemon=True) for t in trees]
    for t in threads:
        t.start()
    while any(t.is_alive() for t in threads):
        for t in threads:
            t.join(0.5)
        if not state['stop'] and not RUN_STATE.out_of_time:
            why = stop_why()
            if why:
                with lock:
                    state['stop'] = why
    if failures:
        raise failures[0]
    stop_reason = state['stop'] or (stop_why() if RUN_STATE.out_of_time else '')
    unexamined = [mutable[i] for i in sorted(set(in_flight) | {i for i, _ in queue})]
    results = [done[i][:3] for i in sorted(done)]
    judged_by = {s for i in done for s in done[i][3]}
    return results, unexamined, stop_reason, judged_by


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    scope = ap.add_mutually_exclusive_group()
    scope.add_argument('--base', default=None,
                       help='diff base (default: the newest commit a run proved on this '
                            'branch, else the nearest fork point among the branch upstream, '
                            'release branches and main)')
    scope.add_argument('--since', default=None, metavar='SHA',
                       help='mutate only what changed after SHA, a commit an earlier run '
                            'proved; it must be an ancestor of HEAD')
    scope.add_argument('--whole-branch', action='store_true',
                       help='ignore the proven-commit record and mutate everything since '
                            'the fork point')
    ap.add_argument('--no-record', action='store_true',
                    help='do not record HEAD as proven when nothing is left unexamined')
    # 58 hunks out of a 3-hunk change is what a base from the wrong trunk looks
    # like, and it costs a build each to find that out one verdict at a time.
    ap.add_argument('--max-hunks', type=int, default=25,
                    help='confirm before mutating more than N hunks off an auto-chosen '
                         'base (0 disables the check)')
    ap.add_argument('--max-minutes', type=float, default=MERGE_MAX_MINUTES,
                    help='stop after this many minutes, baseline included, and report the '
                         f'hunks not reached as UNEXAMINED. Above {MERGE_MAX_MINUTES:g} (or 0: '
                         'no cap) needs --release. A run whose projection from the last '
                         'run here exceeds that is refused before it builds')
    ap.add_argument('--release', action='store_true',
                    help=f'a release check: lifts the {MERGE_MAX_MINUTES:g}-minute ceiling')
    ap.add_argument('--ignore-projection', action='store_true',
                    help='run although the projection from the last runs here exceeds the '
                         f'{MERGE_MAX_MINUTES:g}-minute ceiling; --max-minutes still caps it')
    ap.add_argument('--allow-orphan', action='store_true',
                    help='keep going when the parent process exits (default: stop before '
                         'the next hunk)')
    ap.add_argument('--tests', default='~[.]~[slow]',
                    help='Catch2 filter for a changed file with no filter of its own')
    ap.add_argument('--tests-for', action='append', default=None, metavar='GLOB=FILTER',
                    help='the Catch2 filter for changed files matching GLOB (repeatable; '
                         'first match wins)')
    ap.add_argument('--no-auto-tests', action='store_true',
                    help='do not give a file the test files that name its stem; '
                         'every file without --tests-for gets --tests')
    ap.add_argument('--auto-tests-max', type=int, default=AUTO_TESTS_MAX_FILES, metavar='N',
                    help='a file named by more than N test files gets --tests instead of them')
    ap.add_argument('--confirm-survivors', action='store_true',
                    help='with --pool: a mutant green under a narrow filter runs against '
                         '--tests before it reads SURVIVED, so a narrow filter costs a '
                         'verdict nothing')
    ap.add_argument('--inside', type=int, default=0, metavar='N',
                    help='for a .cpp hunk whose revert does not build, judge up to N small '
                         'mutants of its added lines (see INSIDE MUTANTS)')
    ap.add_argument('--group-child', action='store_true', help=argparse.SUPPRESS)
    ap.add_argument('--group-files', default=None, help=argparse.SUPPRESS)
    ap.add_argument('--probe-workers', action='store_true',
                    help='exit 0 when --workers auto would run in parallel here, else '
                         'print why not and exit 1 (scripts/mutate-diff.sh asks this)')
    ap.add_argument('--jobs', type=int, default=6, help='make -j (link is memory-gated; 6 is safe here)')
    ap.add_argument('--shards', type=int, default=8,
                    help='test processes run at once per mutant (the filter is cut into '
                         f'{SHARDS_PER_SLOT}x as many Catch2 shards)')
    ap.add_argument('--workers', default='1',
                    help="hunks mutated at once, each in its own copy of the tree ('auto': "
                         'from the core count). Needs reflink copies (btrfs, XFS, ZFS)')
    ap.add_argument('--worker-dir', default=None,
                    help='where the worker copies go (default: beside the tree)')
    ap.add_argument('--timeout', type=float, default=0,
                    help='seconds one suite (one Catch2 shard) may run for a mutant before '
                         'it counts as killed by timeout (0: the max of 60s and 5x its '
                         'baseline run)')
    ap.add_argument('--first', action='append', default=None, metavar='PATTERN',
                    help='mutate changed files whose path contains PATTERN first, in the '
                         'order given (repeatable, or comma-separated). Nothing is left out')
    ap.add_argument('--pool', action='store_true',
                    help='one baseline build and one set of worker copies for the whole run, '
                         'with every hunk in one queue, instead of a child run per filter')
    ap.add_argument('--limit', type=int, default=None, help='stop after N hunks')
    # A mutant costs a compile plus a whole-program link, so a 52-hunk range is
    # hours. Scoping to the files worth confirming is how this stays usable.
    ap.add_argument('--only', action='append', default=None,
                    help='restrict to changed files whose path contains this; repeat it '
                         'or separate with commas to keep a file matching any of them')
    ap.add_argument('--shell-tests', default='tests/shell',
                    help='bats path run for a shell/tooling mutant; a single .bats file scopes it')
    ap.add_argument('--python-tests', default='tests/python',
                    help='pytest path run for a python/tooling mutant; a single file scopes it')
    ap.add_argument('--no-skip-comments', action='store_true',
                    help='mutate comment/whitespace-only hunks too (they can never be killed)')
    ap.add_argument('--no-skip-declarations', action='store_true',
                    help='mutate declaration-only C/C++ hunks too (they can only come back '
                         'uncompilable or survive)')
    ap.add_argument('--allow-incomplete', action='store_true',
                    help='exit 0 when nothing survived but part of the change was not examined')
    ap.add_argument('--list-only', action='store_true', help='list hunks, mutate nothing')
    ap.add_argument('--log', default=default_log_path(),
                    help='run log (default: named for this worktree, so runs in '
                         'different trees do not overwrite each other)')
    args = ap.parse_args()
    if not args.release and (args.max_minutes <= 0 or args.max_minutes > MERGE_MAX_MINUTES):
        print(f'FAIL: --max-minutes {args.max_minutes:g}: a run on the merge path is capped at '
              f'{MERGE_MAX_MINUTES:g} minutes (its ceiling). Narrow it (--tests-for, --only), or pass '
              f'--release for a release check.', file=sys.stderr)
        return 2
    try:
        tests_for = parse_tests_for(args.tests_for)
    except ValueError as e:
        print(f'FAIL: {e}', file=sys.stderr)
        return 2

    if args.group_child:
        RUN_STATE.flaky_file = f'{args.log}.flaky'
        Path(RUN_STATE.flaky_file).unlink(missing_ok=True)
        Path(f'{args.log}.survived').unlink(missing_ok=True)
    root = repo_root()
    if args.probe_workers:
        args.workers = 'auto'
        workers, why = plan_workers(root, args)
        if workers > 1:
            return 0
        print(why or f'--workers auto is 1 on {os.cpu_count()} core(s)')
        return 1
    guard = TreeGuard(root)
    guards = [guard]      # and one per worker copy, once they exist
    log_holder = []
    # Before anything can be mutated or built: see SAFETY.
    install_stop_handlers(guards, log_holder)
    # Before any child starts, so every make is handed the jobserver.
    JOBS.join_inherited(os.environ)
    parent = os.getppid()
    started = time.monotonic()

    rb = resolve_run_base(root, args)
    if isinstance(rb, tuple):
        print(f'FAIL: {rb[1]}', file=sys.stderr)
        return 2
    base, base_why, auto_base_ = rb.base, rb.why, rb.auto
    # The commit a proof would name: the one the hunks are computed against.
    head_at_start = run(['git', 'rev-parse', 'HEAD'], cwd=root).stdout.strip()
    hunks = collect_hunks(root, base)
    files = changed_files(root, base)
    untestable = load_untestable(root)

    # First, before anything is built: the base is what the run is about, and a
    # wrong one is otherwise invisible until an hour of verdicts has gone by.
    # Flushed: stdout to a pipe is block-buffered while stderr is not, so an
    # unflushed heading reaches a log file BELOW the epilogue it heads.
    print(base_line(root, base, base_why), flush=True)
    print(f'diff {len(hunks)} hunk(s) across {len(files)} file(s)')

    # classify the whole change
    verdict_of = {}       # path -> ('mutate', strategy) | ('inert'|'uncovered', reason)
    for path, is_gitlink in files:
        verdict_of[path] = classify(path, is_gitlink, root)
    for h in hunks:                       # a hunk git names but --raw did not
        verdict_of.setdefault(h['file'], classify(h['file'], False, root))

    hunks_of = {}
    for h in hunks:
        hunks_of.setdefault(h['file'], []).append(h)

    inert, uncovered = [], []
    for path, (kind, detail) in sorted(verdict_of.items()):
        n = len(hunks_of.get(path, ()))
        if kind == 'inert':
            inert.append((path, n, detail))
        elif kind == 'uncovered':
            uncovered.append((path, n, detail))

    mutable = [h for h in hunks if verdict_of[h['file']][0] == 'mutate']
    if args.group_files is not None:
        # A group child mutates, skips and counts exactly its own files, never a
        # path that merely contains one of them: the parent reports the rest.
        wanted = set(args.group_files.split('\n'))
        mutable = [h for h in mutable if h['file'] in wanted]

    # scripts/untestable_paths.txt: an in-tree, reasoned exclusion, so it is
    # reported as a decision rather than as a gap in what the tool can see.
    skipped_untestable = []
    for h in list(mutable):
        hit = next(((p_, r) for p_, r in untestable if h['file'].startswith(p_)), None)
        if hit:
            skipped_untestable.append((f"{h['file']}:{h['line']}", hit[1]))
            mutable.remove(h)
    # A comment-only hunk costs a compile plus a 5 GB link to produce a mutant
    # no test could possibly detect, then lands in the tally as a survivor and
    # reads as real debt. A declaration-only hunk costs the same to come back
    # uncompilable. Drop both before they cost anything.
    skipped_comment, skipped_decl = [], []
    code_cache = {}
    for h in list(mutable):
        label = f"{h['file']}:{h['line']}"
        if not args.no_skip_comments and hunk_is_comment_only(root, base, h, code_cache):
            skipped_comment.append(label)
            mutable.remove(h)
            continue
        if not args.no_skip_declarations and verdict_of[h['file']][1] == 'cxx':
            why = hunk_declaration_only(root, base, h, code_cache)
            if why:
                skipped_decl.append((label, why))
                mutable.remove(h)

    # Reverting a header invalidates every consuming translation unit, so it
    # costs a near-whole rebuild; and it usually removes a declaration whose
    # callers remain, so it comes back uncompilable and judges nothing. That
    # makes header hunks both the most expensive and the least informative, and
    # path order happens to run them first. Cheap and conclusive first, so a run
    # that is cut short -- by --limit, or by someone's patience -- has still
    # answered something.
    # --first outranks all of it: it names what the run is for.
    first = split_patterns(args.first)
    mutable.sort(key=lambda h: (first_rank(h['file'], first),
                                h['file'].endswith(HEADER_SUFFIXES), h['file'], h['line']))

    # --only and --limit are deliberate narrowings, but a narrowed run still did
    # not examine the whole change, so what they set aside is counted too.
    deferred = 0
    if args.only:
        keep = select_only(mutable, args.only)
        deferred += len(mutable) - len(keep)
        mutable = keep
    if args.limit and len(mutable) > args.limit:
        deferred += len(mutable) - args.limit
        mutable = mutable[:args.limit]

    # A listing judges nothing, so it writes nothing: opening the log for one
    # would spend the single rotation slot the last real run's output has.
    if args.list_only:
        log = open(os.devnull, 'w')
    else:
        rotate_log(args.log)
        log = open(args.log, 'w')
    log_holder.append(log)
    suites = Suites(root, args, log)

    # What judges each file: (Catch2 filter, bats files, pytest files).
    auto = not args.no_auto_tests
    sources = _test_sources(root) if auto else {}
    try:
        consumer_rows = load_data_consumers(root) if auto else []
    except ValueError as e:
        print(f'mutate-diff: {e}', file=sys.stderr)
        return 2
    shell_sources = _script_test_sources(root, 'tests/shell', '*.bats') if auto else {}
    python_sources = _script_test_sources(root, 'tests/python', 'test_*.py') if auto else {}
    # Each file's key is (Catch2 filter, bats files, pytest files): what judges it.
    key_of, why_of = {}, {}
    for h in mutable:
        path = h['file']
        if path in key_of:
            continue
        if 'catch2' in STRATEGIES[verdict_of[path][1]]['suites']:
            text = read_or_empty(root / path) if auto else ''
            consumers = [(c, read_or_empty(root / c))
                         for c in data_consumers(path, consumer_rows)]
            filt, why_of[path] = filter_for(path, tests_for, auto, sources, args.tests,
                                            args.auto_tests_max, text, consumers,
                                            data_names(path, consumer_rows))
            # No script suite in the key: a C++ file sharing a group with a
            # script nothing names would pay the whole bats suite's baseline.
            key_of[path] = (filt, '', '')
        else:
            shell, python, why_of[path] = script_tests_for(
                path, auto, shell_sources, python_sources,
                args.shell_tests, args.python_tests)
            key_of[path] = (args.tests, shell, python)

    # Compiled code and the data it reads before scripts, whose suites have no
    # fail-fast and judge tooling, not the product. Within those, hunks that need
    # only their own tests go before those that need a whole suite, and the script
    # nothing names, which pays all of bats, goes last of all.
    default_key = (args.tests, args.shell_tests, args.python_tests)

    def scope_of(path):
        return filter_scope(key_of[path], default_key,
                            'catch2' in STRATEGIES[verdict_of[path][1]]['suites'])
    fanout = header_fanout(root) if args.pool else {}
    if args.pool and not fanout:
        print('no dependency files under build/ yet, so widest headers are not known to go last')
    if args.confirm_survivors and not args.pool:
        print('--confirm-survivors needs --pool: a green mutant reads SURVIVED under its own filter')

    def includers(path):
        return fanout.get(path, 0) if path.endswith(HEADER_SUFFIXES) else 0
    mutable.sort(key=lambda h: ('catch2' not in STRATEGIES[verdict_of[h['file']][1]]['suites'],
                                includers(h['file']) > HEADER_COSTLY_INCLUDERS,
                                first_rank(h['file'], first),
                                includers(h['file']) if includers(h['file']) > HEADER_COSTLY_INCLUDERS else 0,
                                scope_of(h['file']) == SCOPE_WHOLE_SCRIPTS,
                                h['file'].endswith(HEADER_SUFFIXES),
                                scope_of(h['file'])))

    # A strategy whose suite is not installed here cannot judge its hunks. Move
    # them to not-covered rather than letting an unrunnable suite read green.
    # Asked of each file's own selection, which may not need every suite.
    needed, unrunnable = set(), []
    for h in list(mutable):
        strategy = verdict_of[h['file']][1]
        probe = copy.copy(suites)
        probe.args = copy.copy(args)
        probe.args.tests, probe.args.shell_tests, probe.args.python_tests = key_of[h['file']]
        gaps = [(s, probe.missing(s)) for s in STRATEGIES[strategy]['suites']]
        gaps = [(s, why) for s, why in gaps if why]
        if gaps:
            unrunnable.append((f"{h['file']}:{h['line']}", gaps[0][1]))
            mutable.remove(h)
            continue
        needed.update(STRATEGIES[strategy]['suites'])
    uncovered += [(label, 1, why) for label, why in unrunnable]
    # What the proof this run starts from left unexamined is still unexamined:
    # a delta run must not read as clean about the whole branch.
    seen = {path for path, _, _ in uncovered}
    uncovered += [(path, 0, f'not covered when {base[:12]} was proven')
                  for path in rb.carried if path not in seen]

    for label, reason in skipped_untestable:
        print(f'  EXCLUDED    {label} - {reason}')
    for label in skipped_comment:
        print(f'  SKIPPED     {label} - comment/whitespace only')
    for label, why in skipped_decl:
        print(f'  SKIPPED     {label} - skipped (declaration-only): {why}')
    for path, n, reason in inert:
        print(f'  not behavioural  {path} - {reason}')
    for path, n, reason in uncovered:
        hunk_note = f' ({n} hunk{"s" if n != 1 else ""})' if n else ''
        print(f'  NOT COVERED {path}{hunk_note} - {reason}')
    if deferred:
        print(f'  DEFERRED    {deferred} hunk(s) set aside by --only/--limit')

    if args.group_child:
        # The parent reported what lies outside this group and owns the verdict on it.
        uncovered, deferred = [], 0
    incomplete = bool(uncovered) or bool(deferred)

    if not mutable:
        print(f'\n0 hunk(s) to mutate, vs base {base[:12]}.')
    else:
        print(f'\n{len(mutable)} hunk(s) to mutate, vs base {base[:12]}')
        for h in mutable:
            print(f'  {h["file"]}:{h["line"]}  [{verdict_of[h["file"]][1]}]')

    # per-file filters: one child run per filter, or one pool
    pool = False
    if not args.group_child:
        groups = group_by_filter([h['file'] for h in mutable], key_of)
        if groups:
            print('\ntests per file:')
            for (filt, shell, python), paths in groups:
                for path in paths:
                    if 'catch2' in STRATEGIES[verdict_of[path][1]]['suites']:
                        print(f'  {path}  {filt}  ({why_of[path]})')
                    else:
                        judged = ' + '.join(x for x in (shell, python) if x) or '-'
                        print(f'  {path}  {judged}  ({why_of[path]})')
        pool = args.pool and bool(groups) and not args.list_only
        if pool and plan_workers(root, args)[0] <= 1:
            pool = False
            print('--pool needs worker copies, which this run cannot have: '
                  'running one group at a time')
        if len(groups) > 1 and not args.list_only and not pool:
            return run_groups(root, guard, args, base, groups, started, incomplete,
                              uncovered, deferred)
        if len(groups) == 1 and not pool:
            args.tests, args.shell_tests, args.python_tests = groups[0][0]

    def finish_proof(n_killed):
        """Record HEAD as proven when nothing mutatable was left unexamined."""
        if args.no_record or args.list_only:
            return
        if unrunnable:
            print('not recorded as proven: some hunks had no suite installed to judge them')
            return
        if not rb.recordable:
            print(f'not recorded as proven: {rb.not_recordable}')
            return
        ok, why = record_proof(
            root, proof_message(
                f'mutate-diff: every mutatable hunk vs {base[:12]} killed or skipped '
                f'({n_killed} killed, {len(skipped_decl)} declaration-only, '
                f'{len(uncovered)} path(s) not covered); tests '
                + ('each file\'s own filter' if pool else repr(args.tests)),
                [path for path, _, _ in uncovered]),
            head_at_start)
        if ok:
            print(f'proven: HEAD {head_at_start[:12]} recorded in {PROOF_REF}; '
                  f'the next run starts from it (--whole-branch to override)')
        else:
            print(f'not recorded as proven: {why}')

    if args.list_only:
        if incomplete:
            print(report_incomplete(uncovered, deferred))
        return 0
    if not mutable:
        if not deferred:
            finish_proof(0)
        if incomplete:
            print(report_incomplete(uncovered, deferred))
            return 0 if args.allow_incomplete else 3
        print('\nVERDICT: nothing in this change is mutatable, and nothing was skipped.'
              if not skipped_decl else
              f'\nVERDICT: CLEAN ({len(skipped_decl)} hunk(s) not built: declaration-only, '
              f'unexamined) - no other hunk to mutate.')
        return 0

    # A count far above the size of the change means the base is wrong, and the
    # bill for finding out later is a build per hunk. An explicit --base is the
    # author saying what they mean, so it is never questioned.
    if auto_base_ and args.max_hunks and len(mutable) > args.max_hunks:
        print(f'\n{len(mutable)} hunk(s) is more than --max-hunks {args.max_hunks}, '
              f'off a base nothing confirmed:')
        print(f'  {base_line(root, base, base_why)}')
        print('  A count far above the size of your own change means the base is '
              'wrong: name\n  the branch you cut from with --base <ref>, or pass '
              '--max-hunks 0 to accept it.')
        if not sys.stdin.isatty():
            print('FAIL: refusing to spend a build per hunk on an unconfirmed base.',
                  file=sys.stderr)
            return 4
        asked = time.monotonic()
        answer = input('  Continue anyway? [y/N] ').strip().lower()
        started += time.monotonic() - asked      # a person's wait is not setup
        if answer not in ('y', 'yes'):
            return 4

    needs_build = any(STRATEGIES[verdict_of[h['file']][1]]['build'] for h in mutable)
    cap_note = f' (cap {args.max_minutes:g}m)' if args.max_minutes > 0 else ''

    # Workers are settled before anything is built: a parallel run with no
    # jobserver makes one, and the baseline build already draws from it.
    workers, why_serial = plan_workers(root, args)
    if why_serial:
        print(f'workers: 1 ({why_serial})')
    if workers > 1 and not JOBS.pooled and not JOBS.make_private(args.jobs, os.environ):
        workers, why_serial = 1, 'no jobserver to share the job budget through'
        print(f'workers: 1 ({why_serial})')
        if pool:
            return run_groups(root, guard, args, base, groups, started, incomplete,
                              uncovered, deferred)

    run_workers = max(min(workers, len(mutable)), 1)

    def kind_of(h):
        path = h['file']
        return hunk_kind(STRATEGIES[verdict_of[path][1]]['suites'], key_of[path], default_key)

    kind_by_label = {f'{h["file"]}:{h["line"]}': kind_of(h) for h in mutable}
    kind_counts = {}
    for kind in kind_by_label.values():
        kind_counts[kind] = kind_counts.get(kind, 0) + 1
    kept_costs = read_run_cost(root)
    if not args.group_child:
        to_establish = {}
        if pool:
            # Per-filter baselines are taken inside the run, after the first mutant
            # starts, so setup does not hold them; the whole suite's is taken first.
            upfront = (args.tests, '', '')
            for h in mutable:
                key = key_of[h['file']]
                if key != upfront:
                    to_establish.setdefault(key, set()).update(
                        STRATEGIES[verdict_of[h['file']][1]]['suites'])
        projection = project_run(kept_costs, kind_counts, run_workers,
                                 baseline_secs_to_establish(root, args, to_establish))
        if kept_costs['setup'] or kept_costs['kinds']:
            print(format_projection(projection, run_workers), flush=True)
        else:
            print('projection: none yet (no earlier run in this checkout measured its '
                  'setup and per-hunk costs)', flush=True)
        refusal = '' if args.release or args.ignore_projection else \
            start_refusal(projection, run_workers, MERGE_MAX_MINUTES)
        if refusal:
            print(f'FAIL: {refusal}', file=sys.stderr)
            return 2
        cap_secs = args.max_minutes * 60
        if cap_secs > 0 and projection['total'] > cap_secs:
            short = hunks_left_at_cap(
                projection['setup'] + projection['baselines'], len(mutable),
                sum(n * c for _, n, c in projection['parts']) / max(
                    sum(n for _, n, _ in projection['parts']), 1), run_workers, cap_secs)
            print(f'warning: the projection (~{projection_minutes(projection)}m) is past '
                  f'--max-minutes {args.max_minutes:g}; about {short} of {len(mutable)} '
                  f'hunk(s) will likely be left UNEXAMINED', flush=True)

    if args.max_minutes > 0:
        arm_deadline(args.max_minutes * 60 - (time.monotonic() - started))

    trees = []            # worker copies, when the run is parallel

    def out_of_time_report(left):
        """Name what a run the deadline cut short never reached."""
        disarm_deadline()
        terminate_live_procs()
        for g in guards:
            g.restore_all()
        # The cut is done; what follows (the baseline rebuild) must be able to run.
        RUN_STATE.out_of_time = False
        print(f'\n\n--max-minutes {args.max_minutes:g} reached; '
              f'{len(left)} hunk(s) not examined:')
        for h in left:
            print(f'  UNEXAMINED    {h["file"]}:{h["line"]}')

    # A red baseline makes every mutant look killed. Establish green first.
    print('\n=== baseline: build + suites must be GREEN before mutating ===')
    try:
        if needs_build or 'catch2' in needed:
            ok, secs = build(root, args.jobs, log)
            if RUN_STATE.out_of_time:
                raise OutOfTime()
            if not ok:
                print(f'FAIL: baseline build is broken. See {args.log}', file=sys.stderr)
                return 2
            print(f'  build ok ({secs:.0f}s)')
        baselines = None
        if pool:
            needed_of = {}
            for h in mutable:
                needed_of.setdefault(key_of[h['file']], set()).update(
                    STRATEGIES[verdict_of[h['file']][1]]['suites'])
            baselines = FilterBaselines(root, args, log, key_of, needed_of)
            # Measured before any worker starts, so its shard limits are not
            # taken on a machine a whole pool is loading.
            baselines.take_whole_suite_first(mutable)
        else:
            establish_baseline(suites, needed)
            if 'catch2' in needed:
                suites.slow = establish_slow_companion(root, args, needed, log)

        # Read once, before the first mutation: see SAFETY.
        for h in mutable:
            guard.capture(h['file'])
        pristine = guard.pristine
        if workers > 1:
            t0 = time.monotonic()
            # A copy per hunk at most: a group of one hunk has no use for six.
            trees = make_worker_trees(root, args, min(workers, len(mutable)), guard, suites)
            for t in trees:
                guards.append(t.guard)
            print(f'  {len(trees)} workers, each in a copy of the tree '
                  f'({trees[0].root.parent}, {time.monotonic() - t0:.0f}s)')
    except BaselineUnaffordable as e:
        disarm_deadline()
        record_setup_floor(root, started, run_workers)
        print(f'\nbaseline not started: {e}')
        for h in mutable:
            print(f'  UNEXAMINED    {h["file"]}:{h["line"]}')
        print(report_incomplete(uncovered, deferred, unexamined=len(mutable),
                                stop_reason='its baseline would not fit in --max-minutes'))
        remove_worker_trees(trees)
        return 0 if args.allow_incomplete else 3
    except BaselineRefused as e:
        print(f'FAIL: {e}', file=sys.stderr)
        return 2
    except OutOfTime:
        record_setup_floor(root, started, run_workers)
        out_of_time_report(mutable)
        print(report_incomplete(uncovered, deferred, unexamined=len(mutable),
                                stop_reason=f'--max-minutes {args.max_minutes:g} reached '
                                            f'during the baseline'))
        remove_worker_trees(trees)
        return 0 if args.allow_incomplete else 3
    print(f'  {"build" if pool else "baseline"} established{cap_note}\n')

    def stop_why():
        """Why no further hunk may start, or ''."""
        if RUN_STATE.out_of_time:
            return f'--max-minutes {args.max_minutes:g} reached'
        if not args.allow_orphan and os.getppid() != parent:
            # Nobody is reading this run any more; mutating on would leave a
            # tree in flux under whoever picks the worktree up next.
            print(f'\nparent process {parent} exited; stopping before the next hunk '
                  f'(--allow-orphan to keep going)')
            return 'the parent process exited'
        return ''

    def progress(done, label, verdict, note_, notes='', where=''):
        spent = time.monotonic() - started
        left = (spent / done) * (len(mutable) - done)
        eta = f', ~{left / 60:.0f}m left' if done < len(mutable) and left >= 60 else ''
        line = (f'{notes}{verdict_line(verdict, note_)}{where}  '
                f'[{spent / 60:.0f}m elapsed{eta}{cap_note}]')
        warning = cap_warning(spent, label, run_workers, args.max_minutes * 60)
        return f'{line}\n{warning}' if warning else line

    finished = {}                  # kind -> hunks done; progress() calls arrive one at a time

    def cap_warning(spent, label, workers_, cap_secs):
        """The one line saying the measured pace will not finish under the cap, or ''."""
        kind = kind_by_label.get(label, '')
        finished[kind] = finished.get(kind, 0) + 1
        if cap_secs <= 0 or RUN_STATE.projection_warned:
            return ''
        with _RUN_COST_LOCK:
            samples = {k: list(v) for k, v in RUN_STATE.hunk_secs.items()}
        judged = [x for v in samples.values() for x in v]
        if len(judged) < trusted_hunk_count(workers_):
            return ''
        overall = statistics.median(judged)
        left = {k: n - finished.get(k, 0) for k, n in kind_counts.items()
                if n - finished.get(k, 0) > 0}
        remaining = sum(left.values())
        pace = {k: pace_cost(k, samples, kept_costs, overall) for k in left}
        finish = spent + sum(n * pace[k] for k, n in left.items()) / workers_
        if remaining == 0 or finish <= cap_secs:
            return ''
        RUN_STATE.projection_warned = True
        mean = sum(n * pace[k] for k, n in left.items()) / remaining
        short = hunks_left_at_cap(spent, remaining, mean, workers_, cap_secs)
        return (f'  warning: at the measured pace this run finishes at '
                f'~{math.ceil(finish / 60)}m, past the {cap_secs / 60:g}m cap; about {short} of '
                f'the {remaining} remaining hunk(s) will likely be left UNEXAMINED')

    results, judged_by = [], set()
    unexamined, stop_reason, mutated_build = [], '', False
    try:
        if workers > 1:
            results, unexamined, stop_reason, judged_by = run_parallel(
                trees, mutable, verdict_of, args, log, pristine, stop_why, progress,
                baselines=baselines, kind_of=kind_of)
        else:
            for n, h in enumerate(mutable, 1):
                stop_reason = stop_why()
                if stop_reason:
                    unexamined = mutable[n - 1:]
                    break
                plan = STRATEGIES[verdict_of[h['file']][1]]
                label = f'{h["file"]}:{h["line"]}'
                print(f'[{n}/{len(mutable)}] reverting {label} ... ', end='', flush=True)
                note_mutant_started()
                hunk_began = time.monotonic()
                verdict, note_, built = mutate_hunk(root, guard, suites, h, plan, args, log)
                mutated_build = mutated_build or built
                if RUN_STATE.out_of_time:
                    # Whatever this hunk reached was cut off by the deadline, so it
                    # is not a verdict: the hunk goes back on the unexamined list.
                    print('stopped (--max-minutes)')
                    unexamined, stop_reason = mutable[n - 1:], stop_why()
                    break
                note_hunk_judged(kind_of(h), time.monotonic() - hunk_began)
                judged_by.update(plan['suites'])
                verify_pristine(root, pristine, f'after restoring {label}')
                print(progress(n, label, verdict, note_))
                results.append((label, verdict, note_))

        disarm_deadline()
        if unexamined and RUN_STATE.out_of_time:
            out_of_time_report(unexamined)
        elif unexamined:
            print(f'\n{len(unexamined)} hunk(s) not examined:')
            for h in unexamined:
                print(f'  UNEXAMINED    {h["file"]}:{h["line"]}')
    finally:
        remove_worker_trees(trees)

    if not args.group_child:
        record_run_cost(root, started, run_workers)

    # Leave the tree as found, with a rebuilt baseline binary so the next
    # `make full-test-run` is not testing the last mutant. An orphaned run has
    # nobody to wait for that build, so it only says so. A parallel run mutated
    # only its copies, so this tree's binary is still the baseline's.
    if needs_build and mutated_build:
        if stop_reason == 'the parent process exited':
            print('the test binary may hold a mutant: run `make test-build`')
        else:
            print('\n=== restoring baseline binary ===')
            build(root, args.jobs, log)

    print('\n' + '=' * 68)
    for label, verdict, extra in results:
        mark = LOUD_VERDICT.get(verdict, verdict)
        why = f'  - {extra}' if verdict == 'inconclusive' and extra else ''
        print(f'  {mark:<13} {label}{why}')
    for label, why in skipped_decl:
        print(f'  {"skipped":<13} {label}  - declaration-only: {why}')
    tally = {}
    for _, v, _ in results:
        tally[v] = tally.get(v, 0) + 1
    print(f'\n{len(results)} hunk(s) mutated: '
          + ', '.join(f'{v}={n}' for v, n in sorted(tally.items())))
    if skipped_decl:
        print(f'{len(skipped_decl)} hunk(s) skipped (declaration-only): every changed '
              f'line is a declaration whose revert can only fail to compile')
    if RUN_STATE.flaky_sites:
        print('\n'.join(flaky_lines()))
    inside_lines, inside_survived = inside_report(mutable)
    if inside_lines:
        print('\ninside mutants, beside the verdicts above:')
        print('\n'.join(inside_lines))
    print(f'log: {args.log}')

    survived = [r for r in results if r[1] == 'survived']
    if args.group_child and (survived or inside_survived):
        # The parent counts every group's survivors from these files, so its verdict
        # does not rest on how each child exited.
        Path(f'{args.log}.survived').write_text(''.join(
            f'{label}\n' for label in [r[0] for r in survived] + inside_survived))
    unproven = [r for r in results if r[1] in ('uncompilable', 'unreversible')]
    unjudged = [r for r in results if r[1] == 'inconclusive']
    if unproven or unjudged or uncovered or deferred or unexamined:
        incomplete = True

    if incomplete and (survived or inside_survived):
        # The survivors decide the exit, but the summary still names the part of
        # the change this run never judged.
        print(report_incomplete(uncovered, deferred, unproven, unjudged,
                                unexamined=len(unexamined), stop_reason=stop_reason,
                                survived=len(survived) + len(inside_survived)))
    if inside_survived and not survived:
        sys.stdout.flush()
        print(f'\nFAIL: {len(inside_survived)} inside mutant(s) survived, and no test detects them:',
              file=sys.stderr)
        for label in inside_survived:
            print(f'  {label}', file=sys.stderr)
        return 1
    if survived:
        # Name the suites that actually ran: a tooling hunk is judged by bats and
        # pytest, and quoting the Catch2 filter at it would misreport the verdict.
        where = 'its own filter' if pool else ' + '.join(sorted(judged_by))
        if 'catch2' in judged_by and not pool:
            where = where.replace('catch2', f'catch2 {args.tests!r}')
        hunk_of = {f"{h['file']}:{h['line']}": h for h in mutable}
        moved = extraction_targets(
            [hunk_of[label] for label, _, _ in survived if label in hunk_of],
            {p: read_or_empty(root / p) for p in added_files(hunks)},
            {p: text_at(root, base, p)
             for p in {label.rsplit(':', 1)[0] for label, _, _ in survived}})
        sys.stdout.flush()
        print(f'\nFAIL: {len(survived)} hunk(s) survived reversion - nothing in '
              f'{where} detects them:', file=sys.stderr)
        for label, _, _ in survived:
            if label in moved:
                continue
            judged = f'  {describe_key(key_of[label.rsplit(":", 1)[0]])}' if pool else ''
            print(f'  {label}{judged}', file=sys.stderr)
        auto_judged = sorted({label.rsplit(':', 1)[0] for label, _, _ in survived
                              if why_of.get(label.rsplit(':', 1)[0]) == AUTO_TESTS_WHY})
        if auto_judged:
            print(f'  {len(auto_judged)} of these file(s) ran only the tests that name them '
                  f'({", ".join(auto_judged)}); a test reaching them another way did not '
                  "run. Rerun with --tests-for 'PATH=[tag]', or --pool --confirm-survivors.",
                  file=sys.stderr)
        for label in inside_survived:
            print(f'  {label} (inside)', file=sys.stderr)
        for line in extraction_report(moved, [label for label, _, _ in unproven + unjudged]):
            print(line, file=sys.stderr)
        return 1
    n_killed = sum(1 for r in results if r[1].startswith('killed'))
    if not (unproven or unjudged or deferred or unexamined):
        finish_proof(n_killed)
    if incomplete:
        print(report_incomplete(uncovered, deferred, unproven, unjudged,
                                unexamined=len(unexamined), stop_reason=stop_reason))
        return 0 if args.allow_incomplete else 3
    n_by_timeout = sum(1 for r in results if r[1] == 'killed (timeout)')
    timeout_note = (f' ({n_by_timeout} by timeout: re-confirmed hang)'
                    if n_by_timeout else '')
    if skipped_decl:
        print(f'\nVERDICT: CLEAN ({len(skipped_decl)} hunk(s) not built: declaration-only, '
              f'unexamined){timeout_note}{flaky_clause()} - every other hunk was mutated and '
              f'every mutant was killed.')
    else:
        print(f'\nVERDICT: CLEAN{timeout_note}{flaky_clause()} - every changed hunk was '
              f'mutated and every mutant was killed.')
    return 0


def run_groups(root, guard, args, base, groups, started, incomplete, uncovered, deferred):
    """Run each (filter, paths) group as its own child run; the worst exit wins.

    A child gets the parent's base, its own files and filter, and what is left of
    the parent's time budget. Children record no proof: none of them saw the
    whole change.

    A child mutates its group's files in this tree, so the parent marks them in
    its own guard while the child runs: the parent's stop handler then restores
    them even when a child dies before its own restore, and a child that exits
    leaving a file changed has it put back and named here.
    """
    passthrough = ['--jobs', str(args.jobs), '--shards', str(args.shards),
                   '--workers', str(args.workers), '--timeout', str(args.timeout),
                   '--inside', str(args.inside)]
    for flag in ('no_skip_comments', 'no_skip_declarations', 'allow_orphan', 'release'):
        if getattr(args, flag):
            passthrough.append('--' + flag.replace('_', '-'))
    if args.worker_dir:
        passthrough += ['--worker-dir', args.worker_dir]
    for pattern in args.first or ():
        passthrough += ['--first', pattern]
    codes, not_started, survivors = [], 0, []
    for i, ((filt, shell, python), paths) in enumerate(groups, 1):
        left = args.max_minutes - (time.monotonic() - started) / 60
        if args.max_minutes > 0 and left < 1:
            print(f'\n=== group {i}/{len(groups)} not started: --max-minutes '
                  f'{args.max_minutes:g} reached ===')
            for path in paths:
                print(f'  UNEXAMINED    {path}')
            not_started += len(paths)
            codes.append(None)
            continue
        print(f'\n=== group {i}/{len(groups)}: {describe_key((filt, shell, python))}  '
              f'({len(paths)} file(s)) ===', flush=True)
        cmd = [sys.executable, str(Path(__file__).resolve()), '--group-child', '--no-record',
               '--base', base, '--group-files', '\n'.join(paths), '--tests', filt,
               '--shell-tests', shell, '--python-tests', python,
               '--max-hunks', '0', '--log', f'{args.log}.g{i}',
               '--max-minutes', f'{left:.2f}' if args.max_minutes > 0 else '0'] + passthrough
        for path in paths:
            guard.capture(path)
            guard.mark(path)
        # A child that stops before clearing its own file would leave an earlier
        # run's survivors to be counted as this run's.
        Path(f'{args.log}.g{i}.survived').unlink(missing_ok=True)
        sys.stdout.flush()
        p = tracked_proc(cmd, root, stdout=sys.stdout)
        try:
            p.wait()
        finally:
            untrack_proc(p)
        for path in paths:
            if restore_file(root, path, guard.pristine[path], guard.modes.get(path)):
                print(f'  RESTORED      {path}: the group left it changed', flush=True)
            guard.dirty.discard(path)
        codes.append(p.returncode if p.returncode >= 0 else 128 - p.returncode)
        child_survived = Path(f'{args.log}.g{i}.survived')
        if child_survived.is_file():
            survivors += [s for s in child_survived.read_text().split('\n') if s]
            child_survived.unlink()
        child_flaky = Path(f'{args.log}.g{i}.flaky')
        if child_flaky.is_file():
            RUN_STATE.flaky_sites |= set(child_flaky.read_text().split('\n')) - {''}
            child_flaky.unlink()
    print('\n' + '=' * 68)
    if RUN_STATE.flaky_sites:
        print('\n'.join(flaky_lines()))
    for (key, paths), code in zip(groups, codes):
        print(f'  exit {3 if code is None else code}  {describe_key(key)}  '
              f'({len(paths)} file(s))')
    short_groups = codes.count(3)
    # A group that named survivors fails the run however it exited; one that exited 1
    # without naming them still has survivors, of a count only its own output shows.
    n_survived = len(survivors) or (1 in codes and 'Some')
    if incomplete or not_started or short_groups:
        print(report_incomplete(
            uncovered, deferred, survived=n_survived, short_groups=short_groups,
            not_started=not_started,
            stop_reason=f'--max-minutes {args.max_minutes:g} reached before their group started'))
    codes = [3 if code is None else code for code in codes]
    worst = combine_exits(codes + ([3] if incomplete else []) + ([1] if survivors else []))
    if worst == 3 and args.allow_incomplete:
        return 0
    if worst == 1 and not (incomplete or not_started or short_groups):
        print(f'\nVERDICT: SURVIVED - {n_survived} hunk(s) across the groups above, '
              'each needs a test that pins it:')
        for label in survivors:
            print(f'  {label}')
    if worst == 0:
        print(f'\nVERDICT: CLEAN{flaky_clause()} - every group mutated every hunk and killed '
              'every mutant (not recorded as proven: each group saw only its own files)')
    return worst


def report_incomplete(uncovered, deferred, unproven=(), unjudged=(), unexamined=0,
                      stop_reason='', survived=0, short_groups=0, not_started=0):
    """The line that stops a partial run from reading like a whole one.

    `survived`: how many survivors the run has, listed above ('Some' when
    a group exited 1 without naming them). `short_groups`: groups that
    ran but did not examine all of their own files. `not_started`: files whose
    group never started, for `stop_reason`.
    """
    parts = []
    if uncovered:
        parts.append(f'{len(uncovered)} path(s) NOT COVERED')
    if unproven:
        parts.append(f'{len(unproven)} hunk(s) mutated but never judged by a test')
    if unjudged:
        parts.append(f'{len(unjudged)} hunk(s) whose suite exited without a verdict')
    if deferred:
        parts.append(f'{deferred} hunk(s) deferred by --only/--limit')
    if unexamined:
        parts.append(f'{unexamined} hunk(s) UNEXAMINED: {stop_reason}')
    if short_groups:
        parts.append(f'{short_groups} group(s) INCOMPLETE, each named above')
    if not_started:
        parts.append(f'{not_started} file(s) UNEXAMINED: {stop_reason}')
    return ('\nVERDICT: INCOMPLETE - this run did not examine the whole change: '
            + '; '.join(parts) + '.\n'
            + (f'{survived} hunk(s) SURVIVED above: each needs a test that pins it. '
               if survived else
               'Nothing survived, but that is not evidence for the part above. ')
            + 'Mutate it by hand and say so in the commit body, or accept it with '
            '--allow-incomplete.')


if __name__ == '__main__':
    try:
        sys.exit(main())
    except (BuildUnavailable, TreeDrift) as e:
        # Exit 2 is the harness-stopped code, alongside a broken or red baseline:
        # the run produced no verdict, which is not the same as a clean one.
        # Flushed first: stdout is block-buffered to a pipe while stderr is not,
        # so an unflushed progress line otherwise lands below the failure.
        sys.stdout.flush()
        print(f'\nFAIL: {e}', file=sys.stderr)
        sys.exit(2)
