#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for scripts/generate_translations.py: YAML locales to the app's XML packs."""

import pytest
import re
import sys
from pathlib import Path
from textwrap import dedent, indent

# Add scripts directory to path for importing the module under test
scripts_dir = Path(__file__).parent.parent.parent / "scripts"
sys.path.insert(0, str(scripts_dir))


_HEAD = '<?xml version="1.0" encoding="UTF-8"?>\n<translations languages="'
_PACK_EN = (_HEAD + 'en">\n'
            '  <translation tag="Save &amp; Exit" en="Save &amp; Exit"/>\n'
            '  <translation tag="Size" en="Size"/>\n'
            '</translations>\n')
_PACK_DE = (_HEAD + 'de">\n'
            '  <translation tag="Save &amp; Exit" de="Speichern &amp; Schließen"/>\n'
            '  <translation tag="Size" de="Größe"/>\n'
            '</translations>\n')
_PACK_JA = _HEAD + 'ja">\n  <translation tag="Size" ja="サイズ"/>\n</translations>\n'
_PLURAL_TAGS = [
    ("%d gadgets", "%d штуковины"), ("%d gadgets_few", "%d штуковины"),
    ("%d gadgets_many", "%d штуковин"), ("%d gadgets_one", "%d штуковина"),
    ("%d lanes", "%d линии"), ("%d lanes_one", "%d линия"),
    ("%d tools", "%d инструмента"), ("%d tools_many", "%d инструментов"),
]


class TestAllLanguagesHaveSameKeys:
    """Test consistency validation across language files."""

    def test_detect_inconsistent_keys(self):
        """Detects when languages have different key sets."""
        from generate_translations import validate_key_consistency

        translations = {
            "en": {"Settings": "Settings", "Home": "Home"},
            "de": {"Settings": "Einstellungen", "Extra": "Extra Key"},
            # de has "Extra" that en doesn't have
        }

        issues = validate_key_consistency(translations)

        assert len(issues) > 0
        assert any("Extra" in str(issue) for issue in issues)


class TestAtomicWrites:
    """Generated files are replaced whole: a reader never sees a partial file."""

    @staticmethod
    def _writers(tmp_path):
        from generate_translations import write_per_locale_xml, write_xml_file

        tr = {"en": {"Test": "NEW"}}
        return [
            (tmp_path / "translations.xml", lambda: write_xml_file(tr, tmp_path / "translations.xml")),
            (tmp_path / "en.xml", lambda: write_per_locale_xml(tr, tmp_path)),
        ]

    def test_failed_swap_keeps_old_file_and_leaves_no_temp(self, tmp_path, monkeypatch):
        import os

        for target, write in self._writers(tmp_path):
            target.write_text("OLD")

            def boom(src, dst):
                raise OSError("swap failed")

            monkeypatch.setattr(os, "replace", boom)
            with pytest.raises(OSError):
                write()
            monkeypatch.undo()

            assert target.read_text() == "OLD"
            assert {p.name for p in tmp_path.iterdir()} <= {"translations.xml", "en.xml"}


class TestIntegration:
    """Integration tests for the full translation generation pipeline."""

    def test_each_language_gets_its_own_pack(self, tmp_path):
        """One pack per locale (the app loads only the current one) beside the
        combined file; a language list drops the rest but keeps the base."""
        from generate_translations import generate_all

        yaml_dir = tmp_path / "translations"
        yaml_dir.mkdir()
        for locale, body in {
            "en": '"Save & Exit": "Save & Exit"\n  "Size": Size',
            "de": '"Save & Exit": "Speichern & Schließen"\n  "Size": Größe',
            "ja": '"Size": サイズ',
        }.items():
            (yaml_dir / f"{locale}.yml").write_text(
                f"locale: {locale}\ntranslations:\n  {body}\n", encoding="utf-8")

        def pack(out, locale):
            return (out / f"{locale}.xml").read_text(encoding="utf-8")

        everything = tmp_path / "nested" / "all"
        result = generate_all(yaml_dir=yaml_dir, xml_output_dir=everything)
        assert result.success
        assert sorted(p.name for p in everything.iterdir()) == [
            "de.xml", "en.xml", "ja.xml", "translations.xml"]
        assert pack(everything, "en") == _PACK_EN
        assert pack(everything, "de") == _PACK_DE
        assert pack(everything, "ja") == _PACK_JA
        assert result.warnings == ["Missing 'Save & Exit' in ja"]

        for languages in (["de"], ["en", "de"]):
            some = tmp_path / "-".join(languages)
            result = generate_all(yaml_dir=yaml_dir, xml_output_dir=some, languages=languages)
            assert result.success
            assert sorted(p.name for p in some.iterdir()) == [
                "de.xml", "en.xml", "translations.xml"], languages
            assert 'languages="de en"' in pack(some, "translations")
            assert any("Dropped" in w and "ja" in w for w in result.warnings)


    def test_pipeline_reports_warnings(self, tmp_path):
        """Pipeline reports warnings for missing translations."""
        from generate_translations import generate_all

        yaml_dir = tmp_path / "translations"
        yaml_dir.mkdir()

        (yaml_dir / "en.yml").write_text(dedent("""\
            locale: en
            translations:
              "Settings": Settings
              "Home": Home
              "Cancel": Cancel
        """))

        (yaml_dir / "de.yml").write_text(dedent("""\
            locale: de
            translations:
              "Settings": Einstellungen
              # Missing Home and Cancel
        """))

        result = generate_all(
            yaml_dir=yaml_dir,
            xml_output_dir=tmp_path / "xml",
        )

        assert len(result.warnings) > 0
        # BOTH missing keys, not "one of the two" -- and nothing about the key
        # de actually has.
        assert "Missing 'Home' in de" in result.warnings
        assert "Missing 'Cancel' in de" in result.warnings
        assert not any("Settings" in w for w in result.warnings)


class TestPluralVariantTags:
    """A YAML plural mapping becomes runtime tags helix::ui::tr_plural() reads."""

    @staticmethod
    def _generate(tmp_path, ru_body, plurals=None):
        from generate_translations import generate_all

        yaml_dir = tmp_path / "translations"
        yaml_dir.mkdir()
        (yaml_dir / "en.yml").write_text(
            'locale: en\ntranslations:\n  "%d gadgets": a\n  "%d lanes": b\n'
            '  "%d tools": c\n  "Home": Home\n')
        (yaml_dir / "ru.yml").write_text(
            "locale: ru\ntranslations:\n" + indent(dedent(ru_body), "  "), encoding="utf-8")
        if plurals:
            (yaml_dir / "plurals").mkdir()
            (yaml_dir / "plurals" / "ru.yml").write_text(
                "locale: ru\ntranslations:\n" + indent(dedent(plurals), "  "), encoding="utf-8")
        return generate_all(yaml_dir=yaml_dir, xml_output_dir=tmp_path / "xml")

    def test_categories_become_suffixed_tags_and_other_the_plain_tag(self, tmp_path):
        result = self._generate(tmp_path, """\
            "%d gadgets":
              one: "%d штуковина"
              few: "%d штуковины"
              many: "%d штуковин"
              other: "%d штуковины"
            "%d lanes":
              one: "%d линия"
              other: "%d линии"
            "%d tools": "%d инструмента"
            "Home": Главная
        """, plurals="""\
            "%d tools":
              many: "%d инструментов"
        """)
        assert result.success, result.errors
        assert not any("gadgets" in w for w in result.warnings)
        xml_dir = tmp_path / "xml"
        ru = (xml_dir / "ru.xml").read_text(encoding="utf-8")
        assert re.findall(r'tag="(%d [^"]*)" ru="([^"]*)"', ru) == _PLURAL_TAGS
        master = (xml_dir / "translations.xml").read_text(encoding="utf-8")
        assert 'tag="%d gadgets_many" ru="%d штуковин"' in master
        # English stays flat: no variant tags for a locale without a mapping.
        assert "gadgets_" not in (xml_dir / "en.xml").read_text(encoding="utf-8")

    @pytest.mark.parametrize("ru_body, plurals, said", [
        ('"%d gadgets":\n  one: "a"\n  few: "b"\n', None, "other"),
        ('"%d gadgets":\n  one: "a"\n  lots: "b"\n  other: "c"\n', None, "lots"),
        ('"%d gadgets": ""\n', '"%d gadgets":\n  one: "a"\n', "other"),
    ], ids=["no other", "unknown category", "blank locale value"])
    def test_a_broken_plural_mapping_fails_and_writes_nothing(self, tmp_path, ru_body, plurals, said):
        result = self._generate(tmp_path, ru_body, plurals)
        assert not result.success
        assert any("'%d gadgets'" in e and said in e for e in result.errors), result.errors
        assert not (tmp_path / "xml" / "translations.xml").exists()


