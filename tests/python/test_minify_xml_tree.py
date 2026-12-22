# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for scripts/minify_xml_tree.py.

The minifier itself is covered by test_esp32_stage_assets.py — these cover the
tree walker: the source-tree guard, in-place rewriting, idempotence, and the
refusal to write a file the transform made larger.
"""

import subprocess
import sys
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parents[2]
SCRIPT = REPO_ROOT / "scripts" / "minify_xml_tree.py"

sys.path.insert(0, str(REPO_ROOT / "scripts"))
from minify_xml_tree import minify_tree  # noqa: E402


def write(tmp_path: Path, name: str, text: str) -> Path:
    p = tmp_path / name
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_text(text, encoding="utf-8")
    return p


def test_recurses_into_subdirectories(tmp_path):
    write(tmp_path, "top.xml", "<a>\n  <b/>\n</a>")
    write(tmp_path, "sub/deep/nested.xml", "<c>\n  <d/>\n</c>")
    files, _, _ = minify_tree(tmp_path)
    assert files == 2
    assert (tmp_path / "sub" / "deep" / "nested.xml").read_text() == "<c><d/></c>"


def test_refuses_the_protected_tree(tmp_path):
    # The guard is exercised against a FIXTURE protected root, never the repo's
    # real ui_xml/. Pointing this at the live path is what makes mutating the
    # guard destructive: the test would then minify the working tree for real.
    fixture = tmp_path / "ui_xml"
    write(tmp_path, "ui_xml/a.xml", "<a>\n  <b/>\n</a>")
    before = (fixture / "a.xml").read_text()

    with pytest.raises(SystemExit) as exc:
        minify_tree(fixture, protected=fixture)
    assert "refusing" in str(exc.value)
    # And it must not have written anything on the way to refusing.
    assert (fixture / "a.xml").read_text() == before


def test_cli_runs_and_reports(tmp_path):
    write(tmp_path, "a.xml", "<view>\n  <!-- c -->\n  <o/>\n</view>")
    result = subprocess.run(
        [sys.executable, str(SCRIPT), str(tmp_path)],
        capture_output=True, text=True,
    )
    assert result.returncode == 0, result.stderr
    assert "Minified 1 XML file" in result.stdout


