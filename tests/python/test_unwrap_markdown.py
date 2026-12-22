# Copyright (C) 2025-2026 356C LLC
# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for scripts/unwrap-markdown.py: soft-wrapped lines are joined for publishing."""

import subprocess
import sys
from pathlib import Path

SCRIPT = Path(__file__).resolve().parents[2] / "scripts" / "unwrap-markdown.py"

# (wrapped, published), one blank line apart in the document. A block written
# as one string is published unchanged.
BLOCKS = [
    ("# Title\ntext one\ntext two\n## Next\n- item\n  wrapped", "# Title\ntext one text two\n## Next\n- item wrapped"),
    ("one two\nthree four\nfive", "one two three four five"),
    ("- first item that\n  keeps going\n- second", "- first item that keeps going\n- second"),
    ("1. alpha\n   beta\n2. gamma\ndelta", "1. alpha beta\n2. gamma delta"),
    ("- parent\n  more\n  - child\n    more\n- next", "- parent more\n  - child more\n- next"),
    ("- item\n\n    more text\n    wrapped", "- item\n\n    more text wrapped"),
    ("## Code",),
    ("    a = 1\n    - b\n    c = 2",),
    ("intro\nline\n```\nkeep\n  this   wrapped\n- not a bullet\n```\nafter",
     "intro line\n```\nkeep\n  this   wrapped\n- not a bullet\n```\nafter"),
    ("~~~\na\nb\n~~~\n````\nx\ny\n````",),
    ("| a | b |\n|---|---|\n| 1 | 2 |\nafter",),
    ("> quoted\n> more\ntext",),
    ("one  \ntwo",),
    ("<details>\n<summary>More</summary>\nline one\nline two\n</details>",),
    ("\nlast\nline, no newline", "\nlast line, no newline"),
]


def test_a_document_comes_out_with_only_soft_wraps_joined():
    wrapped = "\n\n".join(b[0] for b in BLOCKS)
    published = "\n\n".join(b[-1] for b in BLOCKS)
    out = subprocess.run([sys.executable, str(SCRIPT)], input=wrapped, capture_output=True,
                         text=True, check=True).stdout
    assert out == published
