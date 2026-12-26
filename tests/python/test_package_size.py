# SPDX-License-Identifier: GPL-3.0-or-later
"""scripts/package_size.py: what a landing's growth, a ceiling and a raised row do."""
import os
import shutil
import subprocess
import sys
import zipfile
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "scripts"))

import package_size as ps  # noqa: E402

LIMITS = ("growth/warn_kb\t10\ngrowth/fail_kb\t100\nceiling/margin_kb\t50\nceiling/loose_kb\t5000\n"
          "files/pi\t{pi}\nfiles/cc1\t1000\npackage/mips\t100\npackage/pi\t2000\n")


def package(path, kb, name="new"):
    path.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(path, "w") as z:
        z.writestr(f"assets/images/units/{name}.png", os.urandom(kb * 1024))


@pytest.fixture
def repo(tmp_path, monkeypatch):
    """A repo whose first commit is main with kept numbers: 200 KB in each of two packages."""
    monkeypatch.delenv("GITHUB_ACTIONS", raising=False)
    for name in ("AUTHOR", "COMMITTER"):
        monkeypatch.setenv(f"GIT_{name}_NAME", "t")
        monkeypatch.setenv(f"GIT_{name}_EMAIL", "t@t")
    monkeypatch.setattr(ps.gg, "ROOT", tmp_path)
    for name, value in (("ROOT", tmp_path), ("STAGED", tmp_path / "staged"),
                        ("generate_images", lambda: None), ("make", lambda *a: None)):
        monkeypatch.setattr(ps, name, value)

    def commit(message, pi_limit=1000):
        (tmp_path / "scripts").mkdir(exist_ok=True)
        (tmp_path / ps.LIMITS).write_text(LIMITS.format(pi=pi_limit))
        subprocess.run(["git", "add", ps.LIMITS], cwd=tmp_path, check=True)
        subprocess.run(["git", "commit", "-q", "--allow-empty", "-m", message], cwd=tmp_path, check=True)

    subprocess.run(["git", "init", "-q"], cwd=tmp_path, check=True)
    commit("main")
    subprocess.run(["git", "update-ref", "refs/remotes/origin/main", "HEAD"], cwd=tmp_path, check=True)
    ps.gg.write_note(ps.NOTES, "HEAD", {"files/pi": 200 * 1024, "files/cc1": 200 * 1024})
    return commit


def judged(monkeypatch, *argv):
    monkeypatch.setattr(sys, "argv", ["package_size.py", *map(str, argv)])
    return ps.main()


@pytest.mark.parametrize("kb, message, pi_limit, rc, said", [
    (205, "x", 1000, 0, "within the limits"),
    (250, "x", 1000, 0, "is worth a look"),
    (400, "x\n\nSize: +900 KB, ESP32", 1000, 1, "assets/images/units/new.png  (in the part that grew; pi)"),
    (400, "x\n\nPackage-size: +150 KB, a new unit\nPackage-size: +0.1 MB, b", 1000, 0, "+150 KB, a new unit; +0.1 MB"),
    (400, "x\n\nPackage-size: +150 KB, a new unit", 1000, 1, "Package-size: +56 KB, <why"),
    (1100, "x\n\nPackage-size: +2 MB, a new unit", 1000, 1, "files/pi: 1.07 MB, at most 0.98 MB"),
    (205, "x\n\nPackage-size: +2 MB, a new unit", 1100, 1, "raises files/pi from 1000 to 1100 without"),
    (205, "x\n\nPackage-size-ceiling: approved by Preston, art", 1100, 0, "raises files/pi from 1000 to 1100: approved"),
], ids=["quiet", "warn", "fail", "reason", "too little", "ceiling", "raised", "approved"])
def test_a_landing(repo, monkeypatch, tmp_path, capsys, kb, message, pi_limit, rc, said):
    repo(message, pi_limit)
    # Numbers the branch kept itself are no baseline for it.
    ps.gg.write_note(ps.NOTES, "HEAD", {"files/pi": kb * 1024, "files/cc1": 200 * 1024})
    package(ps.STAGED / "pi/helixscreen-pi.zip", kb)  # one platform alone grows
    package(ps.STAGED / "cc1/helixscreen-cc1.zip", 200, "old")
    assert judged(monkeypatch, "files") == rc
    assert said in capsys.readouterr().out


def test_on_github_only_a_declared_first_run_passes_without_a_baseline(repo, monkeypatch, tmp_path):
    git = tmp_path / "bin/git"  # answers the fetch, passes the rest on
    git.parent.mkdir()
    git.write_text(f'#!/bin/sh\n[ "$1" != fetch ] || {{ echo "$FETCH_SAYS" >&2; exit 128; }}\n'
                   f'exec {shutil.which("git")} "$@"\n')
    git.chmod(0o755)
    monkeypatch.setenv("PATH", f"{git.parent}:{os.environ['PATH']}")
    monkeypatch.setenv("GITHUB_ACTIONS", "true")
    subprocess.run(["git", "update-ref", "-d", ps.NOTES], cwd=tmp_path, check=True)
    package(ps.STAGED / "pi/helixscreen-pi.zip", 900)
    package(ps.STAGED / "cc1/helixscreen-cc1.zip", 200)
    monkeypatch.setenv("FETCH_SAYS", "fatal: unable to access origin")
    assert judged(monkeypatch, "files", "--first-run") == 2
    monkeypatch.setenv("FETCH_SAYS", "fatal: couldn't find remote ref")
    assert judged(monkeypatch, "files") == 2
    assert judged(monkeypatch, "files", "--first-run") == 0


def test_a_platform_without_a_package_is_an_error(repo, monkeypatch, capsys):
    package(ps.STAGED / "pi/helixscreen-pi.zip", 200)
    assert judged(monkeypatch, "files") == 2
    assert "files/cc1 (" in capsys.readouterr().err


def test_lower_brings_each_row_down_to_its_size_and_raises_none(repo, monkeypatch, tmp_path):
    monkeypatch.delenv("ANDROID_HOME", raising=False)
    monkeypatch.delenv("ANDROID_SDK_ROOT", raising=False)
    package(ps.STAGED / "pi/helixscreen-pi.zip", 200)
    package(ps.STAGED / "cc1/helixscreen-cc1.zip", 990)  # its margin would pass the row
    package(tmp_path / "rel/helixscreen-k1.zip", 40)
    assert judged(monkeypatch, "lower", tmp_path / "rel") == 0
    now = ps.gg.limits(ps.LIMITS)
    assert (now["files/pi"], now["files/cc1"], now["package/mips"]) == (251, 1000, 91)
    assert now["package/pi"] == 2000 - (1000 - 251)  # no finished Pi package: what its files lost


def test_a_release_over_a_ceiling_or_without_one_fails(repo, monkeypatch, tmp_path, capsys):
    package(tmp_path / "rel/helixscreen-k1.zip", 90)  # judged as the mips package it carries
    assert judged(monkeypatch, "release", tmp_path / "rel") == 0
    package(tmp_path / "rel/helixscreen-k1.zip", 110)
    assert judged(monkeypatch, "release", tmp_path / "rel") == 1
    package(tmp_path / "rel/helixscreen-k1.zip", 90)
    package(tmp_path / "rel/helixscreen-newboard.zip", 1)
    assert judged(monkeypatch, "release", tmp_path / "rel") == 2
    assert "no 'package/newboard' row" in capsys.readouterr().err
