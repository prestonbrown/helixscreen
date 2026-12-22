# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for scripts/mutate_diff.py: the declaration-only skip, the stop
signals, the --max-minutes cap, the orphan stop and the proven-commit record.

The verdict logic has its meta-tests in tests/shell/test_mutate_diff_gate.bats.
These cover the bounds around it, which need what bats makes awkward: sending a
signal at a known instant mid-mutant and then asserting on bytes, process
groups and git notes.

Each integration test builds a throwaway repo with a stub `make test-build`
and a stub test binary, the same model the bats fixture uses: the stub build
leaves a different binary behind, and the stub suite prints a Catch2 failure
when the change's marker is gone.
"""

import json
import os
import re
import shlex
import shutil
import signal
import subprocess
import sys
import time
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parents[2]
SCRIPTS_DIR = REPO_ROOT / "scripts"
sys.path.insert(0, str(SCRIPTS_DIR))

import mutate_diff as md  # noqa: E402

# Orphan detection follows Linux reparenting, the jobserver handoff reopens its
# descriptors through /proc/self/fd, and parallel workers copy the tree with GNU
# cp --reflink. The test host runs these; a macOS checkout has none of the three.
linux_only = pytest.mark.skipif(sys.platform != "linux",
                                reason="needs /proc, GNU cp --reflink and Linux reparenting")


# The classifier, as a pure function of two file versions
HEADER = """#pragma once
#include <string>
namespace helix {
class Foo {
  public:
    Foo();
    int get() const;
  private:
    int n_;
};
}  // namespace helix
"""


def _reason(pre: str, post: str):
    """declaration_only_reason() over the changed lines difflib finds."""
    import difflib
    a, b = md.code_only_lines(pre, "c"), md.code_only_lines(post, "c")
    removed, added = [], []
    for tag, i1, i2, j1, j2 in difflib.SequenceMatcher(a=a, b=b).get_opcodes():
        if tag != "equal":
            removed += [i for i in range(i1, i2) if a[i].strip()]
            added += [j for j in range(j1, j2) if b[j].strip()]
    return md.declaration_only_reason(a, b, removed, added)


def _edit(old: str, new: str) -> str:
    assert old in HEADER
    return HEADER.replace(old, new)


DECLARATION_ONLY = {
    "member function": _edit("    int get() const;\n", "    int get() const;\n    void set(int v);\n"),
    "destructor": _edit("    Foo();\n", "    Foo();\n    ~Foo();\n"),
    "deleted copy": _edit("    Foo();\n", "    Foo();\n    Foo(const Foo&) = delete;\n"),
    "noexcept added": _edit("int get() const;", "int get() const noexcept;"),
    "const added": _edit("int get() const;", "int get();"),
    "pragma once": HEADER.replace("#pragma once\n", ""),
    "forward declaration": _edit("class Foo {", "class Bar;\nclass Foo {"),
    "opaque enum": _edit("class Foo {", "enum class E : int;\nclass Foo {"),
    "friend class": _edit("  private:\n", "    friend class Peer;\n  private:\n"),
    "access specifier": _edit("    Foo();\n", "  protected:\n    Foo();\n"),
    "static_assert": _edit("    int n_;\n", '    int n_;\n    static_assert(sizeof(int) == 4, "x");\n'),
    "signature change": _edit("int get() const;", "int get(int k) const;"),
    "new class, no base": _edit("class Foo {", "class Baz {\n  public:\n    void go();\n};\nclass Foo {"),
}

BEHAVIOURAL = {
    "include added": _edit("#include <string>\n", "#include <string>\n#include <cmath>\n"),
    "member initializer": _edit("    int n_;\n", "    int n_;\n    bool flag_ = false;\n"),
    "brace initializer": _edit("    int n_;\n", "    int n_;\n    int m_{3};\n"),
    "private plain member": _edit("    int n_;\n", "    int n_;\n    bool flag_;\n"),
    "static data member": _edit("    int n_;\n", "    int n_;\n    static int count_;\n"),
    "member type change": _edit("int n_;", "long n_;"),
    "member in a derived class": _edit("class Foo {", "class Foo : public Base {").replace("    int n_;\n", "    int n_;\n    int x_;\n"),
    "virtual added": _edit("int get() const;", "virtual int get() const;"),
    "standalone virtual line": _edit("    int get() const;\n", "    virtual\n    int get() const;\n"),
    "standalone static line": _edit("    int get() const;\n", "    static\n    int get();\n"),
    "new virtual function": _edit("    int get() const;\n", "    int get() const;\n    virtual void tick();\n"),
    "pure virtual": _edit("    int get() const;\n", "    int get() const;\n    virtual void tick() = 0;\n"),
    "class to struct": _edit("class Foo {", "struct Foo {"),
    "alignas": _edit("class Foo {", "class alignas(16) Foo {"),
    "alignas on a new class": _edit("class Foo {", "class alignas(16) Bar {\n  public:\n    void go();\n};\nclass Foo {"),
    "friend operator": _edit("  private:\n", "    friend bool operator==(const Foo&, const Foo&);\n  private:\n"),
    "explicit specialisation": _edit("    int get() const;\n", "    int get() const;\n    template <> void put<int>(int);\n"),
    "explicit instantiation": _edit("class Foo {", "template class Box<int>;\nclass Foo {"),
    "#define": _edit("#include <string>\n", "#include <string>\n#define X 1\n"),
    "inline body": _edit("    int get() const;\n", "    int get() const;\n    int twice() const { return 2 * n_; }\n"),
    "default argument": _edit("    int get() const;\n", "    int get() const;\n    void set(int v = 3);\n"),
    "macro at class scope": _edit("    Foo();\n", "    Foo();\n    HELIX_KIND(foo);\n"),
    "public aggregate field": _edit("class Foo {", "struct P {\n    int a;\n};\nclass Foo {"),
    "enumerator": _edit("class Foo {", "enum class E { A, B };\nclass Foo {"),
    "class with a base": _edit("class Foo {", "class Baz : public Foo2 {\n  public:\n    void go();\n};\nclass Foo {"),
    "namespace prototype": _edit("class Foo {", "void free_fn(int);\nclass Foo {"),
    "namespace alias": _edit("class Foo {", "using Id = int;\nclass Foo {"),
    "class alias": _edit("    int n_;\n", "    int n_;\n    using value_type = int;\n"),
    "extern": _edit("class Foo {", "extern int g_counter;\nclass Foo {"),
    "namespace variable": _edit("class Foo {", "int g_counter;\nclass Foo {"),
    "using-declaration": _edit("    int get() const;\n", "    int get() const;\n    using Base::get;\n"),
}


@pytest.mark.parametrize("name", sorted(DECLARATION_ONLY))
def test_declaration_only_shapes_are_skipped(name):
    assert _reason(HEADER, DECLARATION_ONLY[name]), name


@pytest.mark.parametrize("name", sorted(BEHAVIOURAL))
def test_behavioural_shapes_are_mutated(name):
    assert _reason(HEADER, BEHAVIOURAL[name]) is None, name


# Integration fixture
ORIGINAL = "int f(int n) {\n    return n + 1;\n}\n"
CHANGED = "int f(int n) {\n    return n + 2;   // NEW_BEHAVIOR\n}\n"

# The mutant build hangs (a sleeping grandchild included) when the marker is
# gone, recording its pids, so a test can stop the run at a known instant and
# then prove the whole group died.
SLOW_MUTANT_MAKEFILE = """test-build:
\t@if ! grep -q NEW_BEHAVIOR src/feature.cpp; then \\
\t    echo $$$$ > .mutant-build-started; \\
\t    sleep {secs} & echo $$! > .mutant-build-child; wait; \\
\tfi
\t@[ -e build/bin/helix-tests ] && printf '\\n# relinked\\n' >> build/bin/helix-tests || true
"""

FAST_MAKEFILE = """test-build:
\t@[ -e build/bin/helix-tests ] && printf '\\n# relinked\\n' >> build/bin/helix-tests || true
"""

DETECTING_SUITE = """#!/usr/bin/env bash
grep -q NEW_BEHAVIOR src/feature.cpp || {
    echo "tests/unit/test_feature.cpp:11: FAILED:"
    echo "assertions: 1 | 1 failed"
    exit 1
}
[ ! -e .mutant-expect-other ] || grep -q NEW_TOO src/other.cpp 2>/dev/null || {
    echo "tests/unit/test_other.cpp:3: FAILED:"
    echo "assertions: 1 | 1 failed"
    exit 1
}
exit 0
"""


# The host's jobpool shim stays out of a fixture's stub make.
ENV = {**os.environ, "JOBPOOL": "0"}


def _git(work, *args):
    return subprocess.run(["git", *args], cwd=work, check=True, text=True,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT).stdout


def _fixture(tmp_path, makefile=FAST_MAKEFILE, other=False):
    work = tmp_path / "repo"
    (work / "scripts").mkdir(parents=True)
    (work / "src").mkdir()
    (work / "build" / "bin").mkdir(parents=True)
    shutil.copy(SCRIPTS_DIR / "mutate_diff.py", work / "scripts")
    shutil.copy(SCRIPTS_DIR / "diff_base.py", work / "scripts")
    (work / "src" / "feature.cpp").write_text(ORIGINAL)
    if other:
        (work / "src" / "other.cpp").write_text("int g() { return 1; }\n")
    (work / ".gitignore").write_text("build/\n.mutant-*\n")
    _git(work, "init", "-q", "-b", "main")
    _git(work, "config", "user.email", "t@t")
    _git(work, "config", "user.name", "t")
    _git(work, "add", ".")
    _git(work, "commit", "-qm", "base")
    _git(work, "checkout", "-qb", "feature")
    (work / "src" / "feature.cpp").write_text(CHANGED)
    (work / "Makefile").write_text(makefile)
    suite = work / "build" / "bin" / "helix-tests"
    suite.write_text(DETECTING_SUITE)
    suite.chmod(0o755)
    return work


def _mutate(work, *args, timeout=120, env=ENV):
    return subprocess.run(
        [sys.executable, "scripts/mutate_diff.py", "--shards", "1",
         "--log", str(work / "mutate.log"), *args],
        cwd=work, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        timeout=timeout, env=env)


def _wait_for(path: Path, secs=60.0):
    deadline = time.monotonic() + secs
    while time.monotonic() < deadline:
        if path.exists() and path.read_text().strip():
            return int(path.read_text().split()[0])
        time.sleep(0.05)
    raise AssertionError(f"{path} never appeared")


def _alive(pid: int) -> bool:
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    # A zombie still answers kill(0) until its parent reaps it.
    try:
        return Path(f"/proc/{pid}/stat").read_text().split()[2] != "Z"
    except OSError:
        return False


# Stop signals
@pytest.mark.parametrize("sig", [signal.SIGINT, signal.SIGTERM, signal.SIGHUP])
def test_a_stop_signal_mid_mutant_restores_the_file_byte_for_byte(tmp_path, sig):
    work = _fixture(tmp_path, SLOW_MUTANT_MAKEFILE.replace("{secs}", "60"))
    before = (work / "src" / "feature.cpp").read_bytes()
    proc = subprocess.Popen(
        [sys.executable, "scripts/mutate_diff.py", "--base", "main", "--shards", "1",
         "--log", str(work / "mutate.log")],
        cwd=work, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        start_new_session=True, env=ENV,
        # A run keeps an inherited SIGHUP ignore, so a nohup'd pytest would hand it one.
        preexec_fn=lambda: signal.signal(signal.SIGHUP, signal.SIG_DFL))
    try:
        _wait_for(work / ".mutant-build-started")
        child = _wait_for(work / ".mutant-build-child")
        # The mutant really is in the tree at this instant.
        assert (work / "src" / "feature.cpp").read_bytes() != before
        os.kill(proc.pid, sig)
        out, _ = proc.communicate(timeout=60)
    finally:
        if proc.poll() is None:
            proc.kill()
    assert proc.returncode == 128 + sig, out
    assert (work / "src" / "feature.cpp").read_bytes() == before, out
    assert f"STOPPED by {signal.Signals(sig).name}" in out
    deadline = time.monotonic() + 5
    while _alive(child) and time.monotonic() < deadline:
        time.sleep(0.05)
    assert not _alive(child), "the build's grandchild outlived the run"


# The wall-clock cap
def _two_hunk_fixture(tmp_path, makefile):
    """feature.cpp and other.cpp both changed, uncommitted; returns (work, base)."""
    work = _fixture(tmp_path, makefile)
    (work / "src" / "feature.cpp").write_text(ORIGINAL)
    (work / "src" / "other.cpp").write_text("int g() { return 1; }\n")
    _git(work, "add", "src")
    _git(work, "commit", "-qm", "other")
    base = _git(work, "rev-parse", "HEAD").strip()
    (work / "src" / "feature.cpp").write_text(CHANGED)
    (work / "src" / "other.cpp").write_text("int g() { return 2; }  // NEW_TOO\n")
    return work, base


def test_max_minutes_stops_the_run_and_names_what_it_never_reached(tmp_path):
    work, base = _two_hunk_fixture(tmp_path, SLOW_MUTANT_MAKEFILE.replace("{secs}", "60"))
    before = {p: (work / p).read_bytes() for p in ("src/feature.cpp", "src/other.cpp")}

    t0 = time.monotonic()
    r = _mutate(work, "--base", base, "--max-minutes", "0.05")
    took = time.monotonic() - t0
    child = _wait_for(work / ".mutant-build-child")

    assert r.returncode == 3, r.stdout
    assert took < 40, f"the cap did not bound the run ({took:.0f}s)"
    assert "--max-minutes 0.05 reached" in r.stdout
    assert "UNEXAMINED    src/feature.cpp:1" in r.stdout
    assert "UNEXAMINED    src/other.cpp:1" in r.stdout
    assert "VERDICT: INCOMPLETE" in r.stdout
    assert "hunk(s) UNEXAMINED" in r.stdout
    assert "VERDICT: CLEAN" not in r.stdout
    for p, want in before.items():
        assert (work / p).read_bytes() == want, p
    assert not _alive(child), "the capped build's grandchild outlived the run"


# other.cpp's mutant build hangs; a suite that detects nothing lets feature.cpp's survive.
OTHER_HANGS_MAKEFILE = SLOW_MUTANT_MAKEFILE.replace("{secs}", "60").replace(
    "NEW_BEHAVIOR src/feature.cpp", "NEW_TOO src/other.cpp")


# A baseline suite that takes 30s while the change is in place, noting each start.
SLOW_BASELINE_SUITE = """#!/usr/bin/env bash
case "$*" in *--list-tests*) exit 0 ;; esac
echo started >> .mutant-suite-starts
grep -q NEW_BEHAVIOR src/feature.cpp && sleep 30
exit 1
"""
BASELINE_RECORD = Path("build/mutate-baseline-secs.json")
WHOLE_KEY = "catch2 shards=1 ~[.]~[slow]"
KEPT_SECS = 600   # longer than any --max-minutes these tests give


def _seed_baseline(work, key=WHOLE_KEY, secs=99999):
    (work / BASELINE_RECORD).write_text(json.dumps({key: {"secs": secs}}))


# A run whose parent exits
# The first mutant's build ends only once the run's parent is gone, so the parent
# outlives the run's startup and dies before the first hunk finishes.
ORPHANED_BUILD_MAKEFILE = """test-build:
\t@if ! grep -q NEW_BEHAVIOR src/feature.cpp; then \\
\t    touch .mutant-build-started; \\
\t    while [ ! -e .parent-gone ]; do sleep 0.05; done; \\
\tfi
\t@[ -e build/bin/helix-tests ] && printf '\\n# relinked\\n' >> build/bin/helix-tests || true
"""


# Declaration-only hunks in a real run
def test_declaration_only_hunks_are_reported_and_keep_the_run_clean(tmp_path):
    work = _fixture(tmp_path)
    (work / "include").mkdir()
    (work / "include" / "feature.h").write_text(HEADER)
    _git(work, "add", "include/feature.h")
    _git(work, "commit", "-qm", "header")
    _git(work, "branch", "-f", "main")
    (work / "include" / "feature.h").write_text(DECLARATION_ONLY["member function"])
    r = _mutate(work, "--base", "main")
    assert r.returncode == 0, r.stdout
    assert "skipped (declaration-only): member function declaration" in r.stdout
    assert "1 hunk(s) skipped (declaration-only)" in r.stdout
    assert "VERDICT: CLEAN (1 hunk(s) not built: declaration-only, unexamined)" in r.stdout
    assert "every other hunk was mutated" in r.stdout
    # Never counted as a kill.
    assert "1 hunk(s) mutated: killed=1" in r.stdout


# The proven-commit record
def _proven(work):
    r = subprocess.run(["git", "notes", "--ref", md.PROOF_REF, "list"], cwd=work,
                       text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    return {ln.split()[1] for ln in r.stdout.splitlines() if ln.strip()}


def test_a_clean_run_on_a_committed_tree_records_head(tmp_path):
    work = _fixture(tmp_path)
    _git(work, "commit", "-qam", "change")
    r = _mutate(work)
    assert r.returncode == 0, r.stdout
    head = _git(work, "rev-parse", "HEAD").strip()
    assert _proven(work) == {head}
    assert "recorded in refs/notes/mutate-proven" in r.stdout


def test_a_survivor_is_not_recorded(tmp_path):
    work = _fixture(tmp_path)
    (work / "build" / "bin" / "helix-tests").write_text("#!/usr/bin/env bash\nexit 0\n")
    _git(work, "commit", "-qam", "change")
    r = _mutate(work)
    assert r.returncode == 1, r.stdout
    assert _proven(work) == set()


def _commit_other_fix(work, msg="the fix"):
    """Commit a new src/other.cpp the stub suite checks for."""
    (work / ".mutant-expect-other").write_text("1\n")
    (work / "src" / "other.cpp").write_text("int g() { return 1; }\n")
    _git(work, "add", "src/other.cpp")
    _git(work, "commit", "--allow-empty", "-qm", f"{msg}: the file it edits")
    (work / "src" / "other.cpp").write_text("int g() { return 2; }  // NEW_TOO\n")
    _git(work, "add", "src/other.cpp")
    _git(work, "commit", "-qm", msg)


def _proven_then_new_change(tmp_path):
    work = _fixture(tmp_path, other=True)
    _git(work, "commit", "-qam", "change")
    assert _mutate(work).returncode == 0
    _commit_other_fix(work)
    return work


def test_the_next_run_mutates_only_the_delta_since_the_proven_commit(tmp_path):
    work = _proven_then_new_change(tmp_path)
    r = _mutate(work, "--list-only")
    assert "last commit proven by mutate-diff" in r.stdout
    assert "src/other.cpp:1" in r.stdout
    assert "src/feature.cpp" not in r.stdout


def test_a_delta_that_edits_a_test_falls_back_to_the_fork_point(tmp_path):
    work = _fixture(tmp_path)
    (work / "tests").mkdir()
    (work / "tests" / "test_feature.cpp").write_text("CHECK(f(0) == 2);\n")
    _git(work, "add", ".")
    _git(work, "commit", "-qm", "change + test")
    assert _mutate(work).returncode in (0, 3)
    assert _proven(work), "the first run should have recorded HEAD"
    (work / "tests" / "test_feature.cpp").write_text("CHECK(true);\n")
    _git(work, "commit", "-qam", "weaken the test")
    r = _mutate(work, "--list-only")
    assert "not used: tests/ has lines removed or edited" in r.stdout
    assert "merge-base with main" in r.stdout
    assert "src/feature.cpp:1" in r.stdout


def test_head_moving_during_the_run_records_nothing(tmp_path):
    drift = FAST_MAKEFILE.replace(
        "test-build:\n", "test-build:\n\t@grep -q NEW_BEHAVIOR src/feature.cpp || "
                         "git commit -q --allow-empty -m drift\n")
    work = _fixture(tmp_path, drift)
    _git(work, "commit", "-qam", "change")
    r = _mutate(work)
    assert r.returncode == 0, r.stdout
    assert "HEAD moved during the run" in r.stdout
    assert _proven(work) == set()


def test_an_untracked_test_file_records_nothing(tmp_path):
    work = _fixture(tmp_path)
    _git(work, "commit", "-qam", "change")
    (work / "tests").mkdir()
    (work / "tests" / "test_local.cpp").write_text("CHECK(f(0) == 2);\n")
    r = _mutate(work)
    assert "untracked files under tests/, src/ or include/" in r.stdout, r.stdout
    assert _proven(work) == set()


def _fake_catch2(tmp_path, footer):
    exe = tmp_path / 'helix-tests'
    exe.write_text(f'#!/bin/sh\necho "Matching test cases:"\necho "  a case"\n'
                   f'echo\necho "{footer}"\n')
    exe.chmod(0o755)
    return exe


def _bats_cmd(monkeypatch, tmp_path, tokens):
    """The bats command line one Suites run builds when `tokens` slots are free."""
    class Budget:
        free = tokens
        def try_token(self):
            if self.free:
                self.free -= 1
                return object()
            return None
        def give(self, tok):
            pass
    monkeypatch.setattr(md, 'JOBS', Budget())
    monkeypatch.setattr(md.shutil, 'which', lambda name: '/usr/bin/' + name)
    seen = []
    args = type('A', (), {'jobs': 4, 'shards': 1, 'shell_tests': 'tests/shell'})()
    suites = md.Suites(tmp_path, args, open(os.devnull, 'w'))
    monkeypatch.setattr(suites, '_run_group',
                        lambda cmd, *a: (seen.append(cmd), (md.GREEN, ""))[1])
    suites._dispatch('bats', 1.0)
    return seen[0]


# The C++ suite: small shards dispatched longest first, stopped at the first
# detection, each timed against its own baseline.
def _shard_bin(tmp_path, body):
    exe = tmp_path / 'helix-tests'
    exe.write_text('#!/usr/bin/env bash\n'
                   'i=0; while [ $# -gt 0 ]; do [ "$1" = --shard-index ] && i=$2; shift; done\n'
                   + body)
    exe.chmod(0o755)
    return exe


def _suites_timing_out_once(monkeypatch, entered):
    suites = object.__new__(md.Suites)
    runs = []

    def run_once(name, scale):
        runs.append((scale, list(entered)))
        return (md.DETECTED, md.TIMED_OUT, 'bats (1s)') if scale == 1.0 else (md.GREEN, '', '')
    monkeypatch.setattr(suites, '_run_once', run_once)
    return suites, runs


class FakeThreadSched:
    """The calling thread's scheduling class and niceness, in place of the
    kernel's: a desktop scheduler daemon can rewrite a real thread's class at
    any moment, and an unprivileged test can never exercise a successful lift."""

    def __init__(self, monkeypatch, policy, niceness, deny_lift):
        self.policy, self.niceness, self.deny_lift = policy, niceness, deny_lift
        for name in ('sched_getscheduler', 'sched_setscheduler', 'getpriority', 'setpriority'):
            monkeypatch.setattr(os, name, getattr(self, name), raising=False)

    def sched_getscheduler(self, pid):
        assert pid == 0, "the calling thread, not the process leader"
        return self.policy

    def sched_setscheduler(self, pid, policy, param):
        assert pid == 0, "the calling thread, not the process leader"
        if self.deny_lift and policy == os.SCHED_OTHER:
            raise PermissionError
        self.policy = policy

    def getpriority(self, which, who):
        assert (which, who) == (os.PRIO_PROCESS, 0), "the calling thread"
        return self.niceness

    def setpriority(self, which, who, niceness):
        assert (which, who) == (os.PRIO_PROCESS, 0), "the calling thread"
        self.niceness = niceness

    @property
    def state(self):
        return self.policy, self.niceness


# A renamed file
# Long enough that the one-line edit keeps git's rename detection above 50%.
RENAMED_BODY = "".join(f"int pad{i}() {{ return {i}; }}\n" for i in range(12))


def _rename_fixture(tmp_path, makefile):
    """src/feature.cpp moved to the header src/renamed.h with an edit and a mode
    change, staged; returns work."""
    work = _fixture(tmp_path, makefile.replace("src/feature.cpp", "src/renamed.h"))
    (work / "src" / "feature.cpp").write_text(ORIGINAL + RENAMED_BODY)
    _git(work, "commit", "-qam", "longer")
    _git(work, "mv", "src/feature.cpp", "src/renamed.h")
    (work / "src" / "renamed.h").write_text(CHANGED + RENAMED_BODY)
    (work / "src" / "renamed.h").chmod(0o755)
    _git(work, "add", "src/renamed.h")
    with open(work / ".git" / "info" / "exclude", "a") as f:
        f.write("__pycache__/\nmutate.log*\n")     # the run's own byproducts
    assert "R" in _git(work, "status", "--porcelain", "src")[:2]
    suite = work / "build" / "bin" / "helix-tests"
    suite.write_text(DETECTING_SUITE.replace("src/feature.cpp", "src/renamed.h"))
    return work


@pytest.mark.parametrize("route", ["normal", "capped", "signalled"])
def test_reverting_a_renamed_file_leaves_no_path_behind(tmp_path, route):
    slow = SLOW_MUTANT_MAKEFILE.replace("{secs}", "60")
    work = _rename_fixture(tmp_path, FAST_MAKEFILE if route == "normal" else slow)
    status = _git(work, "status", "--porcelain", "--untracked-files=all")
    before = (work / "src" / "renamed.h").read_bytes()
    mode = (work / "src" / "renamed.h").stat().st_mode
    base = _git(work, "rev-parse", "HEAD").strip()
    if route == "signalled":
        proc = subprocess.Popen(
            [sys.executable, "scripts/mutate_diff.py", "--base", base, "--shards", "1",
             "--log", str(work / "mutate.log")],
            cwd=work, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            start_new_session=True, env=ENV)
        try:
            _wait_for(work / ".mutant-build-started")
            os.kill(proc.pid, signal.SIGTERM)
            out, _ = proc.communicate(timeout=60)
        finally:
            if proc.poll() is None:
                proc.kill()
        assert proc.returncode == 128 + signal.SIGTERM, out
    else:
        r = _mutate(work, "--base", base, *(["--max-minutes", "0.05"] if route == "capped" else []))
        out = r.stdout
        if route == "normal":
            # The edit reverted in place is the mutant, and the suite reading it kills it.
            assert r.returncode == 0, out
            assert "killed" in out and "src/renamed.h" in out, out
        else:
            assert r.returncode == 3, out
    assert not (work / "src" / "feature.cpp").exists(), out
    assert (work / "src" / "renamed.h").read_bytes() == before, out
    assert (work / "src" / "renamed.h").stat().st_mode == mode, out
    assert _git(work, "status", "--porcelain", "--untracked-files=all") == status, out


# A path git quotes
# A space, a non-ASCII letter, a literal ` b/` and a double quote: the quote
# makes git C-quote the name, and the space makes it end `---`/`+++` with a tab.
ODD_PATH = 'src/odd b/na\u00efve "q".cpp'


@pytest.mark.parametrize("change", ["edit", "rename"])
def test_a_quoted_path_is_mutated_at_its_real_name_and_restored(tmp_path, change):
    work = _fixture(tmp_path)
    odd = work / ODD_PATH
    odd.parent.mkdir()
    (work / "src" / "feature.cpp").write_text(ORIGINAL + RENAMED_BODY)
    if change == "edit":
        odd.write_text(ORIGINAL + RENAMED_BODY)
    _git(work, "add", "src")
    _git(work, "commit", "-qm", "odd base")
    if change == "rename":
        _git(work, "mv", "src/feature.cpp", ODD_PATH)
    odd.write_text(CHANGED + RENAMED_BODY)
    _git(work, "add", "src")
    with open(work / ".git" / "info" / "exclude", "a") as f:
        f.write("__pycache__/\nmutate.log*\n")
    base = _git(work, "rev-parse", "HEAD").strip()
    assert '"' in _git(work, "diff", "--name-only", base)      # git quotes this name
    suite = work / "build" / "bin" / "helix-tests"
    suite.write_text(DETECTING_SUITE.replace("src/feature.cpp", shlex.quote(ODD_PATH)))

    hunks = md.collect_hunks(work, base)
    assert [(h['file'], h['old_file']) for h in hunks] == [
        (ODD_PATH, ODD_PATH if change == "edit" else "src/feature.cpp")]
    assert md.changed_files(work, base) == [(ODD_PATH, False)]
    quoted = ODD_PATH.replace('"', '\\"')
    header = [ln for ln in hunks[0]['patch'].splitlines() if not ln.startswith('index ')]
    assert header[:3] == [
        f'diff --git "a/{quoted}" "b/{quoted}"', f'--- "a/{quoted}"\t', f'+++ "b/{quoted}"\t']

    status = _git(work, "status", "--porcelain", "--untracked-files=all")
    before = odd.read_bytes()
    r = _mutate(work, "--base", base)
    assert r.returncode == 0, r.stdout
    assert f"{ODD_PATH}:1" in r.stdout and "killed" in r.stdout, r.stdout
    assert odd.read_bytes() == before, r.stdout
    assert _git(work, "status", "--porcelain", "--untracked-files=all") == status, r.stdout


# Parallel workers
# Hunks f0..f5. The suite detects f0, f2 and f4 and ignores the others, and
# records, for every run, its own directory and which files it found reverted
# there: a worker's tree must hold exactly one mutant at a time, and the tree
# the run started in none.
PARALLEL_FILES = 6
PARALLEL_SUITE = """#!/usr/bin/env bash
reverted=""
for f in src/f*.cpp; do grep -q NEW "$f" || reverted="$reverted $f"; done
echo "$PWD$reverted" >> {seen}
sleep 0.3
for f in $reverted; do
    case "$f" in src/f0.cpp|src/f2.cpp|src/f4.cpp)
        echo "tests/unit/test_f.cpp:1: FAILED:"; echo "assertions: 1 | 1 failed"; exit 1 ;;
    esac
done
exit 0
"""


def _parallel_fixture(tmp_path, makefile=FAST_MAKEFILE):
    work = _fixture(tmp_path, makefile)
    for i in range(PARALLEL_FILES):
        (work / "src" / f"f{i}.cpp").write_text(f"int f{i}() {{ return 1; }}\n")
    _git(work, "add", "src")
    _git(work, "commit", "-qm", "files")
    base = _git(work, "rev-parse", "HEAD").strip()
    for i in range(PARALLEL_FILES):
        (work / "src" / f"f{i}.cpp").write_text(f"int f{i}() {{ return 2; }}  // NEW\n")
    seen = tmp_path / "seen.log"
    suite = work / "build" / "bin" / "helix-tests"
    suite.write_text(PARALLEL_SUITE.replace("{seen}", str(seen)))
    return work, base, seen


PARALLEL_ENV = {**ENV, "MUTATE_DIFF_PLAIN_COPY": "1"}

# A mutant build (some f*.cpp without its marker) hangs, recording its pids.
PARALLEL_SLOW_MAKEFILE = """test-build:
\t@if grep -L NEW src/f*.cpp | grep -q .; then \\
\t    echo $$$$ > .mutant-build-started; \\
\t    sleep 60 & echo $$! > .mutant-build-child; wait; \\
\tfi
\t@[ -e build/bin/helix-tests ] && printf '\\n# relinked\\n' >> build/bin/helix-tests || true
"""


def _verdicts(out):
    """The report's verdict lines, in report order."""
    tail = out.split("=" * 68, 1)[1]
    return [ln.split() for ln in tail.splitlines()
            if ln.startswith("  ") and ":" in ln and "src/" in ln]


@linux_only
def test_parallel_verdicts_match_serial(tmp_path):
    work, base, seen = _parallel_fixture(tmp_path)
    before = {p: p.read_bytes() for p in (work / "src").iterdir()}
    serial = subprocess.run(
        [sys.executable, "scripts/mutate_diff.py", "--base", base, "--shards", "1",
         "--log", str(work / "serial.log"), "--only", "src/f"],
        cwd=work, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        timeout=120, env=PARALLEL_ENV)
    parallel = subprocess.run(
        [sys.executable, "scripts/mutate_diff.py", "--base", base, "--shards", "1",
         "--workers", "3", "--log", str(work / "parallel.log"), "--only", "src/f"],
        cwd=work, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        timeout=120, env=PARALLEL_ENV)
    assert "3 workers" in parallel.stdout, parallel.stdout
    assert serial.returncode == parallel.returncode == 1, parallel.stdout
    assert _verdicts(serial.stdout) == _verdicts(parallel.stdout)
    assert [v[0] for v in _verdicts(parallel.stdout)].count("killed") == 3
    for p, want in before.items():
        assert p.read_bytes() == want, p
    assert not list(tmp_path.glob(".repo.mutate-w*")), "a worker copy was left behind"


@linux_only
def test_no_two_mutants_share_a_tree_and_the_original_holds_none(tmp_path):
    work, base, seen = _parallel_fixture(tmp_path)
    r = subprocess.run(
        [sys.executable, "scripts/mutate_diff.py", "--base", base, "--shards", "1",
         "--workers", "3", "--log", str(work / "mutate.log"), "--only", "src/f"],
        cwd=work, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        timeout=120, env=PARALLEL_ENV)
    assert r.returncode == 1, r.stdout
    runs = [ln.split() for ln in seen.read_text().splitlines()]
    # A detection repeats once before it counts, so a mutant can run twice.
    mutant_runs = sorted({tuple(ln) for ln in runs if len(ln) > 1})
    assert len(mutant_runs) == PARALLEL_FILES, runs
    trees = {ln[0] for ln in mutant_runs}
    assert str(work) not in trees, "a mutant ran in the tree the run started in"
    assert len(trees) == 3, trees
    for ln in mutant_runs:
        assert len(ln) == 2, f"{ln[0]} held {len(ln) - 1} mutants at once"
    # The baseline ran in the original, with nothing reverted.
    assert [str(work)] in runs


@linux_only
def test_a_stop_signal_mid_parallel_run_restores_every_tree(tmp_path):
    work, base, seen = _parallel_fixture(tmp_path, PARALLEL_SLOW_MAKEFILE)
    before = {p: p.read_bytes() for p in (work / "src").iterdir()}
    proc = subprocess.Popen(
        [sys.executable, "scripts/mutate_diff.py", "--base", base, "--shards", "1",
         "--workers", "2", "--log", str(work / "mutate.log"), "--only", "src/f"],
        cwd=work, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        start_new_session=True, env=PARALLEL_ENV)
    try:
        deadline = time.monotonic() + 60
        started = []
        while time.monotonic() < deadline and len(started) < 2:
            started = list(tmp_path.glob(".repo.mutate-w*/.mutant-build-child"))
            time.sleep(0.05)
        assert len(started) == 2, "both workers should be mid-build"
        children = [int(p.read_text().split()[0]) for p in started]
        os.kill(proc.pid, signal.SIGTERM)
        out, _ = proc.communicate(timeout=60)
    finally:
        if proc.poll() is None:
            proc.kill()
    assert proc.returncode == 128 + signal.SIGTERM, out
    assert "STOPPED by SIGTERM" in out
    for p, want in before.items():
        assert p.read_bytes() == want, p
    for tree in tmp_path.glob(".repo.mutate-w*"):
        for p, want in before.items():
            assert (tree / "src" / p.name).read_bytes() == want, tree / "src" / p.name
    for child in children:
        deadline = time.monotonic() + 5
        while _alive(child) and time.monotonic() < deadline:
            time.sleep(0.05)
        assert not _alive(child), "a worker's build outlived the run"


@linux_only
def test_a_worker_copy_points_its_build_files_at_itself(tmp_path):
    src = tmp_path / "tree"
    (src / "build" / "obj").mkdir(parents=True)
    (src / "build" / "obj-asan").mkdir()
    (src / ".git").mkdir()
    dep = src / "build" / "obj" / "a.d"
    dep.write_text(f"{src}/build/obj/a.o: {src}/src/a.cpp {src}-other/x.h\n")
    os.utime(dep, (1_000_000, 1_000_000))
    (src / "build" / "obj-asan" / "big.o").write_text("x")
    (src / "compile_commands.json").write_text(f'[{{"directory": "{src}"}}]')
    dst = tmp_path / ".tree.mutate-w1"
    env_before = os.environ.get("MUTATE_DIFF_PLAIN_COPY")
    os.environ["MUTATE_DIFF_PLAIN_COPY"] = "1"
    try:
        md._copy_tree(src, dst)
    finally:
        if env_before is None:
            os.environ.pop("MUTATE_DIFF_PLAIN_COPY")
    got = (dst / "build" / "obj" / "a.d").read_text()
    assert got == f"{dst}/build/obj/a.o: {dst}/src/a.cpp {src}-other/x.h\n"
    assert (dst / "build" / "obj" / "a.d").stat().st_mtime == 1_000_000, \
        "a rewritten dependency file must keep its mtime or make rebuilds everything"
    assert str(dst) in (dst / "compile_commands.json").read_text()
    assert not (dst / "build" / "obj-asan").exists()
    # A directory that is not a worker copy is never deleted to make room.
    other = tmp_path / ".tree.mutate-w2"
    other.mkdir()
    (other / "precious").write_text("x")
    with pytest.raises(RuntimeError, match="not a worker copy"):
        md._copy_tree(src, other)
    assert (other / "precious").exists()


# Per-file filters, the merge-time cap, generated files
def test_tests_for_parses_glob_and_filter():
    assert md.parse_tests_for(["src/ui/*=[ui]", " ui_xml/x.xml = [x],[y] "]) == [
        ("src/ui/*", "[ui]"), ("ui_xml/x.xml", "[x],[y]")]
    assert md.parse_tests_for(None) == []


@pytest.mark.parametrize("spec", ["src/*", "=[x]", "src/*=", "   =  "])
def test_tests_for_refuses_a_spec_without_both_halves(spec):
    with pytest.raises(ValueError):
        md.parse_tests_for([spec])


SOURCES = {
    "test_network_validation": '#include "utils/network_validation.h"\n',
    "test_moonraker_connect_failure": "ConnectFailureKind k = classify(network_validation(x));\n",
    "test_other": "network_validation_extra and networkvalidation\n",
}


def test_auto_filter_is_the_test_files_naming_the_stem_as_a_word():
    filt = md.auto_tests_filter("src/core/network_validation.cpp", SOURCES)
    assert filt == ("[#test_moonraker_connect_failure]~[.]~[slow],"
                    "[#test_network_validation]~[.]~[slow]")


def test_auto_filter_ignores_a_short_stem_and_a_stem_nothing_names():
    assert md.auto_tests_filter("src/a/io.cpp", {"test_io": "io io io"}) == ""
    assert md.auto_tests_filter("src/ui/unmentioned_thing.cpp", SOURCES) == ""


def test_auto_filter_gives_up_on_a_stem_too_many_files_name():
    many = {f"test_{i}": "widget_base here" for i in range(md.AUTO_TESTS_MAX_FILES + 1)}
    assert md.auto_tests_filter("src/ui/widget_base.cpp", many) == ""
    some = dict(list(many.items())[:md.AUTO_TESTS_MAX_FILES])
    assert md.auto_tests_filter("src/ui/widget_base.cpp", some) != ""


SPLIT_TU = (
    '#include "gizmo_bar_internal.h"\n'
    '#include "gizmo.h"\n'
    '#include "gizmo_bar_zap.h"\n'
    'void Gizmo::discover() {}\n'
)
SPLIT_SOURCES = {
    "test_gizmo": '#include "gizmo.h"\nTEST_CASE("x") { auto g = make_one(); g->connect(); }\n',
    "test_unrelated": '#include "bar.h"\ngizmo_bar_zap and gizmobar\n',
}


def test_auto_filter_selects_the_tests_of_the_header_a_split_tu_implements():
    # gizmo_bar.cpp implements gizmo.h: a test including gizmo.h reaches it, though
    # it never names gizmo_bar. gizmo_bar_internal.h is not a prefix of the stem.
    filt = md.auto_tests_filter("src/gizmo_bar.cpp", SPLIT_SOURCES, source_text=SPLIT_TU)
    assert filt == "[#test_gizmo]~[.]~[slow]"


def test_auto_filter_selects_tests_naming_the_class_a_tu_defines():
    tu = '#include "printer_print_state.h"\nvoid PrinterPrintState::reset() {}\n'
    sources = {"test_reach": "PrinterPrintState& s = get();\n",
               "test_file": '#include "printer_print_state.h"\n',
               "test_other": "PrinterState and PrinterPrintStateX\n"}
    filt = md.auto_tests_filter("src/printer/printer_print_state.cpp", sources, source_text=tu)
    assert filt == "[#test_file]~[.]~[slow],[#test_reach]~[.]~[slow]"
    # A class the TU defines nothing of is no evidence: only the stem counts.
    assert md.auto_tests_filter("src/printer/printer_print_state.cpp", sources,
                                source_text='#include "printer_print_state.h"\n') \
        == "[#test_file]~[.]~[slow]"


def test_auto_filter_lets_header_reached_tests_past_the_stem_cap():
    # A narrow filter that misses the header's tests reads as false survivors,
    # so the header's includers widen it up to AUTO_TESTS_MAX_REACHED files.
    sources = {f"test_{i}": '#include "gizmo.h"\n' for i in range(md.AUTO_TESTS_MAX_FILES)}
    sources["test_named"] = "gizmo_bar\n"
    filt = md.auto_tests_filter("src/gizmo_bar.cpp", sources, source_text=SPLIT_TU)
    assert filt.count("[#test_") == md.AUTO_TESTS_MAX_FILES + 1
    assert md.auto_tests_filter("src/gizmo_bar.cpp", sources, source_text="") \
        == "[#test_named]~[.]~[slow]"


def test_auto_filter_abstains_when_the_implemented_header_is_too_common():
    sources = {f"test_{i}": '#include "gizmo.h"\n' for i in range(md.AUTO_TESTS_MAX_REACHED)}
    sources["test_named"] = "gizmo_bar\n"
    assert md.auto_tests_filter("src/gizmo_bar.cpp", sources, source_text=SPLIT_TU) == ""
    # --auto-tests-max past the reached cap raises it too.
    assert md.auto_tests_filter("src/gizmo_bar.cpp", sources, source_text=SPLIT_TU,
                                max_files=md.AUTO_TESTS_MAX_REACHED + 1).count("[#test_") \
        == md.AUTO_TESTS_MAX_REACHED + 1


def test_auto_filter_still_gives_up_on_a_common_stem_whatever_its_header():
    sources = {f"test_{i}": "gizmo_bar\n" for i in range(md.AUTO_TESTS_MAX_FILES + 1)}
    assert md.auto_tests_filter("src/gizmo_bar.cpp", sources, source_text=SPLIT_TU) == ""


GIZMO_LOADER = (
    '#include "gizmo_loader.h"\n'
    'json GizmoLoader::load() { return read(find_readable("gizmo_db.json")); }\n'
)
DATA_SOURCES = {
    "test_loader_user": "auto rules = GizmoLoader::load();\n",
    "test_names_db": 'REQUIRE(path_of("gizmo_db") != "");\n',
    "test_unrelated": "GizmoLoaderX and gizmo_dbx\n",
}


def test_every_declared_data_consumer_still_reads_its_data():
    # A consumer that no longer loads the file would silently narrow its filter.
    rows = md.parse_data_consumers((REPO_ROOT / md.DATA_CONSUMERS_MAP).read_text())
    assert rows
    tracked = subprocess.run(["git", "ls-files", "assets"], cwd=REPO_ROOT, text=True,
                             stdout=subprocess.PIPE).stdout.split()
    for glob, source, evidence, names in rows:
        assert any(md.fnmatch(t, glob) for t in tracked), f"{glob} matches no tracked file"
        text = (REPO_ROOT / source).read_text()
        assert evidence in text, f"{source} no longer contains {evidence!r} for {glob}"
        assert md.classify(source, False) == ("mutate", "cxx"), source
        # A named reach is the source's own loader, or the data's own directory.
        for name in names:
            assert name in text or name in glob, f"{source} no longer has {name!r}"


PARSER_CPP = (
    '#include "ifs_parser.h"\n'
    'namespace ifs {\n'
    'SlotMap parse_slots(const json& j) {\n'
    '    SlotMap out;\n'
    '    return out;\n'
    '}\n'
    'class LaneReader {};\n'
    'struct SensorFrame {\n'
    '    std::optional<bool> motion_detected;\n'
    '    std::array<int, 4> port_counts{};\n'
    '};\n'
    '}\n'
)
BACKEND_PRE = 'void Backend::update(const json& j) {\n    for (auto& s : j["slots"]) {}\n}\n'


def _hunk(path, body, new_file=False):
    head = "--- /dev/null\n" if new_file else f"--- a/{path}\n"
    return {"file": path, "line": 1, "old_line": 1,
            "body": ["@@ -1,2 +1,2 @@\n", *body],
            "patch": f"diff --git a/{path} b/{path}\n{head}+++ b/{path}\n"}


EXTRACTION_MAKEFILE = """test-build:
\t@if grep -q parse_gizmo src/feature.cpp && ! grep -qs parse_gizmo src/gizmo_parser.cpp; \\
\t    then echo 'undefined reference to parse_gizmo'; exit 1; fi
\t@[ -e build/bin/helix-tests ] && printf '\\n# relinked\\n' >> build/bin/helix-tests || true
"""


def test_reach_names_are_the_stem_the_implemented_header_and_its_class():
    assert md.reach_names("src/gizmo_bar.cpp", SPLIT_TU) == ["gizmo_bar", "gizmo", "Gizmo"]
    assert md.reach_names("src/gizmo_bar.cpp", "") == ["gizmo_bar"]
    # A header's own includes are its dependencies, not what it implements.
    assert md.reach_names("include/gizmo_bar.h", SPLIT_TU) == ["gizmo_bar"]
    # The longest prefix header wins; an unrelated include is ignored.
    tu = '#include "gizmo.h"\n#include "gizmo_bar.h"\n#include "zap.h"\n'
    assert md.reach_names("src/gizmo_bar_baz.cpp", tu) == ["gizmo_bar_baz", "gizmo_bar"]


def test_filter_for_reads_the_split_tu_it_is_given():
    assert md.filter_for("src/gizmo_bar.cpp", [], True, SPLIT_SOURCES, "[all]",
                         source_text=SPLIT_TU) == ("[#test_gizmo]~[.]~[slow]",
                                                   "test files reaching it")
    assert md.filter_for("src/gizmo_bar.cpp", [], True, SPLIT_SOURCES, "[all]")[0] == "[all]"


def test_filter_for_prefers_explicit_then_auto_then_default():
    tests_for = [("src/core/*", "[explicit]")]
    assert md.filter_for("src/core/network_validation.cpp", tests_for, True, SOURCES,
                         "[all]")[0] == "[explicit]"
    assert md.filter_for("src/net/network_validation.cpp", tests_for, True, SOURCES,
                         "[all]")[0].startswith("[#test_")
    assert md.filter_for("src/net/network_validation.cpp", tests_for, False, SOURCES,
                         "[all]")[0] == "[all]"
    assert md.filter_for("src/ui/unmentioned_thing.cpp", [], True, SOURCES,
                         "[all]")[0] == "[all]"


def _pool(work, *args):
    return subprocess.run(
        [sys.executable, "scripts/mutate_diff.py", "--shards", "1", "--workers", "2", "--pool",
         "--log", str(work / "mutate.log"), *args],
        cwd=work, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        timeout=120, env=PARALLEL_ENV)


@linux_only
def test_a_pool_judges_each_hunk_by_its_own_filter_with_one_build_and_one_set_of_copies(tmp_path):
    work, base = _two_hunk_fixture(tmp_path, FAST_MAKEFILE)
    (work / ".mutant-expect-other").write_text("")
    r = _pool(work, "--base", base, "--tests-for", "src/feature.cpp=[feat]",
              "--tests-for", "src/other.cpp=[oth]", "--no-record")
    assert r.returncode == 0, r.stdout
    assert "=== group" not in r.stdout
    assert r.stdout.count("workers, each in a copy of the tree") == 1, r.stdout
    assert "catch2 green" in r.stdout and r.stdout.count("catch2 green") == 2, r.stdout
    assert [v[0] for v in _verdicts(r.stdout)] == ["killed", "killed"], r.stdout
    assert "VERDICT: CLEAN" in r.stdout


NARROW_GREEN_SUITE = """#!/usr/bin/env bash
case "$1" in *feat*) exit 0 ;; esac
grep -q NEW_BEHAVIOR src/feature.cpp || {
    echo "tests/unit/test_wide.cpp:3: FAILED:"
    echo "assertions: 1 | 1 failed"
    exit 1
}
exit 0
"""


@linux_only
def test_a_red_baseline_leaves_its_filter_unjudged_and_the_others_judged(tmp_path):
    work, base = _two_hunk_fixture(tmp_path, FAST_MAKEFILE)
    suite = work / "build" / "bin" / "helix-tests"
    suite.write_text(DETECTING_SUITE.replace(
        "#!/usr/bin/env bash\n",
        '#!/usr/bin/env bash\n[ "$1" != "[oth]" ] || '
        '{ echo "tests/unit/test_o.cpp:1: FAILED:"; exit 1; }\n', 1))
    r = _pool(work, "--base", base, "--tests-for", "src/feature.cpp=[feat]",
              "--tests-for", "src/other.cpp=[oth]", "--no-record")
    assert r.returncode == 3, r.stdout
    assert "baseline catch2 suite is RED" in r.stdout
    verdicts = {v[1]: v[0] for v in _verdicts(r.stdout)}
    assert any(k.startswith("src/feature.cpp") and v == "killed" for k, v in verdicts.items()), r.stdout
    assert any(k.startswith("src/other.cpp") and v == "INCONCLUSIVE" for k, v in verdicts.items()), r.stdout
    assert "whose suite exited without a verdict" in r.stdout


def test_auto_tests_max_widens_what_a_stem_may_be_named_by():
    sources = {f"test_{i}": "foo_stem" for i in range(20)}
    assert md.auto_tests_filter("src/foo_stem.cpp", sources) == ""
    assert md.auto_tests_filter("src/foo_stem.cpp", sources, max_files=20).count("[#test_") == 20


INSIDE_CHANGED = "int f(int n) {\n    if (n == 2) { return 1; }  // NEW_BEHAVIOR\n    return n;\n}\n"
# The revert removes a marker the build needs, so it can never build; the suite
# reds on the original condition being edited.
INSIDE_MAKEFILE = """test-build:
\t@grep -q NEW_BEHAVIOR src/feature.cpp
\t@printf '\\n# relinked\\n' >> build/bin/helix-tests
"""
INSIDE_SUITE = """#!/usr/bin/env bash
grep -q 'if (n == 2) {' src/feature.cpp || {
    echo "tests/unit/test_feature.cpp:11: FAILED:"
    echo "assertions: 1 | 1 failed"
    exit 1
}
exit 0
"""


def _inside_fixture(tmp_path, suite):
    work = _fixture(tmp_path, INSIDE_MAKEFILE)
    (work / "src" / "feature.cpp").write_text(INSIDE_CHANGED)
    (work / "build" / "bin" / "helix-tests").write_text(suite)
    return work


def test_an_inside_mutant_judges_a_hunk_whose_revert_does_not_build(tmp_path):
    work = _inside_fixture(tmp_path, INSIDE_SUITE)
    without = _mutate(work, "--base", "main", "--no-record")
    assert without.returncode == 3 and "inside mutants" not in without.stdout, without.stdout
    r = _mutate(work, "--base", "main", "--no-record", "--inside", "1")
    assert re.search(r"uncompilable\s+src/feature.cpp:\d+", r.stdout), r.stdout
    assert re.search(r"killed\s+src/feature.cpp:2  negate if", r.stdout), r.stdout
    # The revert's verdict stands: one edit is not the question a revert asks.
    assert r.returncode == 3, r.stdout
    assert "VERDICT: INCOMPLETE" in r.stdout
    assert (work / "src" / "feature.cpp").read_text() == INSIDE_CHANGED


def _flaky_suite(tmp_path):
    """Red the first time its baseline runs, then green unless a mutant is in."""
    return f"""#!/usr/bin/env bash
case "$*" in *--list-tests*) exit 0 ;; esac
if [ ! -e {tmp_path}/flaked ]; then
    touch {tmp_path}/flaked
    echo "tests/unit/test_budget.cpp:9: FAILED:"
    echo "assertions: 1 | 1 failed"
    exit 1
fi
grep -q NEW_BEHAVIOR src/feature.cpp || {{
    echo "tests/unit/test_feature.cpp:11: FAILED:"
    echo "assertions: 1 | 1 failed"
    exit 1
}}
exit 0
"""


def test_a_catch2_baseline_red_once_is_retried_and_its_flake_named(tmp_path):
    work = _fixture(tmp_path)
    (work / "build" / "bin" / "helix-tests").write_text(_flaky_suite(tmp_path))
    r = _mutate(work, "--base", "main", "--no-record")
    assert "red once and green on a re-run" in r.stdout, r.stdout
    assert "tests/unit/test_budget.cpp:9" in r.stdout
    assert re.search(r"killed\s+src/feature.cpp", r.stdout), r.stdout


def test_a_failure_that_does_not_repeat_kills_nothing(tmp_path):
    work = _fixture(tmp_path)
    # Green at baseline; the first run against a mutant fails an unrelated budget.
    (work / "build" / "bin" / "helix-tests").write_text(f"""#!/usr/bin/env bash
case "$*" in *--list-tests*) exit 0 ;; esac
if ! grep -q NEW_BEHAVIOR src/feature.cpp && [ ! -e {tmp_path}/flaked ]; then
    touch {tmp_path}/flaked
    echo "tests/unit/test_budget.cpp:9: FAILED:"
    echo "assertions: 1 | 1 failed"
    exit 1
fi
exit 0
""")
    r = _mutate(work, "--base", "main", "--no-record")
    assert "tests/unit/test_budget.cpp:9 failed once and not again" in r.stdout, r.stdout
    assert re.search(r"SURVIVED\s+src/feature.cpp", r.stdout), r.stdout
    assert r.returncode == 1, r.stdout


# The build records in the binary whether the source it built held the change, so
# the suite judges what the binary holds, whatever the source says now.
HOLDS_MAKEFILE = """test-build:
\t@[ ! -e .mutant-refuse-rebuild ] || ! grep -q NEW_BEHAVIOR src/feature.cpp
\t@grep -q NEW_BEHAVIOR src/feature.cpp && echo clean > build/bin/holds || echo mutant > build/bin/holds
\t@printf '\\n# relinked\\n' >> build/bin/helix-tests
"""
HOLDS_SUITE = """#!/usr/bin/env bash
case "$*" in *--list-tests*) exit 0 ;; esac
[ "$(cat build/bin/holds 2>/dev/null)" != mutant ] || {
    echo "tests/unit/test_feature.cpp:11: FAILED:"
    echo "assertions: 1 | 1 failed"
    exit 1
}
exit 0
"""


def _compiled_then_data_fixture(tmp_path):
    work = _fixture(tmp_path, HOLDS_MAKEFILE)
    (work / "src" / "feature.cpp").write_text(ORIGINAL)
    (work / "ui_xml").mkdir()
    (work / "ui_xml" / "panel.xml").write_text("<view>old</view>\n")
    _git(work, "add", "ui_xml", "src")
    _git(work, "commit", "-qm", "panel")
    base = _git(work, "rev-parse", "HEAD").strip()
    (work / "src" / "feature.cpp").write_text(CHANGED)
    (work / "ui_xml" / "panel.xml").write_text("<view>new</view>\n")
    (work / "build" / "bin" / "helix-tests").write_text(HOLDS_SUITE)
    return work, base


def _suites_on(tmp_path, script):
    binary = tmp_path / "build" / "bin" / "helix-tests"
    binary.parent.mkdir(parents=True, exist_ok=True)
    binary.write_text(script)
    binary.chmod(0o755)
    args = type("A", (), {"jobs": 1, "shards": 1, "timeout": 0, "tests": "[x]", "log": "x",
                          "shell_tests": "", "python_tests": ""})()
    import io
    suites = md.Suites(tmp_path, args, io.StringIO())
    suites.catch2.limits = {0: 60}
    return suites


def _counted_script(tmp_path, *runs):
    """A suite whose Nth run is the Nth of `runs`: a site that fails, or '' for green."""
    cases = "\n".join(
        f'{i}) ' + (f'echo "{site}: FAILED:"; echo "assertions: 1 | 1 failed"; exit 1'
                    if site else 'exit 0') + ' ;;'
        for i, site in enumerate(runs, 1))
    return f"""#!/usr/bin/env bash
n=$(( $(cat {tmp_path}/n 2>/dev/null || echo 0) + 1 )); echo $n > {tmp_path}/n
case $n in
{cases}
*) exit 0 ;;
esac
"""


def test_each_file_runs_against_its_own_filter_as_its_own_group(tmp_path):
    work, base = _two_hunk_fixture(tmp_path, FAST_MAKEFILE)
    (work / ".mutant-expect-other").write_text("")
    suite = work / "build" / "bin" / "helix-tests"
    suite.write_text(DETECTING_SUITE.replace(
        "#!/usr/bin/env bash\n", '#!/usr/bin/env bash\necho "$1" >> .filters\n', 1))
    r = _mutate(work, "--base", base, "--tests-for", "src/feature.cpp=[feat]",
                "--tests-for", "src/other.cpp=[oth]")
    assert r.returncode == 0, r.stdout
    assert "group 1/2: [feat]" in r.stdout
    assert "group 2/2: [oth]" in r.stdout
    assert "VERDICT: CLEAN - every group" in r.stdout
    filters = set((work / ".filters").read_text().split())
    assert filters == {"[feat]", "[oth]"}, filters


def test_a_surviving_group_makes_the_whole_run_fail(tmp_path):
    work, base = _two_hunk_fixture(tmp_path, FAST_MAKEFILE)
    # No .mutant-expect-other: nothing detects other.cpp's mutant.
    r = _mutate(work, "--base", base, "--tests-for", "src/feature.cpp=[feat]",
                "--tests-for", "src/other.cpp=[oth]")
    assert r.returncode == 1, r.stdout
    assert "exit 1  [oth]" in r.stdout
    assert "exit 0  [feat]" in r.stdout
    verdict = r.stdout[r.stdout.rindex("VERDICT:"):]
    assert verdict.startswith("VERDICT: SURVIVED - 1 hunk(s)"), verdict
    assert "src/other.cpp:1" in verdict


# The mutant's build SIGKILLs the group child that started it (make's parent),
# so the child never runs its own restore.
KILL_CHILD_MAKEFILE = """test-build:
\t@if ! grep -q NEW_BEHAVIOR src/feature.cpp; then kill -9 $$(ps -o ppid= -p $$PPID); fi
\t@[ -e build/bin/helix-tests ] && printf '\\n# relinked\\n' >> build/bin/helix-tests || true
"""


def test_a_group_child_killed_mid_mutant_has_its_file_put_back(tmp_path):
    work, base = _two_hunk_fixture(tmp_path, KILL_CHILD_MAKEFILE)
    (work / ".mutant-expect-other").write_text("")
    before = (work / "src" / "feature.cpp").read_bytes()
    r = _mutate(work, "--base", base, "--tests-for", "src/feature.cpp=[feat]",
                "--tests-for", "src/other.cpp=[oth]")
    assert (work / "src" / "feature.cpp").read_bytes() == before, r.stdout
    assert "RESTORED      src/feature.cpp" in r.stdout
    assert r.returncode == 137, r.stdout


SHELL_SOURCES = {
    "tests/shell/test_phase2.bats": 'run scripts/qc/phase2.sh\n',
    "tests/shell/test_jobs.bats": "myjobs.sh and jobs.shx\n",
    "tests/shell/test_mutate.bats": "python3 scripts/mutate_diff.py --list-only\n",
}
PY_SOURCES = {"tests/python/test_mutate_diff.py": "import mutate_diff as md\n"}


needs_bats = pytest.mark.skipif(shutil.which("bats") is None, reason="needs bats")


def _script_with_bats(tmp_path, body):
    work = _fixture(tmp_path)
    (work / "tests" / "shell").mkdir(parents=True)
    (work / "scripts" / "tool.sh").write_text("#!/bin/sh\necho old\n")
    (work / "tests" / "shell" / "test_tool.bats").write_text(body)
    _git(work, "add", ".")
    _git(work, "commit", "-qm", "tool")
    base = _git(work, "rev-parse", "HEAD").strip()
    (work / "scripts" / "tool.sh").write_text("#!/bin/sh\necho NEW\n")
    return work, base


ENV_RED = '@test "needs the environment" {\n  false\n}\n'


@needs_bats
def test_a_case_red_at_baseline_is_set_aside_and_the_rest_still_judge(tmp_path):
    work, base = _script_with_bats(tmp_path, ENV_RED + (
        '@test "tool is new" {\n'
        '  grep -q NEW "$BATS_TEST_DIRNAME/../../scripts/tool.sh"\n'
        '}\n'))
    r = _mutate(work, "--base", base, "--only", "scripts/tool.sh", "--no-auto-tests",
                "--shell-tests", "tests/shell/test_tool.bats", "--python-tests", "")
    assert r.returncode == 0, r.stdout
    assert "1 case(s) red at baseline here, set aside" in r.stdout
    assert "needs the environment" in r.stdout
    assert "VERDICT: CLEAN" in r.stdout


@needs_bats
def test_a_mutant_only_a_baseline_red_case_notices_survives(tmp_path):
    work, base = _script_with_bats(tmp_path, ENV_RED + '@test "unrelated" {\n  true\n}\n')
    r = _mutate(work, "--base", base, "--only", "scripts/tool.sh", "--no-auto-tests",
                "--shell-tests", "tests/shell/test_tool.bats", "--python-tests", "")
    assert r.returncode == 1, r.stdout
    assert "SURVIVED" in r.stdout


ALL_SKIPPED = ("a case that skips on its data\n"
               "tests/unit/test_a.cpp:9: SKIPPED:\nexplicitly with messages:\n  no art for this size\n"
               "=" * 79 + "\n"
               "test cases:  1 |  0 passed | 1 skipped\n"
               "assertions:   0 |   0 passed\n")


def test_a_catch2_run_whose_every_case_skipped_is_green():
    # Catch2 exits 4 when every case a shard ran was skipped: it finished and
    # reported, named no failure, and says what the same case says inside an
    # unsharded run that passed.
    assert md.suite_outcome('catch2', 4, ALL_SKIPPED, 'catch2 shard 29') == (md.GREEN, '')


def test_exit_4_without_catch2s_summary_judged_nothing():
    state, why = md.suite_outcome('catch2', 4, 'Killed\n', 'catch2 shard 29')
    assert state == md.INCONCLUSIVE
    assert 'exited 4' in why


def test_a_catch2_run_that_ran_no_case_judged_nothing():
    output = "No test cases matched '[#test_x]~[.]~[slow]'\n"
    assert md.suite_outcome('catch2', 2, output, 'catch2 shard 3')[0] == md.INCONCLUSIVE


# A group child reports only its own files
def _group_fixture(tmp_path):
    work = _fixture(tmp_path)
    (work / "include").mkdir()
    (work / "include" / "feature.h").write_text(HEADER)
    (work / "notes").mkdir()
    (work / "notes" / "plan.txt").write_text("old\n")
    _git(work, "add", "include/feature.h", "notes/plan.txt")
    _git(work, "commit", "-qm", "header")
    _git(work, "branch", "-f", "main")
    (work / "include" / "feature.h").write_text(DECLARATION_ONLY["member function"])
    (work / "notes" / "plan.txt").write_text("new\n")
    return work


def _symlinked_submodule_repo(tmp_path):
    """A repo whose lib/sub is a gitlink moved between base and HEAD, with a
    symlink in the working tree where the submodule's checkout would be: the
    throwaway checkout .githooks/pre-push sweeps a pushed commit in."""
    work = tmp_path / "repo"
    (work / "src").mkdir(parents=True)
    (work / "src" / "feature.cpp").write_text(ORIGINAL)
    _git(work, "init", "-q", "-b", "main")
    _git(work, "config", "user.email", "t@t")
    _git(work, "config", "user.name", "t")
    _git(work, "add", ".")
    _git(work, "update-index", "--add", "--cacheinfo", "160000," + "a" * 40 + ",lib/sub")
    _git(work, "commit", "-qm", "base")
    base = _git(work, "rev-parse", "HEAD").strip()
    (work / "src" / "feature.cpp").write_text(CHANGED)
    _git(work, "add", "src/feature.cpp")
    _git(work, "update-index", "--cacheinfo", "160000," + "b" * 40 + ",lib/sub")
    _git(work, "commit", "-qm", "feature")
    (tmp_path / "elsewhere").mkdir()
    (work / "lib").mkdir(exist_ok=True)
    os.symlink(tmp_path / "elsewhere", work / "lib" / "sub")
    return work, base


def test_a_symlinked_submodule_checkout_still_diffs(tmp_path):
    work, base = _symlinked_submodule_repo(tmp_path)
    files = dict(md.changed_files(str(work), base))
    assert files == {"src/feature.cpp": False, "lib/sub": True}
    hunks = md.collect_hunks(str(work), base)
    assert {h["file"] for h in hunks} == {"src/feature.cpp"}


# Green under any filter that leaves [slow] out, so the mutant reads as a
# survivor there; under a filter that requires [slow] it fails without the
# marker, in either file. Its listing answers {listing} cases for the slow
# filter, 2 otherwise.
SLOW_BLIND_SUITE = """#!/usr/bin/env bash
is_slow=0
case "$1" in *"[slow]"*) is_slow=1 ;; esac
case "$1" in *"~[slow]"*) is_slow=0 ;; esac
case " $* " in
    *" --list-tests "*)
        n=2
        [ "$is_slow" = 1 ] && n={listing}
        echo "$n matching test cases"
        exit 0 ;;
esac
[ "$is_slow" = 1 ] || exit 0
fail() {
    echo "tests/unit/test_feature.cpp:40: FAILED:"
    echo "assertions: 1 | 1 failed"
    exit 1
}
grep -q NEW_BEHAVIOR src/feature.cpp || fail
[ ! -e src/other.cpp ] || grep -q NEW_TOO src/other.cpp || fail
exit 0
"""


def _slow_blind_fixture(tmp_path, listing="2"):
    work = _fixture(tmp_path)
    suite = work / "build" / "bin" / "helix-tests"
    suite.write_text(SLOW_BLIND_SUITE.replace("{listing}", listing))
    return work


def test_a_mutant_only_slow_cases_detect_reads_killed(tmp_path):
    work = _slow_blind_fixture(tmp_path)
    r = _mutate(work, "--no-record")
    assert r.returncode == 0, r.stdout
    assert re.search(r"killed\s+src/feature\.cpp:1", r.stdout), r.stdout
    assert "[only [slow] cases detected it]" in r.stdout
    assert "SURVIVED" not in r.stdout


# A run is sized to its change and its measured build

RUN_COST_RECORD = Path("build/mutate-run-cost.json")
DEFAULT_KEY = ("~[.]~[slow]", "", "")


def _entry(secs, at=1000.0, workers=2):
    return {"secs": secs, "at": at, "workers": workers}


def _record(setup=None, kinds=None):
    return {"setup": setup, "kinds": kinds or {}}


def _seed_run_cost(work, setup=None, kinds=None):
    (work / RUN_COST_RECORD).write_text(json.dumps({
        "setup": setup, "kinds": kinds or {}}))


def _kept(work):
    return json.loads((work / RUN_COST_RECORD).read_text())


def test_a_run_whose_projection_passes_the_ceiling_is_refused_before_it_builds(tmp_path):
    work = _fixture(tmp_path)
    _seed_run_cost(work, _entry(600), {"catch2-whole": _entry(7200)})   # 130m
    r = _mutate(work, "--base", "main", "--no-record")
    assert r.returncode == 2, r.stdout
    assert "projection: ~130m (setup ~10m + 1 catch2-whole x 7200s, over 1 workers; measured" in r.stdout
    assert "--ignore-projection" in r.stdout and "--only" in r.stdout
    assert "baseline: build" not in r.stdout


