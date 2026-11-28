#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check translations/weblate/component.json against the repository it configures.

The file's "component" object is what the hosted Weblate component must hold for
Weblate's pull requests to pass our gates (docs/devel/TRANSLATION_SYSTEM.md, "How our
Weblate component is set up"). Offline, this confirms its file mask, base file, language
filter and placeholder flag still describe the checked-in locale files and agree with that
doc. With --live it also reads the public component from hosted.weblate.org (anonymous,
read-only) and lists every setting where it differs.

Exit status: 0 = consistent, 1 = a finding (with --live, a difference from the live
component is a finding).
"""

import argparse
import fnmatch
import json
import re
import sys
import urllib.request
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
COMPONENT = Path("translations/weblate/component.json")
DOC = Path("docs/devel/TRANSLATION_SYSTEM.md")
LIVE_URL = "https://hosted.weblate.org/api/components/helixscreen/helixscreen/"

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


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--live", action="store_true",
                    help="also compare with the public hosted Weblate component (network)")
    args = ap.parse_args()
    messages = check(REPO_ROOT)
    if args.live:
        wanted = json.loads((REPO_ROOT / COMPONENT).read_text(encoding="utf-8"))["component"]
        with urllib.request.urlopen(LIVE_URL, timeout=30) as response:
            messages += drift(wanted, json.load(response))
    for message in messages:
        print(f"❌ {message}")
    if not messages:
        print(f"✅ {COMPONENT} matches translations/ and {DOC.name}")
    return 1 if messages else 0


if __name__ == "__main__":
    sys.exit(main())
