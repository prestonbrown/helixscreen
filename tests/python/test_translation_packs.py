#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Which translation files get a compact pack, and what packages leave out.

scripts/translation_packs.py is the single definition. The pack writer and the
ESP32 stager import it; the APK's Gradle copy cannot, so its glob is checked here.
"""

import re
import sys
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
sys.path.insert(0, str(REPO_ROOT / "scripts"))

import translation_packs  # noqa: E402


def test_identity_pack_follows_the_loader_constant(tmp_path):
    header = tmp_path / "translation_loader.h"
    header.write_text('inline constexpr const char* kIdentityLocale = "de";\n', encoding="utf-8")
    assert translation_packs._identity_locale(str(header)) == "de"


def test_a_header_without_the_constant_is_an_error(tmp_path):
    header = tmp_path / "translation_loader.h"
    header.write_text("// nothing here\n", encoding="utf-8")
    with pytest.raises(RuntimeError):
        translation_packs._identity_locale(str(header))


def test_unloaded_files_are_the_catalogue_and_the_identity_pack():
    assert translation_packs.UNLOADED_TRANSLATION_FILES == (
        "translations.xml", f"{translation_packs.IDENTITY_LOCALE}.xml")


def test_merged_catalogue_is_the_file_the_build_writes():
    mk = (REPO_ROOT / "mk" / "translations.mk").read_text(encoding="utf-8")
    m = re.search(r"^TRANS_XML\s*:=\s*(\S+)", mk, re.M)
    assert m, "TRANS_XML not found in mk/translations.mk"
    assert Path(m.group(1)).name == translation_packs.MERGED_CATALOGUE


def test_apk_excludes_exactly_the_shared_xml_glob():
    gradle = (REPO_ROOT / "android" / "app" / "build.gradle").read_text(encoding="utf-8")
    m = re.search(r"def unshippedTranslationXml = '([^']+)'", gradle)
    assert m, "unshippedTranslationXml not found in android/app/build.gradle"
    assert m.group(1) == translation_packs.UNSHIPPED_XML_GLOB
    assert re.search(r"^\s*exclude unshippedTranslationXml$", gradle, re.M), \
        "copyAssets no longer applies the exclusion"


def test_pack_sources_are_the_per_locale_xml_minus_the_unloaded(tmp_path):
    for name in ("de.xml", "en-GB.xml", "notes.txt", *translation_packs.UNLOADED_TRANSLATION_FILES):
        (tmp_path / name).write_text("x", encoding="utf-8")
    assert sorted(translation_packs.pack_sources(tmp_path)) == ["de", "en-GB"]


def test_expected_languages_are_the_locale_files_but_the_identity_one(tmp_path):
    for name in ("de.yml", "en-GB.yml", f"{translation_packs.IDENTITY_LOCALE}.yml", "GLOSSARY.md"):
        (tmp_path / name).write_text("x", encoding="utf-8")
    (tmp_path / "plurals").mkdir()
    (tmp_path / "plurals" / "ru.yml").write_text("x", encoding="utf-8")
    assert translation_packs.expected_languages(tmp_path) == ["de", "en-GB"]
