#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Keep translations/*.yml in the shape Weblate reads and writes.

Weblate edits the locale files through translate-toolkit's YAML format, which
re-serializes a whole file on every commit (docs/devel/TRANSLATION_SYSTEM.md,
"Weblate"). Three properties keep that safe, and this gate checks each one:

1. Shape. Every file is byte-identical to canonical_text() of itself, which is
   what Weblate writes. A file in any other shape is reflowed wholesale by the
   next Weblate commit, burying the translator's change in hundreds of
   unrelated lines. ``--fix`` rewrites the files into that shape.
2. Locale field. ``locale:`` equals the file name. Weblate shows the field as an
   ordinary string, and translation-sync decides from it whether a new key gets
   its English text or a blank.
3. Plural forms. Weblate's YAML format reads a mapping value (``one:``/``few:``/
   ``other:``) as one unit per category, none of which matches the flat English
   source, so any write of that string replaces the mapping with ''. A locale
   file therefore holds only flat strings, and a count string's other forms live
   in plurals/<locale>.yml, which Weblate's file mask never reaches
   (translations/plural_forms.py). A mapping in a locale file fails, and
   ``--fix`` moves it out; a plural file entry must name a key its locale file
   has and categories other than ``other``. Measured against the branch's fork
   point (scripts/diff_base.py), a key that had plural forms and still exists
   but lost them fails.

Exit status: 0 = all good, 1 = a finding, 2 = usage error.
"""

import argparse
import os
import subprocess
import sys
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(Path(__file__).resolve().parent))

from translations.plural_forms import (  # noqa: E402
    plural_dir,
    plural_file,
    plural_file_findings,
    split_plural_entries,
)
from translations.yaml_manager import canonical_text, get_yaml_instance  # noqa: E402

try:
    import yaml as pyyaml
except ImportError:  # the gate runs from .venv, which always has it
    pyyaml = None


def _safe_load(text: str):
    loader = getattr(pyyaml, "CSafeLoader", pyyaml.SafeLoader)
    return pyyaml.load(text, Loader=loader) or {}


def _label(path: Path) -> str:
    """The file's name as messages show it: ``ru.yml`` or ``plurals/ru.yml``."""
    return f"{path.parent.name}/{path.name}" if path.parent.name == "plurals" else path.name


def _shape_finding(path_str: str):
    """(path, canonical text) when the file is not in Weblate's shape, else None."""
    path = Path(path_str)
    text = path.read_text(encoding="utf-8")
    canon = canonical_text(text)
    return None if canon == text else (path_str, canon)


def first_difference(text: str, canon: str) -> int:
    """1-based number of the first line where ``text`` and ``canon`` differ."""
    a, b = text.splitlines(), canon.splitlines()
    for i, (x, y) in enumerate(zip(a, b)):
        if x != y:
            return i + 1
    return min(len(a), len(b)) + 1


def check_shape(files, fix: bool) -> list:
    """Messages for files not in canonical shape; rewrites them when ``fix``."""
    if not files:
        return []
    workers = min(len(files), os.cpu_count() or 1)
    with ProcessPoolExecutor(max_workers=workers) as pool:
        findings = [f for f in pool.map(_shape_finding, [str(p) for p in files]) if f]
    messages = []
    for path_str, canon in findings:
        path = Path(path_str)
        if fix:
            path.write_text(canon, encoding="utf-8")
            print(f"rewrote {_label(path)} in Weblate's shape")
            continue
        line = first_difference(path.read_text(encoding="utf-8"), canon)
        messages.append(
            f"{_label(path)}:{line}: not in the shape Weblate writes (first difference "
            f"here); its next commit would reflow this file"
        )
    return messages


def check_locale_field(files) -> list:
    messages = []
    for path in files:
        data = _safe_load(path.read_text(encoding="utf-8"))
        locale = data.get("locale")
        if locale != path.stem:
            messages.append(
                f"{_label(path)}: locale is {locale!r}, but the file name says "
                f"{path.stem!r}; restore 'locale: {path.stem}'"
            )
    return messages


def _git(root: Path, *args) -> subprocess.CompletedProcess:
    return subprocess.run(
        ["git", *args], cwd=root, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        text=True, encoding="utf-8", errors="replace",
    )


def _translations(text: str) -> dict:
    return _safe_load(text).get("translations") or {}


def plural_mappings(files) -> list:
    """Messages for each locale file value that is a mapping."""
    messages = []
    for path in files:
        for key, value in _translations(path.read_text(encoding="utf-8")).items():
            if isinstance(value, dict):
                messages.append(
                    f"{path.name}: {key!r} is a plural mapping; Weblate cannot keep one in "
                    f"a locale file. Run make translation-normalize to move its forms to "
                    f"plurals/{path.name}"
                )
    return messages


def check_plural_files(files, plural_files) -> list:
    """Messages for plural files that do not fit their locale file."""
    locales = {p.stem: p for p in files}
    messages = []
    for path in plural_files:
        main = locales.get(path.stem)
        if main is None:
            messages.append(f"plurals/{path.name}: there is no {path.name} for it to extend")
            continue
        messages += plural_file_findings(
            path.stem, _translations(path.read_text(encoding="utf-8")),
            _translations(main.read_text(encoding="utf-8")))
    return messages


def split_plural_files(files) -> None:
    """Move every mapping out of each locale file into its plural file."""
    yaml = get_yaml_instance()
    for path in files:
        data = yaml.load(path.read_text(encoding="utf-8"))
        translations = (data or {}).get("translations")
        if not translations:
            continue
        taken = split_plural_entries(translations)
        if not taken:
            continue
        target = plural_file(path.parent, path.stem)
        if target.is_file():
            forms_doc = yaml.load(target.read_text(encoding="utf-8"))
        else:
            forms_doc = {"locale": path.stem, "translations": {}}
        forms = dict(forms_doc.get("translations") or {})
        forms.update(taken)
        order = list(translations)
        forms_doc["translations"] = {
            k: forms[k] for k in sorted(forms, key=lambda k: order.index(k) if k in order else len(order))
        }
        target.parent.mkdir(exist_ok=True)
        with open(target, "w", encoding="utf-8") as out:
            yaml.dump(forms_doc, out)
        with open(path, "w", encoding="utf-8") as out:
            yaml.dump(data, out)
        print(f"moved {len(taken)} plural mapping(s) from {path.name} to plurals/{path.name}")


def _forms_at(root: Path, base: str, rel: str) -> dict:
    """{key: plural forms} a locale had at ``base``: its plural file's entries, plus
    any mapping its locale file still held then."""
    forms = {}
    main = _git(root, "show", f"{base}:{rel}")
    if main.returncode == 0:
        forms.update({k: v for k, v in _translations(main.stdout).items() if isinstance(v, dict)})
    side = _git(root, "show", f"{base}:{Path(rel).parent.as_posix()}/plurals/{Path(rel).name}")
    if side.returncode == 0:
        forms.update(_translations(side.stdout))
    return forms


def lost_plurals(base_forms: dict, forms: dict, translations: dict) -> list:
    """Keys that had plural forms, are still translated, and have none now."""
    return sorted(
        key for key in base_forms
        if key in translations and not isinstance(translations[key], dict) and key not in forms
    )


def check_plurals(files, root: Path, base: str) -> list:
    messages = []
    for path in files:
        rel = path.resolve().relative_to(root.resolve()).as_posix()
        side = plural_file(path.parent, path.stem)
        forms = _translations(side.read_text(encoding="utf-8")) if side.is_file() else {}
        translations = _translations(path.read_text(encoding="utf-8"))
        for key in lost_plurals(_forms_at(root, base, rel), forms, translations):
            messages.append(
                f"{path.name}: {key!r} lost its plural forms. Restore them in "
                f"plurals/{path.name} from {base[:12]}"
            )
    return messages


def resolve_base(root: Path, explicit: str):
    """(base, why) via scripts/diff_base.py, or (None, why) when there is none."""
    from diff_base import resolve_base as diff_resolve_base

    base, why = diff_resolve_base(root, None if explicit == "auto" else explicit)
    if _git(root, "rev-parse", "--verify", "--quiet", f"{base}^{{commit}}").returncode != 0:
        return None, f"{base} does not resolve"
    return base, why


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--dir", type=Path, default=REPO_ROOT / "translations",
                    help="locale directory (default: translations/)")
    ap.add_argument("--root", type=Path, default=REPO_ROOT,
                    help="git work tree the plural check reads the base from")
    ap.add_argument("--base", default="auto",
                    help="REV the plural check compares against; 'auto' = the fork "
                         "point scripts/diff_base.py picks; 'none' skips the check")
    ap.add_argument("--fix", action="store_true",
                    help="move plural mappings to the plural files, and rewrite files "
                         "that are not in Weblate's shape")
    args = ap.parse_args(argv)

    if pyyaml is None:
        print("check_translation_files.py needs PyYAML; run it with .venv/bin/python")
        return 2

    files = sorted(args.dir.glob("*.yml"))
    if not files:
        print(f"no locale files in {args.dir}")
        return 2

    plural_files = sorted(plural_dir(args.dir).glob("*.yml"))
    if args.fix:
        split_plural_files(files)
        plural_files = sorted(plural_dir(args.dir).glob("*.yml"))

    messages = plural_mappings(files)
    messages += check_shape(files + plural_files, args.fix)
    messages += check_locale_field(files + plural_files)
    messages += check_plural_files(files, plural_files)
    if args.base != "none":
        base, why = resolve_base(args.root, args.base)
        if base is None:
            print(f"plural check skipped: {why}")
        else:
            messages += check_plurals(files, args.root, base)

    for message in messages:
        print(f"❌ {message}")
    return 1 if messages else 0


if __name__ == "__main__":
    sys.exit(main())
