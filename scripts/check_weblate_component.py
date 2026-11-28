#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check translations/weblate/component.json against the repository it configures.

The file is the Weblate component the maintainer creates once
(docs/devel/TRANSLATION_SYSTEM.md, "Weblate setup"). This confirms its file mask,
base file, language filter and placeholder flag still describe the checked-in
locale files and agree with the prose in TRANSLATION_SYSTEM.md. No network.

Exit status: 0 = consistent, 1 = a finding.
"""

import fnmatch
import json
import re
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
COMPONENT = Path("translations/weblate/component.json")
DOC = Path("docs/devel/TRANSLATION_SYSTEM.md")

# Strings the placeholder flag must see as fields.
FIELD_SAMPLES = ["%d", "%s", "%.1f", "%1$s", "%%", "{}", "%ld", "%u"]


def check(root: Path) -> list:
    messages = []
    cfg = json.loads((root / COMPONENT).read_text(encoding="utf-8"))

    for field in ("vcs", "repo", "branch", "file_format", "filemask", "template",
                  "language_regex", "language_code_style", "check_flags"):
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


def main() -> int:
    messages = check(REPO_ROOT)
    for message in messages:
        print(f"❌ {message}")
    if not messages:
        print(f"✅ {COMPONENT} matches translations/ and {DOC.name}")
    return 1 if messages else 0


if __name__ == "__main__":
    sys.exit(main())
