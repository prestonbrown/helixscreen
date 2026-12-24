"""Inline XML text extraction — parity with lib/helix-xml/src/xml/lv_xml.c PCDATA handling."""

import sys
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "scripts"))

from translations.extractor import (  # noqa: E402
    collapse_whitespace,
    extract_strings_from_xml,
    extract_strings_with_locations,
)

# Shared collapse-parity table — keep in sync with the C tests in
# lib/helix-xml/tests/cases/test_inline_text.c (inputs are post-entity-decode).
COLLAPSE_TABLE = [
    ("Hello world", "Hello world"),
    ("  Hello  world  ", "Hello world"),
    ("\n    Hello\n    world\n  ", "Hello world"),
    ("Tabs\there\tand\rthere", "Tabs here and there"),
    ("Hello\nworld", "Hello world"),
    ("   \n\t  ", ""),
    ("", ""),
]


def test_collapse_whitespace_parity_table():
    for raw, expected in COLLAPSE_TABLE:
        assert collapse_whitespace(raw) == expected, f"input: {raw!r}"


def _extract(tmp_path, xml: str):
    f = tmp_path / "sample.xml"
    f.write_text(xml, encoding="utf-8")
    return extract_strings_from_xml(f)


@pytest.mark.parametrize("xml, strings", [
    ('<component>\n<view extends="lv_obj">\n  <text_muted name="msg">Print speed</text_muted>\n'
     '</view></component>', {"Print speed"}),
    ('<view><text_body name="m">\n  Multi line\n  copy here\n</text_body></view>',
     {"Multi line copy here"}),
    # Entities decode first (expat), then whitespace collapses (the C side).
    ('<view><text_muted name="m">Fish &amp; chips&#10;tonight</text_muted></view>',
     {"Fish & chips tonight"}),
    ('<view><text_muted bind_text="subject">fallback junk</text_muted></view>', set()),
    # The parser drops inline text when text= is present.
    ('<view><text_muted text="Kept attr">dropped inline</text_muted></view>', {"Kept attr"}),
    ('<view><text_muted>$title</text_muted><text_muted>#space_md</text_muted></view>', set()),
    ('<view><text_muted name="m">\n    </text_muted></view>', set()),
    # Text before a child element is still caught.
    ('<view><text_muted>Leading text<lv_obj name="child"/></text_muted></view>', {"Leading text"}),
    ('<setting_group_header title="CONTROLLABLE FANS" title_tag="Controllable Fans"/>',
     {"CONTROLLABLE FANS", "Controllable Fans"}),
    ('<setting_group_header title_tag="$title_tag"/>', set()),
])
def test_the_strings_extracted_from_xml(tmp_path, xml, strings):
    assert _extract(tmp_path, xml) == strings


def test_inline_text_locations_line_number(tmp_path):
    # A two-line XML comment sits above the inline-text element. This locks
    # the _blank_xml_comments invariant: comment bodies are blanked to
    # same-length filler (newlines preserved), so match offsets/line numbers
    # are computed against the ORIGINAL content, not a comment-stripped one.
    xml = """<component>
  <!-- comment line one
       comment line two -->
  <view extends="lv_obj">
    <text_muted name="msg">Print speed</text_muted>
  </view>
</component>"""
    f = tmp_path / "sample.xml"
    f.write_text(xml, encoding="utf-8")
    result = extract_strings_with_locations(f)
    assert "Print speed" in result
    # Line count (1-indexed), hand-counted from the string above:
    # 1 <component>  2 <!-- comment line one  3 comment line two -->
    # 4 <view ...>  5 <text_muted ...>Print speed</text_muted>
    assert result["Print speed"] == [("sample.xml", 5)]
