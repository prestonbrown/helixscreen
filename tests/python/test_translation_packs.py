#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Which translation files get a compact pack, and what packages leave out.

scripts/translation_packs.py is the single definition. The pack writer and the
ESP32 stager import it; the APK's Gradle copy cannot, so its glob is checked here.
"""

import re
import shutil
import subprocess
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


def _scripts_without_include(tmp_path):
    """A copy of scripts/ in a tree that has no include/, as a packaging sandbox
    or a docker stage that copies scripts alone holds."""
    scripts = tmp_path / "scripts"
    shutil.copytree(REPO_ROOT / "scripts", scripts, ignore=shutil.ignore_patterns("__pycache__"))
    return scripts


def test_a_tree_without_the_loader_header_still_imports_the_packers(tmp_path):
    """minify_xml_tree.py (release staging) imports esp32_stage_assets, which
    imports this module; none of them need the identity locale to load."""
    scripts = _scripts_without_include(tmp_path)
    run = subprocess.run([sys.executable, "-I", "-c",
                          "import sys; sys.path.insert(0, sys.argv[1]); "
                          "import translation_packs, compact_translation_pack, esp32_stage_assets",
                          str(scripts)], capture_output=True, text=True)
    assert run.returncode == 0, run.stderr


def test_reading_the_identity_locale_without_its_header_names_the_header(tmp_path):
    scripts = _scripts_without_include(tmp_path)
    (tmp_path / "ui_xml" / "translations").mkdir(parents=True)
    (tmp_path / "ui_xml" / "translations" / "de.xml").write_text(
        '<translations languages="de"><translation tag="Cancel" de="Abbrechen"/></translations>',
        encoding="utf-8")
    run = subprocess.run([sys.executable, "-I", str(scripts / "compact_translation_pack.py"),
                          "write", str(tmp_path / "ui_xml" / "translations")],
                         capture_output=True, text=True)
    assert run.returncode != 0
    assert "include/translation_loader.h" in run.stderr
    assert "Traceback" not in run.stderr


def test_an_empty_locale_dir_is_an_error_not_an_empty_expectation(tmp_path):
    with pytest.raises(SystemExit, match="no locale files"):
        translation_packs.expected_languages(tmp_path)
