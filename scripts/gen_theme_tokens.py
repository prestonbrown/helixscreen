#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Generate src/generated/theme_token_table.cpp from ui_xml/*.xml.

Mirrors theme_token_scan.cpp's runtime scan exactly: top-level *.xml only
(no recursion), files sorted alphabetically, collecting the name=/value=
attributes of every <color>, <px> and <string> element at any depth,
last-wins on duplicate (type, name) across and within files.

Usage: gen_theme_tokens.py [--check]
  --check: regenerate to a string and exit 1 if the committed file differs.
"""
import os
import sys
import xml.parsers.expat as expat

UI_XML_DIR = "ui_xml"
OUT_PATH = "src/generated/theme_token_table.cpp"
TYPES = ("color", "px", "string")


def cstr(s: str) -> str:
    return '"' + s.replace("\\", "\\\\").replace('"', '\\"') + '"'


def top_level_files() -> list:
    """(path, bytes) for each top-level ui_xml/*.xml, sorted by file name."""
    names = sorted(
        f for f in os.listdir(UI_XML_DIR)
        if f.endswith(".xml") and os.path.isfile(os.path.join(UI_XML_DIR, f))
    )
    out = []
    for fname in names:
        path = os.path.join(UI_XML_DIR, fname)
        with open(path, "rb") as f:
            out.append((path, f.read()))
    return out


def collect(files=None) -> dict:
    """Tokens from `files`, (path, bytes) pairs in scan order; default the disk."""
    # Uses raw xml.parsers.expat (no namespace processing) rather than
    # xml.etree.ElementTree, matching theme_token_scan.cpp's own
    # XML_ParserCreate(nullptr) exactly. ui_xml/*.xml uses colon-suffixed
    # pseudo-attributes for state variants (e.g. style_text_color:checked)
    # which ElementTree's namespace-aware parser rejects as an
    # "unbound prefix" — plain expat treats the colon as a literal
    # character, same as the C++ scanner.
    tokens = {}  # (type, name) -> value, insertion order preserved
    if files is None:
        files = top_level_files()
    for path, content in files:
        if not content:
            continue

        def start_element(name, attrs, _tokens=tokens):
            if name not in TYPES:
                return
            name_attr = attrs.get("name")
            value_attr = attrs.get("value")
            if name_attr is not None and value_attr is not None:
                _tokens[(name, name_attr)] = value_attr

        parser = expat.ParserCreate()
        parser.StartElementHandler = start_element
        try:
            parser.Parse(content, True)
        except expat.ExpatError as e:
            # Runtime scanner keeps partial results on parse errors; a
            # lint-clean tree should never hit this. Fail loudly instead.
            print(f"error: {path}: {e}", file=sys.stderr)
            sys.exit(1)
    return tokens


# TokenEntry's field widths (include/theme_token_table.h).
NAME_OFFSET_LIMIT = 1 << 16
VALUE_OFFSET_LIMIT = 1 << 14


def render(tokens: dict) -> str:
    """The table as packed offsets into two NUL-separated string blobs.

    Every name is unique, so names are laid out in table order. Values repeat
    (a few hundred distinct across ~1,800 tokens) and are stored once each.
    """
    names, values = [], {}
    name_size = 0
    entries = []
    for (t, name), value in tokens.items():
        if value not in values:
            values[value] = sum(len(v.encode()) + 1 for v in values)
        entries.append((name_size, values[value], TYPES.index(t), t, name, value))
        names.append(name)
        name_size += len(name.encode()) + 1
    value_size = sum(len(v.encode()) + 1 for v in values)
    if name_size > NAME_OFFSET_LIMIT or value_size > VALUE_OFFSET_LIMIT:
        print(f"error: token names {name_size} B (limit {NAME_OFFSET_LIMIT}) or values "
              f"{value_size} B (limit {VALUE_OFFSET_LIMIT}) outgrow TokenEntry's offsets; "
              "widen them in include/theme_token_table.h", file=sys.stderr)
        sys.exit(1)

    lines = [
        "// SPDX-License-Identifier: GPL-3.0-or-later",
        "// GENERATED FILE — DO NOT EDIT. Regenerate with: make regen-tokens",
        "// Source of truth: ui_xml/*.xml (top level, sorted, last-wins).",
        "// Parity-gated against the runtime scanner by test_theme_token_table.cpp.",
        '#include "theme_token_table.h"',
        "",
        "namespace helix::theme_tokens {",
        "",
        "const char k_token_names[] =",
    ]
    lines += [f'    {cstr(n)[:-1]}\\0"' for n in names]
    lines[-1] += ";"
    lines += ["", "const char k_token_values[] ="]
    lines += [f'    {cstr(v)[:-1]}\\0"' for v in values]
    lines[-1] += ";"
    lines += ["", "const TokenEntry k_token_table[] = {"]
    for name_off, value_off, type_idx, t, name, value in entries:
        lines.append(f"    {{{name_off}, {value_off}, {type_idx}}}, // {t} {name}")
    lines += [
        "};",
        "",
        "const size_t k_token_table_count = sizeof(k_token_table) / sizeof(k_token_table[0]);",
        "",
        "} // namespace helix::theme_tokens",
        "",
    ]
    return "\n".join(lines)


def main() -> int:
    if not os.path.isdir(UI_XML_DIR):
        print("error: run from the repo root (ui_xml/ not found)", file=sys.stderr)
        return 1
    content = render(collect())
    if "--check" in sys.argv:
        try:
            with open(OUT_PATH) as f:
                if f.read() == content:
                    print("token table is up to date")
                    return 0
        except FileNotFoundError:
            pass
        print(f"STALE: {OUT_PATH} — run 'make regen-tokens'", file=sys.stderr)
        return 1
    os.makedirs(os.path.dirname(OUT_PATH), exist_ok=True)
    with open(OUT_PATH, "w") as f:
        f.write(content)
    print(f"wrote {OUT_PATH}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
