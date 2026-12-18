#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check translations/weblate/component.json against the repository it configures.

The file's "component" object is what the hosted Weblate component must hold for
Weblate's pull requests to pass our gates (docs/devel/TRANSLATION_SYSTEM.md, "How our
Weblate component is set up"). Offline, this confirms its file mask, base file, language
filter and placeholder flag still describe the checked-in locale files and agree with that
doc. With --live it also reads the public component from hosted.weblate.org (anonymous,
read-only) and lists every setting where it differs, plus the add-ons, language list and
read-only unit counts.

Exit status: 0 = consistent, 1 = a finding (with --live, a difference from the live
component is a finding).
"""

import argparse
import fnmatch
import glob
import json
import re
import sys
import urllib.request
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(Path(__file__).resolve().parent))

from translations.plural_forms import plural_dir  # noqa: E402

COMPONENT = Path("translations/weblate/component.json")
DOC = Path("docs/devel/TRANSLATION_SYSTEM.md")
API = "https://hosted.weblate.org/api"
LIVE_URL = f"{API}/components/helixscreen/helixscreen/"
LANGUAGES_URL = f"{API}/projects/helixscreen/languages/"
STATISTICS_URL = f"{LIVE_URL}statistics/"

# Add-ons that delete content this repository keeps (TRANSLATION_SYSTEM.md, "Weblate").
FORBIDDEN_ADDONS = {"weblate.cleanup.generic", "weblate.cleanup.blank"}

# Strings the placeholder flag must see as fields.
FIELD_SAMPLES = ["%d", "%s", "%.1f", "%1$s", "%%", "{}", "%ld", "%u"]


def check(root: Path) -> list:
    messages = []
    cfg = json.loads((root / COMPONENT).read_text(encoding="utf-8"))["component"]

    for field in ("repo", "branch", "file_format", "filemask", "template",
                  "language_regex", "check_flags"):
        if not cfg.get(field):
            messages.append(f"{COMPONENT}: '{field}' is missing")
    if messages:
        return messages

    if cfg["file_format"] != "yaml":
        messages.append("file_format must be 'yaml': 'ruby-yaml' expects the language "
                        "code as the single root key")
    if cfg.get("edit_template") is not False:
        messages.append("edit_template must be false: en.yml is written by translation-sync")

    locales = sorted(p.name for p in (root / "translations").glob("*.yml"))
    mask = cfg["filemask"]
    matched = [n for n in locales if fnmatch.fnmatch(f"translations/{n}", mask)]
    if matched != locales:
        messages.append(f"filemask {mask!r} misses {sorted(set(locales) - set(matched))}")
    # Weblate expands the mask as a glob, where '*' stops at '/'.
    reached = sorted(set(glob.glob(mask, root_dir=root)) & {
        p.relative_to(root).as_posix() for p in plural_dir(root / "translations").glob("*.yml")})
    if reached:
        messages.append(f"filemask {mask!r} reaches the plural files {reached}; Weblate "
                        f"would offer each as a language")
    if not (root / cfg["template"]).is_file():
        messages.append(f"template {cfg['template']!r} does not exist")
    if cfg["template"] not in [f"translations/{n}" for n in locales]:
        messages.append("template must be one of the files the mask matches")

    try:
        language_re = re.compile(cfg["language_regex"])
    except re.error as e:
        return messages + [f"language_regex does not compile: {e}"]
    for name in locales:
        code = name[:-4]
        hidden = language_re.search(code) is None
        is_variant = "-" in code
        if hidden != is_variant:
            messages.append(f"language_regex {'hides' if hidden else 'shows'} {code}; "
                            f"regional variants stay in git, plain languages go to Weblate")

    flags = cfg["check_flags"]
    m = re.fullmatch(r'placeholders:r"(.*)"', flags)
    if not m:
        messages.append("check_flags must be a placeholders:r\"...\" flag")
    else:
        try:
            field_re = re.compile(m.group(1))
        except re.error as e:
            return messages + [f"placeholder regex does not compile: {e}"]
        for sample in FIELD_SAMPLES:
            if not field_re.fullmatch(sample):
                messages.append(f"placeholder flag does not match the field {sample!r}")

    doc = (root / DOC).read_text(encoding="utf-8")
    for needle in (flags, mask, cfg["template"], cfg["language_regex"]):
        if needle not in doc:
            messages.append(f"{DOC} does not state {needle!r}; keep it and {COMPONENT} in step")
    return messages


def drift(wanted: dict, live: dict) -> list:
    """One message per wanted setting the live component does not hold."""
    messages = []
    for key, want in wanted.items():
        have = live.get(key)
        if isinstance(want, dict) and isinstance(have, dict):
            want, have = ({k: str(v) for k, v in d.items()} for d in (want, have))
            have = {k: v for k, v in have.items() if k in want}
        if have != want:
            messages.append(f"live {key} is {live.get(key)!r}, the repository needs {wanted[key]!r}")
    return messages


def live_extras(root: Path, cfg: dict, live: dict, languages: list, statistics: list) -> list:
    """Findings the component object alone cannot show: add-ons, the language list, and
    the read-only flags (the statistics count read-only units per language). Only
    `locale` is read-only: a count string's locale-file value is its plain `other`
    form, which translators may edit, and its other forms are not in Weblate's files."""
    messages = []
    for addon in live.get("addons") or []:
        name = addon.get("name") if isinstance(addon, dict) else addon
        if name in FORBIDDEN_ADDONS:
            messages.append(f"live add-on {name} is installed; it deletes content the repository keeps")

    language_re = re.compile(cfg["language_regex"])
    for language in languages:
        code = language["code"].replace("_", "-")
        if language_re.search(code) is None:
            messages.append(f"live project lists {language['code']}, which language_regex hides; "
                            f"remove it from the project's languages")

    want = 1  # the `locale` unit
    template = Path(cfg["template"]).stem
    for row in statistics:
        if row["code"] != template and row["readonly"] != want:
            messages.append(f"live {row['code']} has {row['readonly']} read-only strings, "
                            f"the repository needs {want} (`locale` only)")
    return messages


def fetch(url: str, opener=urllib.request.urlopen):
    """The decoded JSON of an anonymous GET. A paged endpoint ({"results", "next"}) is
    followed to its last page and returns every row."""
    rows = []
    while url:
        with opener(url, timeout=30) as response:
            data = json.load(response)
        if not isinstance(data, dict) or "results" not in data:
            return data
        rows += data["results"]
        url = data.get("next")
    return rows


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--live", action="store_true",
                    help="also compare with the public hosted Weblate component (network)")
    args = ap.parse_args()
    messages = check(REPO_ROOT)
    if args.live:
        wanted = json.loads((REPO_ROOT / COMPONENT).read_text(encoding="utf-8"))["component"]
        live = fetch(LIVE_URL)
        messages += drift(wanted, live)
        messages += live_extras(REPO_ROOT, wanted, live, fetch(LANGUAGES_URL), fetch(STATISTICS_URL))
    for message in messages:
        print(f"❌ {message}")
    if not messages:
        print(f"✅ {COMPONENT} matches translations/ and {DOC.name}")
    return 1 if messages else 0


if __name__ == "__main__":
    sys.exit(main())
