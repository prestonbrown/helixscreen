# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for scripts/mutate_diff.py: the declaration-only skip, the stop
signals, the --max-minutes cap and the proven-commit record.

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

# Parallel workers copy the tree with GNU cp --reflink, which macOS lacks.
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


# A run here shares no job budget with whoever started pytest: not the host's jobpool shim, and not
# the jobserver of a make above it, whose slots a busy host may never free.
ENV = {**{k: v for k, v in os.environ.items() if k not in ("MAKEFLAGS", "MFLAGS", "MAKELEVEL")},
       "JOBPOOL": "0"}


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


_NAMED = {
    "test_network_validation": '#include "utils/network_validation.h"\n',
    "test_moonraker_connect_failure": "ConnectFailureKind k = classify(network_validation(x));\n",
    "test_other": "network_validation_extra and networkvalidation\n",
}
_SPLIT_TU = ('#include "gizmo_bar_internal.h"\n#include "gizmo.h"\n#include "gizmo_bar_zap.h"\n'
             "void Gizmo::discover() {}\n")
_SPLIT = {
    "test_gizmo": '#include "gizmo.h"\nTEST_CASE("x") { auto g = make_one(); g->connect(); }\n',
    "test_unrelated": '#include "bar.h"\ngizmo_bar_zap and gizmobar\n',
}
_STATE = {"test_reach": "PrinterPrintState& s = get();\n",
          "test_file": '#include "printer_print_state.h"\n',
          "test_other": "PrinterState and PrinterPrintStateX\n"}
_STATE_INCLUDE = '#include "printer_print_state.h"\n'


def _many(n, text, named=None):
    sources = {f"test_{i}": text for i in range(n)}
    if named:
        sources["test_named"] = named
    return sources


def _files(*names):
    return ",".join(f"[#{n}]~[.]~[slow]" for n in sorted(names))


_INCLUDERS = [f"test_{i}" for i in range(md.AUTO_TESTS_MAX_FILES)]
_GIZMO_H = '#include "gizmo.h"\n'


@pytest.mark.parametrize("path, sources, extra, chosen", [
    # Test files naming the stem as a whole word.
    ("src/core/network_validation.cpp", _NAMED, {},
     _files("test_moonraker_connect_failure", "test_network_validation")),
    # A short stem, a stem nothing names, a stem too many files name.
    ("src/a/io.cpp", {"test_io": "io io io"}, {}, "[all]"),
    ("src/ui/unmentioned_thing.cpp", _NAMED, {}, "[all]"),
    ("src/ui/widget_base.cpp", _many(md.AUTO_TESTS_MAX_FILES, "widget_base"), {},
     _files(*_INCLUDERS)),
    ("src/ui/widget_base.cpp", _many(md.AUTO_TESTS_MAX_FILES + 1, "widget_base"), {}, "[all]"),
    ("src/foo_stem.cpp", _many(20, "foo_stem"), {}, "[all]"),
    ("src/foo_stem.cpp", _many(20, "foo_stem"), {"max_files": 20},
     _files(*[f"test_{i}" for i in range(20)])),
    # A split TU is reached through the header it implements (the longest prefix
    # of its stem), but only when its text is given; a header's includes are not.
    ("src/gizmo_bar.cpp", _SPLIT, {"source_text": _SPLIT_TU}, _files("test_gizmo")),
    ("src/gizmo_bar.cpp", _SPLIT, {}, "[all]"),
    ("include/gizmo_bar.h", _SPLIT, {"source_text": _SPLIT_TU}, "[all]"),
    ("src/gizmo_bar_baz.cpp", {"test_bar": '#include "gizmo_bar.h"\n', "test_base": _GIZMO_H},
     {"source_text": _GIZMO_H + '#include "gizmo_bar.h"\n'}, _files("test_bar")),
    # The class counts only when the TU defines a member of it.
    ("src/printer/printer_print_state.cpp", _STATE,
     {"source_text": _STATE_INCLUDE + "void PrinterPrintState::reset() {}\n"},
     _files("test_file", "test_reach")),
    ("src/printer/printer_print_state.cpp", _STATE, {"source_text": _STATE_INCLUDE},
     _files("test_file")),
    # Header-reached tests may pass the stem cap, up to the reached cap.
    ("src/gizmo_bar.cpp", _many(md.AUTO_TESTS_MAX_FILES, _GIZMO_H, "gizmo_bar\n"),
     {"source_text": _SPLIT_TU}, _files("test_named", *_INCLUDERS)),
    ("src/gizmo_bar.cpp", _many(md.AUTO_TESTS_MAX_REACHED, _GIZMO_H, "gizmo_bar\n"),
     {"source_text": _SPLIT_TU}, "[all]"),
    ("src/gizmo_bar.cpp", _many(md.AUTO_TESTS_MAX_REACHED, _GIZMO_H, "gizmo_bar\n"),
     {"source_text": _SPLIT_TU, "max_files": md.AUTO_TESTS_MAX_REACHED + 1},
     _files("test_named", *[f"test_{i}" for i in range(md.AUTO_TESTS_MAX_REACHED)])),
    # A common stem gives up whatever its header reaches.
    ("src/gizmo_bar.cpp", _many(md.AUTO_TESTS_MAX_FILES + 1, "gizmo_bar\n"),
     {"source_text": _SPLIT_TU}, "[all]"),
    # --tests-for wins over the automatic filter; --auto-tests off leaves --tests.
    ("src/core/network_validation.cpp", _NAMED, {"tests_for": ["src/core/*=[explicit]"]},
     "[explicit]"),
    ("src/net/network_validation.cpp", _NAMED, {"tests_for": [" src/core/* = [x],[y] "]},
     _files("test_moonraker_connect_failure", "test_network_validation")),
    ("src/core/x.cpp", _NAMED, {"tests_for": [" src/core/* = [x],[y] "]}, "[x],[y]"),
    ("src/net/network_validation.cpp", _NAMED, {"auto": False}, "[all]"),
])
def test_the_filter_chosen_for_a_source_file(path, sources, extra, chosen):
    extra = dict(extra)
    tests_for = md.parse_tests_for(extra.pop("tests_for", None))
    filt, _why = md.filter_for(path, tests_for, extra.pop("auto", True), sources, "[all]", **extra)
    assert filt == chosen


@pytest.mark.parametrize("spec", ["src/*", "=[x]", "src/*=", "   =  "])
def test_tests_for_refuses_a_spec_without_both_halves(spec):
    with pytest.raises(ValueError):
        md.parse_tests_for([spec])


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


def _entry(secs, at=1000.0, workers=2):
    return {"secs": secs, "at": at, "workers": workers}


def _seed_run_cost(work, setup=None, kinds=None):
    (work / RUN_COST_RECORD).write_text(json.dumps({
        "setup": setup, "kinds": kinds or {}}))


def test_a_run_whose_projection_passes_the_ceiling_is_refused_before_it_builds(tmp_path):
    work = _fixture(tmp_path)
    _seed_run_cost(work, _entry(600), {"catch2-whole": _entry(7200)})   # 130m
    r = _mutate(work, "--base", "main", "--no-record")
    assert r.returncode == 2, r.stdout
    assert "projection: ~130m (setup ~10m + 1 catch2-whole x 7200s, over 1 workers; measured" in r.stdout
    assert "--ignore-projection" in r.stdout and "--only" in r.stdout
    assert "baseline: build" not in r.stdout
