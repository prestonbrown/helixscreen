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

import os
import re
from pathlib import Path

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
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


IDENTITY_LOCALE = _identity_locale()

# File names under ui_xml/translations/ that get no compact pack.
UNLOADED_TRANSLATION_FILES = (MERGED_CATALOGUE, f"{IDENTITY_LOCALE}.xml")

# The translation XML under a ui_xml/ root, which no package ships. Plugin
# translations live in each plugin's own i18n/ directory and are not matched.
UNSHIPPED_XML_GLOB = "translations/*.xml"


def pack_sources(translations_dir) -> dict:
    """{lang: path} of every per-locale XML in translations_dir that gets a pack."""
    return {p.stem: p for p in sorted(Path(translations_dir).glob("*.xml"))
            if p.name not in UNLOADED_TRANSLATION_FILES}


def expected_languages(yaml_dir=LOCALE_YAML_DIR) -> list:
    """Every language that must have a pack: one per locale file, but the identity
    locale's. Read from the YAML, not the XML, so a language whose XML went
    missing is still expected."""
    return sorted(p.stem for p in Path(yaml_dir).glob("*.yml") if p.stem != IDENTITY_LOCALE)
