# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for scripts/staged_content.py - the git-index content reader shared
by every `--staged-only` lint gate.

Runs `git` against real throwaway repos under `tmp_path` rather than
mocking subprocess calls: the properties under test (a pipe deadlock, path
C-quoting, rename detection) are all behaviors of the real `git` binary that
a mock would have to reimplement to be worth anything.
"""

import json
import subprocess
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
SCRIPTS_DIR = REPO_ROOT / "scripts"
sys.path.insert(0, str(SCRIPTS_DIR))

import staged_content  # noqa: E402


def _init_repo(root: Path) -> None:
    subprocess.run(["git", "init", "-q"], cwd=root, check=True)
    subprocess.run(["git", "config", "user.email", "test@example.com"], cwd=root, check=True)
    subprocess.run(["git", "config", "user.name", "Test"], cwd=root, check=True)


def _write(root: Path, rel: str, content: str) -> None:
    p = root / rel
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_text(content, encoding="utf-8")


def _commit(root: Path, message: str = "commit") -> None:
    subprocess.run(["git", "add", "-A"], cwd=root, check=True)
    subprocess.run(["git", "commit", "-q", "-m", message], cwd=root, check=True)


def _stage(root: Path) -> None:
    subprocess.run(["git", "add", "-A"], cwd=root, check=True)


# A driver run as a SEPARATE process so a real deadlock kills the subprocess
# under `subprocess.run`'s timeout instead of hanging the test runner itself.
_DRIVER = """
import json, sys
sys.path.insert(0, sys.argv[2])
import staged_content
root = sys.argv[1]
paths = staged_content.staged_paths(root=root)
blobs = dict(staged_content.read_index_blobs(paths, root=root))
print(json.dumps({
    "path_count": len(paths),
    "blob_count": len(blobs),
    "first": [paths[0], blobs.get(paths[0])] if paths else None,
    "last": [paths[-1], blobs.get(paths[-1])] if paths else None,
}))
"""


def test_read_index_blobs_completes_on_a_2000_file_staged_set(tmp_path):
    """Regression test for a pipe deadlock: writing every `:path` request to
    `git cat-file --batch`'s stdin before reading any response blocks once
    the request text crosses the OS pipe buffer (a few dozen KB) - git
    blocks on a full stdout while this process blocks on a full stdin, and
    neither side is reading the other free, forever. 2000 files under long
    nested paths (the shape of a trunk-swap merge or a mass rename/regen)
    crosses that buffer well before the file count alone would suggest a
    problem, so this asserts completion under a generous timeout with the
    right content at both ends of the set, not just "eventually returns".
    """
    _init_repo(tmp_path)
    count = 2000
    rels = []
    for i in range(count):
        rel = f"src/ui/panels/group_{i % 40:03d}/sub_{i % 7:02d}/ui_panel_widget_{i:05d}.cpp"
        _write(tmp_path, rel, f"void f{i}() {{ return {i}; }}\n")
        rels.append(rel)
    _stage(tmp_path)

    proc = subprocess.run(
        [sys.executable, "-c", _DRIVER, str(tmp_path), str(SCRIPTS_DIR)],
        capture_output=True, text=True, timeout=30,
    )
    assert proc.returncode == 0, f"stdout={proc.stdout!r} stderr={proc.stderr!r}"
    result = json.loads(proc.stdout)
    assert result["path_count"] == count
    assert result["blob_count"] == count
    # Order is whatever git's own index traversal produces, not asserted here;
    # what matters is that BOTH ends of a 2000-entry batch read back the exact
    # content their own name encodes, proving nothing desynced along the way.
    for rel, content in (result["first"], result["last"]):
        assert rel in rels
        i = int(rel.rsplit("_", 1)[1].split(".")[0])
        assert content == f"void f{i}() {{ return {i}; }}\n"


def test_every_staged_file_reads_back_its_own_index_content(tmp_path):
    # git quotes a non-ASCII or quoted name without -z, and reads a newline in a
    # name as a second batch request.
    odd = ["café.txt", 'a "quoted" name.txt', "a spaced name.txt", "dir/line1\nline2.txt"]
    _init_repo(tmp_path)
    _write(tmp_path, "src/old.txt", "".join(f"line{i}\n" for i in range(10)))
    _write(tmp_path, "src/sub/deep.txt", "deep\n")
    _write(tmp_path, "zzz.txt", "committed\n")
    _commit(tmp_path)
    subprocess.run(["git", "mv", "src/old.txt", "src/new.txt"], cwd=tmp_path, check=True)
    staged = {rel: f"staged {i}\n" for i, rel in enumerate([*odd, "zzz.txt"])}
    staged["src/new.txt"] = "".join(f"line{i}\n" for i in range(9)) + "EXTRA\n"
    for rel, text in staged.items():
        _write(tmp_path, rel, text)
    _stage(tmp_path)
    _write(tmp_path, "zzz.txt", "unstaged\n")
    _write(tmp_path, "untracked.txt", "wip\n")

    paths = staged_content.staged_paths(root=tmp_path)
    assert sorted(paths) == sorted(staged)  # a rename is listed by its new name
    assert dict(staged_content.read_index_blobs(paths, root=tmp_path)) == staged

    # A missing name and a tree are skipped without losing the entry after them.
    items = [("gone", ":no such file here"), ("sub", "HEAD:src"), ("z", "HEAD:zzz.txt")]
    assert dict(staged_content.catfile_batch(items, root=tmp_path)) == {"z": "committed\n"}

    tree = dict(staged_content.tree_files(None, (".",), tmp_path))
    assert tree["zzz.txt"] == "staged 4\n" and tree["src/new.txt"] == staged["src/new.txt"]
    assert dict(staged_content.tree_files("HEAD", ("src",), tmp_path, recursive=False)) == {
        "src/old.txt": "".join(f"line{i}\n" for i in range(10))}
