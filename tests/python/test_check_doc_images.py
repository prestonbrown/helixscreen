# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for scripts/check_doc_images.py: every doc image has a manifest entry."""

import subprocess
import sys
import textwrap
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "scripts"))

from check_doc_images import find_problems  # noqa: E402


def tree(tmp_path: Path, files: dict) -> Path:
    for rel, body in files.items():
        p = tmp_path / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        if rel.endswith(".png"):
            p.write_bytes(b"\x89PNG")
        else:
            p.write_text(textwrap.dedent(body))
    return tmp_path


MANIFEST_HEAD = "images:\n"


def entry(path: str) -> str:
    return f"  - {{path: {path}, kind: manual, source: s, recapture: r}}\n"


def test_each_kind_of_problem_is_reported_and_only_real_references_count(tmp_path):
    images = ("x", "dead", "user/a", "user/b", "user/untracked", "user/gallery")
    root = tree(
        tmp_path,
        {
            "README.md": "![x](docs/images/x.png) ![e](https://example.com/e.png)\n",
            "docs/user/guide/display.md": "![a](../../images/user/a.png)\n"
            '<img src="../../images/user/b.png" width="300"> [doc](other.md)\n',
            "docs/devel/GALLERY.md": "![g](../images/user/gallery.png)\n",
            "notes/scratch.md": "![u](../docs/images/user/untracked.png)\n",
            **{f"docs/images/{i}.png": "" for i in images},
            "docs/images/doc-screenshots.yml": MANIFEST_HEAD
            + "".join(entry(f"docs/images/{i}.png") for i in (*images[1:], "gone")),
        },
    )
    subprocess.run(["git", "init", "-q", str(root)], check=True)
    subprocess.run(["git", "-C", str(root), "add", "docs", "README.md"], check=True)
    assert sorted(find_problems(root)) == sorted([
        "unrecipe: docs/images/x.png (referenced from README.md)",
        "missing: docs/images/gone.png (manifest entry, file absent)",
        "unreferenced: docs/images/dead.png",
        "unreferenced: docs/images/gone.png",
        "unreferenced: docs/images/user/untracked.png",
        "unreferenced: docs/images/user/gallery.png",
    ])
