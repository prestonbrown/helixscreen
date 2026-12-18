#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Which ui_xml/translations/ files become compact packs, and what ships.

The runtime loads only compact packs (<lang>.hxtr, src/core/compact_translation_pack.cpp),
which scripts/compact_translation_pack.py writes from the per-locale <lang>.xml. Two
XML files get no pack: the identity locale's, whose every tag maps to itself, and
the merged all-languages catalogue. No package ships translation XML: release
tarballs (platform_manifest.py), `make install`, the deploys, the APK
(android/app/build.gradle) and the ESP32 image (esp32_stage_assets.py) all leave
UNSHIPPED_XML_GLOB out.

The identity locale is read from kIdentityLocale in include/translation_loader.h,
so the packagers and the loader cannot disagree about which pack is skipped.
"""

import functools
import os
import re
from pathlib import Path

# The tree these scripts belong to, through any symlink a sandbox put in front.
REPO_ROOT = os.path.dirname(os.path.dirname(os.path.realpath(__file__)))
LOADER_HEADER = os.path.join(REPO_ROOT, "include", "translation_loader.h")
# The locale files, one per language the app offers (docs/devel/TRANSLATION_SYSTEM.md).
LOCALE_YAML_DIR = os.path.join(REPO_ROOT, "translations")

# Written by scripts/generate_translations.py; TRANS_XML in mk/translations.mk.
MERGED_CATALOGUE = "translations.xml"


def _identity_locale(header=LOADER_HEADER):
    with open(header, encoding="utf-8") as f:
        m = re.search(r'kIdentityLocale\s*=\s*"([^"]+)"', f.read())
    if not m:
        raise RuntimeError(f"kIdentityLocale not found in {header}")
    return m.group(1)


@functools.cache
def identity_locale() -> str:
    """kIdentityLocale, read on first use: importing this module needs no header,
    so a tree holding scripts/ alone can still minify and stage."""
    try:
        return _identity_locale()
    except (OSError, RuntimeError) as e:
        raise SystemExit(f"FAIL: the identity locale comes from {LOADER_HEADER} "
                         f"(include/translation_loader.h, kIdentityLocale), which decides "
                         f"which translation XML gets no pack: {e}")


def unloaded_translation_files() -> tuple:
    """File names under ui_xml/translations/ that get no compact pack."""
    return (MERGED_CATALOGUE, f"{identity_locale()}.xml")


def __getattr__(name):
    # IDENTITY_LOCALE and UNLOADED_TRANSLATION_FILES, computed when first read.
    if name == "IDENTITY_LOCALE":
        return identity_locale()
    if name == "UNLOADED_TRANSLATION_FILES":
        return unloaded_translation_files()
    raise AttributeError(name)

# The translation XML under a ui_xml/ root, which no package ships. Plugin
# translations live in each plugin's own i18n/ directory and are not matched.
UNSHIPPED_XML_GLOB = "translations/*.xml"


def pack_sources(translations_dir) -> dict:
    """{lang: path} of every per-locale XML in translations_dir that gets a pack."""
    return {p.stem: p for p in sorted(Path(translations_dir).glob("*.xml"))
            if p.name not in unloaded_translation_files()}


def expected_languages(yaml_dir=LOCALE_YAML_DIR) -> list:
    """Every language that must have a pack: one per locale file, but the identity
    locale's. Read from the YAML, not the XML, so a language whose XML went
    missing is still expected."""
    locales = sorted(p.stem for p in Path(yaml_dir).glob("*.yml"))
    if not locales:
        raise SystemExit(f"FAIL: no locale files (*.yml) in {yaml_dir}, so no language "
                         f"is expected to have a translation pack")
    return [lang for lang in locales if lang != identity_locale()]
