# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for scripts/catch2_shard_tests.py.

The shard diagnostics write this file so a failing shard can be replayed with
`helix-tests --input-file`. Catch2 skips a line starting with '#', splits a
spec on commas and reads [] and * structurally, so every name arrives quoted
and escaped or the replay silently selects a different set of tests than the
shard ran.
"""

import io
import sys
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "scripts"))

from catch2_shard_tests import main, spec_line  # noqa: E402


def _run(xml: str, monkeypatch) -> list[str]:
    monkeypatch.setattr(sys, "stdin", io.StringIO(xml))
    out = io.StringIO()
    monkeypatch.setattr(sys, "stdout", out)
    assert main() == 0
    return out.getvalue().splitlines()


def _listing(*names: str) -> str:
    cases = "".join(f"<TestCase><Name>{n}</Name></TestCase>" for n in names)
    return f'<?xml version="1.0"?><MatchingTests>{cases}</MatchingTests>'


@pytest.mark.parametrize("name, line", [
    ("plain name", '"plain name"'),
    # Catch2 skips an --input-file line starting with '#', so names are quoted.
    ("#1127 spiral-vase: bounds", '"#1127 spiral-vase: bounds"'),
    ("a, b", '"a\\, b"'),
    # Backslash is escaped first, or it would swallow the comma's escape.
    ("a\\,b", '"a\\\\\\,b"'),
    ('says "hi"', '"says \\"hi\\""'),
    ("back\\slash", '"back\\\\slash"'),
    ("a [bracketed] * name", '"a \\[bracketed\\] \\* name"'),
    ("~not an exclusion", '"~not an exclusion"'),
])
def test_a_spec_line_quotes_and_escapes_the_name(name, line):
    assert spec_line(name) == line


def test_the_listing_becomes_one_spec_line_per_case(monkeypatch):
    long_name = "a name long enough that the human listing would wrap it across lines"
    lines = _run(_listing(long_name, "a &amp; b &lt;c&gt;"), monkeypatch)
    assert lines == [f'"{long_name}"', '"a & b <c>"']


def test_empty_listing_is_not_an_error(monkeypatch):
    assert _run("", monkeypatch) == []


def test_unparseable_listing_reports_failure(monkeypatch):
    monkeypatch.setattr(sys, "stdin", io.StringIO("<MatchingTests"))
    monkeypatch.setattr(sys, "stdout", io.StringIO())
    assert main() == 1


RULE = "-" * 79


def _located_listing(*cases: tuple[str, str, int]) -> str:
    body = "".join(
        f"<TestCase><Name>{n}</Name><SourceInfo><File>{f}</File><Line>{line}</Line>"
        "</SourceInfo></TestCase>"
        for n, f, line in cases
    )
    return f'<?xml version="1.0"?><MatchingTests>{body}</MatchingTests>'


def _failed(xml: str, log: str, tmp_path, monkeypatch) -> list[str]:
    log_path = tmp_path / "shard.log"
    log_path.write_text(log)
    monkeypatch.setattr(sys, "stdin", io.StringIO(xml))
    out = io.StringIO()
    monkeypatch.setattr(sys, "stdout", out)
    assert main(["--failed-in", str(log_path)]) == 0
    return out.getvalue().splitlines()


LISTING = _located_listing(
    ("passes", "tests/unit/test_a.cpp", 10),
    ("warn_if_binary_stale prints to stderr unless opted out", "tests/unit/test_b.cpp", 140),
    ("changed sources since the link warn once, naming both states", "tests/unit/test_b.cpp", 85),
)


def test_failed_in_keeps_only_cases_with_a_failed_line(tmp_path, monkeypatch):
    log = "\n".join(
        [
            RULE,
            "changed sources since the link warn once, naming both",
            "states",
            RULE,
            "tests/unit/test_b.cpp:85",
            "." * 79,
            "",
            "tests/unit/test_b.cpp:88: FAILED:",
            "  REQUIRE_FALSE( w.empty() )",
        ]
    )
    assert _failed(LISTING, log, tmp_path, monkeypatch) == [
        '"changed sources since the link warn once\\, naming both states"'
    ]


def test_failed_in_matches_a_section_failure_by_name(tmp_path, monkeypatch):
    # Under a SECTION the header prints the section's line, not the case's.
    log = "\n".join(
        [
            RULE,
            "warn_if_binary_stale prints to stderr unless opted out",
            "  stale tree warns",
            RULE,
            "tests/unit/test_b.cpp:143",
            "." * 79,
            "",
            "tests/unit/test_b.cpp:146: FAILED:",
        ]
    )
    assert _failed(LISTING, log, tmp_path, monkeypatch) == [
        '"warn_if_binary_stale prints to stderr unless opted out"'
    ]
