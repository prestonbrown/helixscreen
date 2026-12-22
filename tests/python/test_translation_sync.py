#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for the translation sync tool in scripts/translations/: which strings
become keys, how they are written into the YAML files, and which keys are
reported or deleted as unused."""

import re
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).parent.parent.parent / "scripts"))

from translations.cli import run_coverage, run_obsolete, run_sync  # noqa: E402
from translations.extractor import (  # noqa: E402
    extract_strings_from_cpp,
    extract_strings_from_cpp_directory,
    extract_strings_from_directory,
    extract_strings_from_xml,
    extract_strings_with_locations,
)
from translations.obsolete import (  # noqa: E402
    delete_obsolete_keys,
    find_obsolete_keys,
    mark_obsolete_keys,
)


def _write(root, rel, text):
    path = root / rel
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")
    return path


def _xml(*elements):
    return '<?xml version="1.0"?>\n<component>\n' + "\n".join(elements) + "\n</component>\n"


def _files(root):
    return {p.relative_to(root).as_posix(): p.read_text(encoding="utf-8")
            for p in root.rglob("*.yml")}


@pytest.mark.parametrize("suffix, source, keys", [
    (".xml", '<text_body text="Print Files"/><view><view><text_heading text="Nested"/></view></view>',
     {"Print Files", "Nested"}),
    (".xml", '<setting_row label="Save" description="Save current settings"/>',
     {"Save", "Save current settings"}),
    (".xml", '<card title="Temperature" subtitle="Nozzle and bed"/>',
     {"Temperature", "Nozzle and bed"}),
    (".xml", '<a text="$label"/><a text="Hello $name"/><a text="Value: $count items"/>', set()),
    (".xml", '<a bind_text="status_text"/><a text="#icon_home"/>', set()),
    (".xml", '<a text=""/><a text="123"/><a text="100%"/>', set()),
    (".xml", '<a text="Save &amp; Exit"/><a text="Temperature: 200°C"/>',
     {"Save & Exit", "Temperature: 200°C"}),
    # A Title Case return in a header is as likely an identifier as a label.
    (".h", 'const char* f() { return "Some Status"; }', set()),
    (".h", 'const char* f() { return lv_tr("Wrong State"); }', {"Wrong State"}),
    (".cpp", 'const char* f() { return "Some Status"; }', {"Some Status"}),
    (".cpp", 'const char* log_name() const { return "Widget"; }', set()),
    (".cpp", 'helix::ui::tr_plural("1 day ago", "%lu days ago", n);\n'
             'ui::tr_plural(nullptr,\n  "{} critical issues", c);\n'
             'tr_plural_in("ru", "1 test-only", "%d test-only", n);',
     {"1 day ago", "%lu days ago", "{} critical issues"}),
])
def test_the_keys_a_source_yields(tmp_path, suffix, source, keys):
    path = _write(tmp_path, f"sample{suffix}", _xml(source) if suffix == ".xml" else source)
    extract = extract_strings_from_xml if suffix == ".xml" else extract_strings_from_cpp
    assert extract(path) == keys


def test_a_directory_is_scanned_into_subfolders_and_a_key_names_its_file(tmp_path):
    _write(tmp_path, "main.xml", _xml('<a text="Main"/>'))
    sub = _write(tmp_path, "sub/sub.xml", _xml('<a text="Subdir"/>'))
    assert extract_strings_from_directory(tmp_path, recursive=True) == {"Main", "Subdir"}
    found = extract_strings_with_locations(sub)
    assert {key: set(where) for key, where in found.items()} == {"Subdir": {("sub.xml", 3)}}


_DNT = "// i18n: do not translate"
_UNI = "// i18n: universal"


@pytest.mark.parametrize("source, keys", [
    (f'return "Marked"; {_DNT}\nreturn "Next Line";', {"Next Line"}),
    (f'{_DNT}\nlv_label_set_text(l, "Right Below");\nlv_label_set_text(l, "Two Below");', {"Two Below"}),
    (f'{_DNT}\n\nlv_label_set_text(l, "After Blank");', {"After Blank"}),
    ('return "Alpha Prod"; // i18n: Alpha is a product name, do not translate', set()),
    # An explicit lv_tr() wins over do-not-translate, which then documents a substring.
    (f'lv_tr("Please Translate"); {_DNT}', {"Please Translate"}),
    (f'return "Marked"; {_UNI}\nreturn "Next Line";', {"Next Line"}),
    (f'{_UNI}\nlv_label_set_text(l, "Right Below");\nlv_label_set_text(l, "Two Below");', {"Two Below"}),
    # universal means no key at all, lv_tr() included.
    (f'lv_tr("Marked"); {_UNI}\nlv_tr("Next Line");', {"Next Line"}),
    (f'{_UNI}\nlv_tr("Right Below");\nlv_tr("Two Below");', {"Two Below"}),
])
def test_which_marked_strings_are_still_keys(tmp_path, source, keys):
    assert extract_strings_from_cpp(_write(tmp_path, "sample.cpp", source + "\n")) == keys


# A folded value and a `? ` complex key: re-serializing the document would
# reflow both, so an insert has to splice lines.
_LONG = "A very long key that ruamel renders with complex question-mark notation because it is wide"
_EN = f"""locale: en
translations:
  Apple: Apple
  Banana entry whose value wraps for realism: Banana entry whose value wraps
    onto a second physical line
  ? {_LONG}
  : its rendered value
  Cherry: Cherry
  Only English: Only English
  Zebra: Zebra
"""
_DE = f"""locale: de
translations:
  Apple: Apfel
  Banana entry whose value wraps for realism: Banane
  ? {_LONG}
  : sein Wert
  Cherry: Kirsche
  Zebra: Zebra
"""


def _inserted(text, after):
    """`text` with each entry of `after` {line: [new lines]} spliced in behind it."""
    out = []
    for line in text.splitlines(keepends=True):
        out.append(line)
        out += [new + "\n" for new in after.get(line.rstrip("\n"), [])]
    return "".join(out)


def test_a_sync_adds_the_new_keys_and_leaves_every_other_byte(tmp_path):
    yaml_dir, xml_dir = tmp_path / "translations", tmp_path / "ui_xml"
    _write(yaml_dir, "en.yml", _EN)
    _write(yaml_dir, "de.yml", _DE)
    _write(xml_dir, "panel.xml", _xml('<a text="Apple"/>', '<a text="Blueberry"/>',
                                      '<a text="Failed: {}"/>'))
    src, include = tmp_path / "src", tmp_path / "include"
    _write(src, "a.cpp", 'lv_tr("Mango");\n')
    _write(include, "b.h", 'lv_tr("AAA First");\n')

    def sync(**kw):
        return run_sync(xml_dir, yaml_dir, cpp_dirs=[src, include], **{"dry_run": False, **kw})

    before = _files(yaml_dir)
    dry = sync(dry_run=True)
    assert dry.new_keys_found == 4 and _files(yaml_dir) == before
    assert dry.obsolete_keys_found > 0
    assert sync(dry_run=True, check_obsolete=False).obsolete_keys_found == 0

    sync()
    after = _files(yaml_dir)
    assert after["en.yml"] == _inserted(_EN, {
        "translations:": ["  AAA First: AAA First"],
        "  : its rendered value": ["  Blueberry: Blueberry"],
        "  Cherry: Cherry": ["  'Failed: {}': 'Failed: {}'", "  Mango: Mango"]})
    assert after["de.yml"] == _inserted(_DE, {
        "translations:": ["  AAA First: ''"],
        "  : sein Wert": ["  Blueberry: ''"],
        "  Cherry: Kirsche": ["  'Failed: {}': ''", "  Mango: ''", "  Only English: ''"]})
    stats = run_coverage(yaml_dir).stats
    assert stats["en"]["percentage"] == 100.0 and stats["de"]["percentage"] < 100.0

    assert sync().new_keys_found == 0
    assert _files(yaml_dir) == after

    _write(xml_dir, "more.xml", _xml('<a text="Nectarine"/>'))
    sync(with_sources=True)
    assert re.search(r"  # Source: more\.xml:3.*\n  Nectarine: Nectarine\n", _files(yaml_dir)["en.yml"])


def test_a_delete_takes_only_the_named_keys(tmp_path):
    # Entry spans overlap on the comment between two entries. Deleting 0h and 0m
    # must not take the live keys that follow.
    def locale(name, value):
        return (f"locale: {name}\ntranslations:\n"
                "  # Source: history_dashboard_panel.xml:83\n  0h: 0h\n"
                "  # Source: print_status_panel.xml:252\n  0m: 0m\n"
                "  0deg: 0deg\n"
                "  '%d dead': '%d x'\n"
                "  Dead entry whose value wraps: a value that wraps\n    onto a second line\n"
                "  # Source: live_panel.xml:7\n"
                f"  Live: {value}\n")

    def kept(name, value):
        return (f"locale: {name}\ntranslations:\n  0deg: 0deg\n"
                f"  # Source: live_panel.xml:7\n  Live: {value}\n")

    def plurals(*keys):
        return "locale: ru\ntranslations:\n" + "".join(
            f"  '{k}':\n    one: '{k} one'\n    few: '{k} few'\n" for k in keys)

    for name, value in (("en", "Live"), ("de", "Lebt"), ("ru", "Живой")):
        _write(tmp_path, f"{name}.yml", locale(name, value))
    _write(tmp_path, "plurals/ru.yml", plurals("%d dead", "%d kept"))
    dead = {"0h", "0m", "%d dead", "Dead entry whose value wraps"}

    before = _files(tmp_path)
    assert delete_obsolete_keys(tmp_path, dead, dry_run=True) == 12
    assert _files(tmp_path) == before

    assert delete_obsolete_keys(tmp_path, dead) == 12  # plural entries are not counted
    assert _files(tmp_path) == {
        "en.yml": kept("en", "Live"), "de.yml": kept("de", "Lebt"), "ru.yml": kept("ru", "Живой"),
        "plurals/ru.yml": plurals("%d kept")}
    assert delete_obsolete_keys(tmp_path, dead) == 0

    mark_obsolete_keys(tmp_path, {"0deg"})
    marked = _files(tmp_path)["de.yml"]
    assert "\n  0deg: '[DEPRECATED] 0deg'\n" in marked and marked.endswith("  Live: Lebt\n")


def _checkout(tmp_path, keys):
    """A miniature checkout whose en.yml holds `keys`; only "Used Key" is in its XML."""
    body = "".join(f'  "{k}": "{k}"\n' for k in keys)
    _write(tmp_path, "translations/en.yml", f"locale: en\ntranslations:\n{body}")
    _write(tmp_path, "ui_xml/panel.xml", _xml('<a text="Used Key"/>'))
    for sub in ("src", "include", "assets"):
        (tmp_path / sub).mkdir()
    return tmp_path / "ui_xml", tmp_path / "translations"


def test_only_keys_nothing_references_are_unused(tmp_path):
    used = ["Used Key", "Welcome to HelixScreen", "AI detection", "Nozzle:"]
    unused = ["Dead Key", "Switch Tests", "Up"]
    xml_dir, yaml_dir = _checkout(tmp_path, used + unused)
    # A tag looked up later, a tag stored as data, label text in a header.
    _write(tmp_path, "src/tour_steps.cpp", 'steps.push_back({"", "Welcome to HelixScreen"});\n')
    _write(tmp_path, "assets/printer_database.json", '{"label_tag": "AI detection"}\n')
    _write(tmp_path, "include/controls.h", 'constexpr const char* kNozzle = "Nozzle:";\n')
    # The generated packs list every key, a skip-file panel opts out, and a word
    # inside a comment or a longer literal is not a reference.
    _write(xml_dir, "translations/de.xml",
           '<translations><translation tag="Dead Key" de="Toter"/></translations>\n')
    _write(xml_dir, "test_panel.xml",
           '<!-- i18n: skip-file -->\n<component><a text="Switch Tests"/></component>\n')
    _write(tmp_path, "src/notes.cpp", '// Up is handled by the caller\nlog("Updating");\n')

    assert find_obsolete_keys(xml_dir, yaml_dir, cpp_dirs=[tmp_path / "src"],
                              repo_root=tmp_path) == set(unused)

    before = _files(yaml_dir)
    assert run_obsolete(xml_dir, yaml_dir, action="report").obsolete_keys >= set(unused)
    assert run_obsolete(xml_dir, yaml_dir, action="delete", dry_run=True).would_delete > 0
    assert _files(yaml_dir) == before


class TestObsoleteExtractedCache:
    def test_handing_over_the_extracted_keys_answers_like_a_rescan(self, tmp_path):
        # find_obsolete_keys(extracted=) is a cache. A repo_root that does not exist
        # switches the reference scan off, so the argument alone decides.
        xml_dir, yaml_dir = _checkout(tmp_path, ["Used Key", "From Cpp", "Obsolete Key"])
        src = tmp_path / "src"
        _write(src, "panel.cpp", 'lv_tr("From Cpp");\n')
        extracted = extract_strings_from_directory(xml_dir, recursive=True)
        extracted |= extract_strings_from_cpp_directory(src, recursive=True)

        def find(**kw):
            return find_obsolete_keys(xml_dir, yaml_dir, cpp_dirs=[src],
                                      repo_root=tmp_path / "not-a-checkout", **kw)

        assert find() == find(extracted=extracted) == {"Obsolete Key"}
