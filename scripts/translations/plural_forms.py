#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Plural forms live beside the locale files, in translations/plurals/<locale>.yml.

A locale file holds every key as one flat string: for a count string, its ``other``
form. The forms a language adds for other counts (``one``, ``few``, ``many``, ...)
sit in the plural file under the same key:

    translations/ru.yml          '{} prints': '{} печати'
    translations/plurals/ru.yml  '{} prints': {one: '{} печать', few: '{} печати',
                                               many: '{} печатей'}

Weblate's YAML format reads a mapping value as one unit per category, none of which
matches the flat English source, so any write of that string replaces the mapping
with ''. Its file mask (``translations/*.yml``) does not reach the subdirectory, so
Weblate only ever sees flat strings, and the ``other`` form stays editable there
(docs/devel/TRANSLATION_SYSTEM.md, "Plural forms").

with_plural_forms() puts the two back together as the mapping the generator expands.
split_plural_entries() takes a mapping out of a locale file, for the normalizer.
"""

from pathlib import Path
from typing import Any, Dict, List, Tuple

# CLDR plural categories, in CLDR order.
PLURAL_CATEGORIES = ("zero", "one", "two", "few", "many", "other")

# The categories a plural file may name: ``other`` is the locale file's own value.
EXTRA_CATEGORIES = tuple(c for c in PLURAL_CATEGORIES if c != "other")

PLURALS_DIR = "plurals"


def plural_dir(yaml_dir: Path) -> Path:
    return Path(yaml_dir) / PLURALS_DIR


def plural_file(yaml_dir: Path, locale: str) -> Path:
    return plural_dir(yaml_dir) / f"{locale}.yml"


def _safe_load(text: str) -> Dict[str, Any]:
    import yaml

    loader = getattr(yaml, "CSafeLoader", yaml.SafeLoader)
    return yaml.load(text, Loader=loader) or {}


def load_plural_forms(yaml_dir: Path, locale: str) -> Dict[str, Dict[str, str]]:
    """{key: {category: text}} from a locale's plural file; empty when it has none."""
    path = plural_file(yaml_dir, locale)
    if not path.is_file():
        return {}
    return _safe_load(path.read_text(encoding="utf-8")).get("translations") or {}


def with_plural_forms(translations: Dict[str, Any], forms: Dict[str, Any]) -> Dict[str, Any]:
    """``translations`` with each key that has plural forms turned into the full
    mapping, the locale file's value as ``other``. A key the locale file lacks is
    left out; check_translation_files.py reports it."""
    merged = dict(translations)
    for key, extra in forms.items():
        if isinstance(merged.get(key), str) and isinstance(extra, dict):
            merged[key] = {**extra, "other": merged[key]}
    return merged


def load_locale(yaml_dir: Path, yaml_file: Path) -> Tuple[str, Dict[str, Any]]:
    """(locale, translations) of one locale file with its plural forms merged in."""
    data = _safe_load(Path(yaml_file).read_text(encoding="utf-8"))
    locale = data.get("locale", "") or ""
    translations = data.get("translations") or {}
    return locale, with_plural_forms(translations, load_plural_forms(yaml_dir, locale))


def split_plural_entries(translations) -> Dict[str, Dict[str, Any]]:
    """Take every mapping value out of ``translations`` (in place) and return them.

    Each mapping's ``other`` form stays behind as the flat value (blank when it has
    none); the returned {key: {category: text}} holds the remaining categories.
    """
    taken = {}
    for key in list(translations):
        value = translations[key]
        if not isinstance(value, dict):
            continue
        translations[key] = value.get("other", "")
        taken[key] = {c: v for c, v in value.items() if c != "other"}
    return taken


def plural_file_findings(locale: str, forms: Dict[str, Any], translations: Dict[str, Any]) -> List[str]:
    """What is wrong with one plural file, measured against its locale file."""
    messages = []
    for key, extra in forms.items():
        if key not in translations:
            messages.append(f"plurals/{locale}.yml: {key!r} is not a key of {locale}.yml")
            continue
        if not isinstance(extra, dict) or not extra:
            messages.append(f"plurals/{locale}.yml: {key!r} must map categories to text")
            continue
        if "other" in extra:
            messages.append(f"plurals/{locale}.yml: {key!r} names 'other'; that form is "
                            f"the value in {locale}.yml")
        unknown = sorted(set(extra) - set(PLURAL_CATEGORIES))
        if unknown:
            messages.append(f"plurals/{locale}.yml: {key!r} has unknown categories "
                            f"{', '.join(unknown)}; use {', '.join(EXTRA_CATEGORIES)}")
        if not all(isinstance(v, str) for v in extra.values()):
            messages.append(f"plurals/{locale}.yml: {key!r} has a form that is not text")
    return messages
