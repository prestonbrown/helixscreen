#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
Tests for the ESP32 LittleFS staging script's XML minifier: comments must be
stripped, inter-tag whitespace collapsed, and text content / attribute values
byte-preserved. Also round-trips a real ui_xml/ file through xml.etree to
confirm the minified output still parses and carries identical text/attrs.
"""

import json
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
sys.path.insert(0, str(REPO_ROOT / "scripts"))

import esp32_printer_images  # noqa: E402
import esp32_stage_assets  # noqa: E402
from esp32_stage_assets import (CJK_LOCALES, FIRMWARE_OMITTED_LOCALES, minify_xml, stage_config, stage_printer_images,  # noqa: E402
                                stage_translations)


@pytest.mark.parametrize("xml, out", [
    ("<c><!-- a --><w/></c>", "<c><w/></c>"),
    ("<c>\n  <!-- one\n  two -->\n  <w/>\n  <w/>\n</c>", "<c><w/><w/></c>"),
    ("<a>\n   \n</a>", "<a></a>"),
    ("<l>Hello   World\n  odd</l>", "<l>Hello   World\n  odd</l>"),
    ("<a>  padded text  </a>", "<a>  padded text  </a>"),
    # A literal '>' is legal in text and attributes; it does not end a tag.
    ("<l>value >   </l>", "<l>value >   </l>"),
    ('<w pad="  12  " text="a > b   ">\n  <c/>\n</w>', '<w pad="  12  " text="a > b   "><c/></w>'),
])
def test_the_minifier_drops_only_comments_and_inter_tag_space(xml, out):
    assert minify_xml(xml) == out


def test_globals_xml_round_trips_and_preserves_content():
    src_path = REPO_ROOT / "ui_xml" / "globals.xml"
    original = src_path.read_text(encoding="utf-8")
    minified = minify_xml(original)

    assert len(minified) < len(original), "minifier should shrink a real, comment-heavy file"
    assert "<!--" not in minified

    original_root = ET.fromstring(original)
    minified_root = ET.fromstring(minified)  # must still parse

    def normalize(value):
        # Whitespace-only (or absent) text/tail nodes are collapsed by the
        # minifier by design, so treat those as equivalent to None. Any
        # NON-empty text/tail must match byte-exactly — that's what would
        # catch tag-boundary corruption (e.g. a literal '>' in text losing
        # its trailing whitespace).
        if value is None or value.strip() == "":
            return None
        return value

    def collect(elem):
        return [
            (elem.tag, dict(elem.attrib), normalize(elem.text), normalize(elem.tail))
            for elem in elem.iter()
        ]

    assert collect(original_root) == collect(minified_root)


def test_staging_translations_packs_every_language_the_firmware_offers(tmp_path, monkeypatch):
    """No pack for the identity `en`, CJK only when asked, omitted locales never;
    each pack decodes back to its XML."""
    from compact_translation_pack import KEYS_FILE, decode, read_xml_pack
    monkeypatch.setattr(esp32_stage_assets, "FIRMWARE_OMITTED_LOCALES", ("tr",))
    source = tmp_path / "ui_xml" / "translations"
    source.mkdir(parents=True)
    for lang in ("en", "fr", "de", "tr", "ja", "zh"):
        (source / f"{lang}.xml").write_text(
            f'<translations languages="{lang}"><translation tag="Line&#10;two" '
            f'{lang}="{lang}&#10;x"/></translations>', encoding="utf-8")
    (source / "translations.xml").write_text("<translations/>", encoding="utf-8")

    for cjk, languages in ((False, ["de", "fr"]), (True, ["de", "fr", "ja", "zh"])):
        out = tmp_path / f"out{cjk}"
        _, included = stage_translations(tmp_path / "ui_xml", out, with_cjk=cjk)
        staged = out / "ui_xml" / "translations"
        assert included == languages
        assert sorted(p.name for p in staged.iterdir()) == sorted(
            [KEYS_FILE, *(f"{lang}.hxtr" for lang in languages)])
    keys = (staged / KEYS_FILE).read_bytes()
    assert decode(keys, (staged / "de.hxtr").read_bytes()) == read_xml_pack(source / "de.xml")


def test_firmware_language_list_matches_the_staged_packs(tmp_path):
    """The Settings and wizard language list on the firmware must offer exactly
    the packs staged, so a language is never offered without its pack."""
    import re
    src = (REPO_ROOT / "src" / "settings" / "system_settings_manager.cpp").read_text(
        encoding="utf-8")
    codes = re.findall(r'"([A-Za-z-]+)"', re.search(
        r"kLanguageCodes\[\] = \{(.*?)\};", src, re.S).group(1))
    firmware_count = int(re.search(
        r"kLanguageCount = HELIX_HAS_CJK \? \d+ : (\d+);", src).group(1))
    offered = set(codes[:firmware_count])

    _, staged = stage_translations(REPO_ROOT / "ui_xml", tmp_path)
    # en has no pack on the firmware: lookups fall back to the tag.
    assert set(staged) | {"en"} == offered
    assert set(codes) - offered == set(CJK_LOCALES) | set(FIRMWARE_OMITTED_LOCALES)


def test_stage_config_ships_exactly_what_the_firmware_reads(tmp_path):
    config = tmp_path / "assets" / "config"
    table = {"version": 1, "tiers": {"small": {"cols": 4, "rows": [{"id": "a"}]}}}
    for rel, body in {
        "print_start_profiles/default.json": '{"name": "Generic"}',
        "print_start_profiles/forge_x.json": '{"name": "Forge-X"}',
        "presets/ad5m_pro_forgex.json": '{"printer": {}}',
        "presets/README.md": "docs",
        "default_layout.json": json.dumps(table, indent=4),
        "panel_widgets/k1/home.json": '{\n  "widgets": []\n}',
    }.items():
        (config / rel).parent.mkdir(parents=True, exist_ok=True)
        (config / rel).write_text(body, encoding="utf-8")

    total = stage_config(tmp_path / "assets", tmp_path / "out")

    staged = tmp_path / "out" / "assets" / "config"
    assert sorted(str(p.relative_to(staged)) for p in staged.rglob("*") if p.is_file()) == [
        "default_layout.json", "panel_widgets/k1/home.json", "presets/ad5m_pro_forgex.json",
        "print_start_profiles/default.json"]
    layout = (staged / "default_layout.json").read_text(encoding="utf-8")
    assert json.loads(layout) == table
    assert "\n" not in layout and ": " not in layout
    assert total >= len(layout.encode("utf-8"))

    # No seeds, no directory for them.
    (tmp_path / "bare" / "config").mkdir(parents=True)
    stage_config(tmp_path / "bare", tmp_path / "out2")
    assert not (tmp_path / "out2" / "assets" / "config" / "panel_widgets").exists()


def test_stage_printer_images_generates_absent_renditions(tmp_path):
    pytest.importorskip("PIL")
    renditions = tmp_path / "renditions"

    stage_printer_images(tmp_path / "out", renditions)

    staged = tmp_path / "out" / "assets" / "images" / "printers"
    expected = {f"{name}.png" for name in esp32_printer_images.ESP32_PRINTERS}
    assert expected <= {p.name for p in staged.iterdir()}
    assert esp32_printer_images.is_fresh(renditions)
