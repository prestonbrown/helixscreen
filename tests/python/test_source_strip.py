# Copyright (C) 2025-2026 356C LLC
# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for scripts/source_strip.py, the comment and literal blanker every lint gate shares."""

import sys
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "scripts"))

from source_strip import blank_cxx, blank_cxx_lines, blank_xml_comments  # noqa: E402


_CXX = [
    # (name, source, options, stripped)
    ("comments", 'a(); // tail\n/* x\ny */ b;', {}, 'a();        \n    \n     b;'),
    ("literals", 'f("abc", \'d\');', {}, "f(     ,    );"),
    ("body keeps quotes", 'f("abc", \'d\');', {"strings": "body"}, 'f("   ", \' \');'),
    ("keep", 'f("https://a"); // tail', {"strings": "keep"}, 'f("https://a");        '),
    ("escaped quote", r'f("a\"b // no", 1); // yes', {}, "f(            , 1);       "),
    ("digit separator", "n = 1'000; // t", {}, "n = 1'000;     "),
    ("prefixed char", "c = L'x'; d;", {}, "c = L   ; d;"),
    ("raw string", 'R"d(a "q" // no )" no)d"; t();', {}, "                        ; t();"),
    ("not raw", 'FOOR"(x)";', {}, "FOOR     ;"),
    ("unterminated string", 'bad("oops\nkeep(); // c', {}, "bad(     \nkeep();     "),
    ("unterminated comment", "a; /* open\nb;", {}, "a;        \n  "),
    ("preprocessor", "#define M(x) \\\n  { x }\n f() {\n  #if A\n}\n", {"preprocessor": True},
     None),
    ("hash mid line", "x = a # b;\n", {"preprocessor": True}, "x = a # b;\n"),
]


@pytest.mark.parametrize("name, source, options, stripped", _CXX, ids=[r[0] for r in _CXX])
def test_cxx_comments_and_literals_are_blanked_in_place(name, source, options, stripped):
    out = blank_cxx(source, **options)
    assert len(out) == len(source)
    if stripped is None:  # directive lines and their continuations go blank
        assert [line.strip() for line in out.split("\n")] == ["", "", "f() {", "", "}", ""]
    else:
        assert out == stripped


def test_unknown_mode_is_refused():
    with pytest.raises(ValueError):
        blank_cxx("x", strings="drop")


def test_the_line_and_xml_variants_keep_offsets():
    assert blank_cxx_lines(["a; /* x", "y */ b;", 'c("//");'], strings="body") == [
        "a;     ", "     b;", 'c("  ");']
    src = '<a x="1"/><!-- <b/>\nmore -->\n<c/>'
    assert blank_xml_comments(src) == '<a x="1"/>         \n        \n<c/>'
