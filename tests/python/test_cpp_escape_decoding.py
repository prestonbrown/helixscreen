# SPDX-License-Identifier: GPL-3.0-or-later
"""C hex-escape decoding in extracted translation keys.

A C++ source literal is what the extractor sees, but the runtime lookup key is
what the *compiler* produces. `"\\xc2\\xb0"` in source is two raw bytes that
together form U+00B0, so the extracted key must be the degree sign, not the
eight characters of the escape sequence.
"""

import sys
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "scripts"))

from translations.extractor import (  # noqa: E402
    decode_c_escapes,
    extract_strings_from_cpp,
    resolve_cpp_literal_run,
)


# --- decode_c_escapes(): one literal token -----------------------------------


@pytest.mark.parametrize("literal, decoded", [
    (r"%d\xc2\xb0", "%d°"),
    (r"%d\xC2\xB0", "%d°"),
    (r"a \xe2\x80\x94 b", "a — b"),
    (r"a\tb\rc\nd", "a\tb\rc\nd"),
    (r'tap \"Check Again\"', 'tap "Check Again"'),
    (r"a\\b", "a\\b"),
    (r"\\xc2", "\\xc2"),  # a literal backslash, then plain text
    (r"freq \u2014 matched", "freq — matched"),
    (r"\101\102", "AB"),
    ("Heating to 200°C", "Heating to 200°C"),
    # Ill-formed literals come back unchanged, so the gates can see them.
    (r"bad \xc2 tail", r"bad \xc2 tail"),
    (r"trailing \x", r"trailing \x"),
    (r"%d\xB0C", r"%d\xB0C"),
    ("ends with \\", "ends with \\"),
])
def test_one_literal_decodes_to_what_the_compiler_makes(literal, decoded):
    assert decode_c_escapes(literal) == decoded


# --- resolve_cpp_literal_run(): adjacent literals -----------------------------
#
# C++ resolves escapes per literal TOKEN, to bytes, and only then concatenates.
# That ordering is why "Heating to %d\xC2\xB0" "C" compiles: the hex escape
# stops at the closing quote instead of swallowing the following C as a third
# hex digit.


def test_run_resolves_each_token_before_joining():
    run = '"Heating to %d\\xC2\\xB0"\n  "C... %.0f\\xC2\\xB0"\n  "C"'
    assert resolve_cpp_literal_run(run) == "Heating to %d°C... %.0f°C"


def test_run_joins_a_utf8_character_split_across_tokens():
    # Byte-level concatenation: neither token is valid UTF-8 alone.
    run = '"\\xe2\\x80" "\\x94"'
    assert resolve_cpp_literal_run(run) == "—"
    assert resolve_cpp_literal_run(r'"a\nb"') == "a\nb"


# --- end-to-end through the C++ extractor ------------------------------------


def _extract(tmp_path, source: str):
    f = tmp_path / "sample.cpp"
    f.write_text(source, encoding="utf-8")
    return extract_strings_from_cpp(f)


def test_lv_tr_keys_are_what_the_compiler_makes(tmp_path):
    # Adjacent literals join, so a hex escape cannot swallow the next 'C'.
    src = r'''
        lv_tr("Chamber at %d\xC2\xB0 now");
        lv_tr("Heating to %d\xC2\xB0"
              "C... %.0f\xC2\xB0"
              "C");
        lv_tr("point %1$d \xe2\x80\x94 touch");
        lv_tr("Moonraker restarting...\nWaiting");
        lv_tr("tap \"Check Again\"");
        lv_tr("freq \u2014 matched");
    '''
    assert _extract(tmp_path, src) == {
        "Chamber at %d° now",
        "Heating to %d°C... %.0f°C",
        "point %1$d — touch",
        "Moonraker restarting...\nWaiting",
        'tap "Check Again"',
        "freq — matched",
    }


# --- round trip: compiler key -> XML pack -> expat --------------------------
#
# The bug this guards: XML attribute-value normalization (XML 1.0 s3.3.3)
# collapses a LITERAL newline in an attribute value to a space, so a key holding
# a real newline only survives if the generator emits a numeric character
# reference. helix-xml parses the packs with expat
# (lib/helix-xml/src/xml/lv_xml_translation.c), and xml.parsers.expat is the
# same library, so this exercises the real normalization rather than an
# assumption about it.


def _expat_attr(doc: str, attr: str = "tag") -> str:
    import xml.parsers.expat

    seen = {}
    parser = xml.parsers.expat.ParserCreate()
    parser.StartElementHandler = lambda name, attrs: seen.update(attrs)
    parser.Parse(doc, True)
    return seen[attr]


def _escape_xml_attr(text: str) -> str:
    import importlib.util

    path = REPO_ROOT / "scripts" / "generate_translations.py"
    spec = importlib.util.spec_from_file_location("_gen_trans", path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod.escape_xml_attr(text)


ROUND_TRIP_KEYS = [
    "Moonraker restarting...\nWaiting for reconnection...",
    "No changes selected.\n\nClick Cancel to close.",
    'Install the plugin via SSH,\nthen tap "Check Again".',
    "Testing rotation: %d° (%d/%d)",
    "freq — matched frequencies",
    "a\tb",
    "plain ascii key",
    "ampersand & angle < > quote \" apostrophe '",
]


def test_keys_survive_the_xml_pack_round_trip():
    for key in ROUND_TRIP_KEYS:
        doc = f'<translation tag="{_escape_xml_attr(key)}"/>'
        assert _expat_attr(doc) == key, f"round trip lost data for {key!r}"


# --- the raw-hex-escape regression guard -------------------------------------


def _load_gate():
    import importlib.util

    path = REPO_ROOT / "scripts" / "check_translation_format_specifiers.py"
    spec = importlib.util.spec_from_file_location("_fmt_gate", path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _write_locale(tmp_path, locale: str, translations: dict):
    import yaml

    body = {"locale": locale, "translations": translations}
    (tmp_path / f"{locale}.yml").write_text(
        yaml.safe_dump(body, allow_unicode=True), encoding="utf-8"
    )


@pytest.mark.parametrize("key, value, flagged", [
    (r"Rotation: %d\xc2\xb0", "Drehung: %d°", ["key"]),
    ("Rotation: %d°", r"Rotation : %d\xc2\xb0", ["value"]),
    (r"Game Over!\nScore", "Fine partita", ["key"]),
    (r'tap \"Check Again\"', "toque", ["key"]),
    (r"tab\there", "tabulacao", ["key"]),
    (r"dash \u2014 here", "traco", ["key"]),
    ("Line one\nLine two", "Linea uno\nLinea dos", []),
    ('tap "Check Again"', 'toque "Comprobar"', []),
])
def test_gate_flags_a_surviving_c_escape(tmp_path, key, value, flagged):
    _write_locale(tmp_path, "de", {key: value})
    problems = _load_gate().check_unresolved_escapes(tmp_path)
    assert [(loc, kind) for loc, kind, _ in problems] == [("de", k) for k in flagged]


def test_shipped_locales_carry_no_unresolved_escapes():
    # End-to-end on the real translation set: the field bug was a key that could
    # never match its runtime lookup.
    gate = _load_gate()
    assert gate.check_unresolved_escapes(gate.TRANS_DIR) == []


# --- acceptance: every lv_tr() key in src/ exists as a tag in en.xml ---------


def test_every_lv_tr_key_in_src_resolves_to_a_pack_tag():
    import xml.parsers.expat

    sys.path.insert(0, str(REPO_ROOT / "scripts"))
    from translations.extractor import LV_TR_RUN_RE, resolve_cpp_literal_run

    tags = set()
    parser = xml.parsers.expat.ParserCreate()
    parser.StartElementHandler = lambda n, a: (
        tags.add(a["tag"]) if n == "translation" and "tag" in a else None
    )
    parser.Parse((REPO_ROOT / "ui_xml/translations/en.xml").read_bytes(), True)

    misses = {}
    for path in sorted((REPO_ROOT / "src").rglob("*")):
        if path.suffix not in {".cpp", ".h", ".hpp"} or "generated" in str(path):
            continue
        text = path.read_text(encoding="utf-8", errors="replace")
        for m in LV_TR_RUN_RE.finditer(text):
            key = resolve_cpp_literal_run(m.group(1))
            if key and key.strip() and key not in tags:
                misses.setdefault(key, f"{path}:{text[:m.start()].count(chr(10)) + 1}")
    assert not misses, "lv_tr() keys with no tag in en.xml:\n" + "\n".join(
        f"  {k!r}  ({site})" for k, site in sorted(misses.items())
    )


def test_tr_noop_marks_a_format_string_like_lv_tr_does(tmp_path):
    # A bare "%dh %dm" is skipped as a format string, but TR_NOOP() is an
    # explicit mark, so it becomes a key the same as lv_tr() would make it.
    src = 'snprintf(buf, n, tr(TR_NOOP("%dh %dm")), h, m);\nconst char* s = "%dh %dm";'
    assert _extract(tmp_path, src) == {"%dh %dm"}
    assert _extract(tmp_path, 'const char* s = "%dh %dm";') == set()
