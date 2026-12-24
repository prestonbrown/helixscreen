#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The ESP32 firmware's compact translation packs (scripts/compact_translation_pack.py).

tests/fixtures/compact_translation/ holds two XML packs and the compact packs
the encoder writes from them. The C++ loader's test ([compact_pack]) reads the
same compact files, so the two sides agree on the format through them.
"""

import shutil
import sys
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
sys.path.insert(0, str(REPO_ROOT / "scripts"))

import compact_translation_pack as ctp  # noqa: E402

FIXTURES = REPO_ROOT / "tests" / "fixtures" / "compact_translation"


def _fixture_xml():
    return {lang: FIXTURES / f"{lang}.xml" for lang in ("qv", "qx", "qy")}


def test_encoder_writes_the_committed_fixture(tmp_path):
    ctp.write_packs(_fixture_xml(), tmp_path)
    for name in (ctp.KEYS_FILE, ctp.own_keys_file("qv"), "qv.hxtr", "qx.hxtr", "qy.hxtr"):
        assert (tmp_path / name).read_bytes() == (FIXTURES / name).read_bytes(), name


def test_xml_pack_reads_as_expat_does_and_skips_tags_without_a_value():
    pack = ctp.read_xml_pack(FIXTURES / "qx.xml")
    assert pack['"%s" failed to load'] == '"%s" ne se charge pas'
    assert pack["Line one\nline two"] == "Ligne un\nligne deux"
    assert pack["buffer|Neutral"] == "Neutre"
    assert "Untranslated here" not in pack


def test_a_sparse_language_has_a_key_table_of_its_own(tmp_path):
    """A language translating under half the keys (en-GB) must not need the
    shared key table, which would cost more than its own strings."""
    ctp.write_packs(_fixture_xml(), tmp_path)
    own_keys = (tmp_path / ctp.own_keys_file("qv")).read_bytes()
    assert ctp.decode(own_keys, (tmp_path / "qv.hxtr").read_bytes()) == {"Cancel": "Cancel (qv)"}
    assert not (tmp_path / ctp.own_keys_file("qx")).exists()
    assert not (tmp_path / ctp.own_keys_file("qy")).exists()


@pytest.mark.parametrize("damage", ["truncate", "flip", "magic", "extra", "other keys"])
def test_a_damaged_value_table_does_not_decode(damage):
    keys = (FIXTURES / ctp.KEYS_FILE).read_bytes()
    values = bytearray((FIXTURES / "qx.hxtr").read_bytes())
    match = None
    if damage == "truncate":
        values = values[:-5]
    elif damage == "flip":
        values[ctp.HEADER.size + 3] ^= 0x20
    elif damage == "magic":
        values[0:4] = ctp.KEYS_MAGIC
    elif damage == "extra":
        values += b"x\0"
    else:
        keys, _ = ctp.encode({"qx": {"Something else": "Autre chose"}})
        match = "another key table"
    with pytest.raises(ctp.PackError, match=match):
        ctp.decode(keys, bytes(values))


def test_every_shipped_pack_round_trips(tmp_path):
    """The real packs carry nothing the format cannot hold (a NUL, an empty tag)."""
    src = REPO_ROOT / "ui_xml" / "translations"
    langs = {p.stem: p for p in sorted(src.glob("*.xml"))
             if p.name not in ("translations.xml", "en.xml")}
    assert langs, "no translation packs found"
    ctp.write_packs(langs, tmp_path)


def _translations_dir(tmp_path):
    """A ui_xml/translations/ copy: two shipped packs, a sparse one, and the two
    files no locale loads (the merged catalogue and the identity pack)."""
    d = tmp_path / "translations"
    d.mkdir()
    for lang in ("qv", "qx", "qy"):
        shutil.copy(FIXTURES / f"{lang}.xml", d)
    (d / "en.xml").write_text('<translations languages="en">'
                              '<translation tag="Cancel" en="Cancel"/></translations>',
                              encoding="utf-8")
    (d / "translations.xml").write_text('<translations languages="en qx">'
                                        '<translation tag="Cancel" en="Cancel" qx="Annuler"/>'
                                        '</translations>', encoding="utf-8")
    yaml = tmp_path / "yaml"
    yaml.mkdir()
    for lang in ("en", "qv", "qx", "qy"):
        (yaml / f"{lang}.yml").write_text(f"locale: {lang}\n", encoding="utf-8")
    return d


def _cli(tmp_path, *args):
    return ctp.main([*args, "--yaml-dir", str(tmp_path / "yaml")])


def _hxtr_names(d):
    return sorted(p.name for p in d.glob("*" + ctp.EXTENSION))


def test_write_dir_keeps_one_pack_per_loaded_language(tmp_path):
    d = _translations_dir(tmp_path)
    ctp.write_dir(d)
    assert _hxtr_names(d) == sorted([ctp.KEYS_FILE, ctp.own_keys_file("qv"),
                                     "qv.hxtr", "qx.hxtr", "qy.hxtr"])
    assert ctp.check_dir(d, d) == []
    # Without --yaml-dir the repository's languages are expected, not these.
    assert ctp.main(["check", str(d), str(d)]) == 1
    (d / "qy.xml").unlink()
    ctp.write_dir(d)
    assert "qy.hxtr" not in _hxtr_names(d)


def _other_keys(d):
    keys, _ = ctp.encode({"zz": {"Something else": "Autre chose"}})
    (d / ctp.KEYS_FILE).write_bytes(keys)


def _edit_xml(d):
    xml = d / "qy.xml"
    xml.write_text(xml.read_text(encoding="utf-8").replace("Abbrechen", "Abbruch"),
                   encoding="utf-8")


@pytest.mark.parametrize("damage, named", [
    (lambda d: (d / "qv.hxtr").unlink(), ["qv"]),
    (_edit_xml, ["qy"]),
    (_other_keys, ["qx", "qy"]),
    (lambda d: shutil.copy(d / "qx.hxtr", d / "qz.hxtr"), ["qz"]),
    # The expected languages come from translations/*.yml, not from the XML present.
    (lambda d: [(d / n).unlink() for n in ("qy.xml", "qy.hxtr")], ["qy"]),
], ids=["no pack", "stale pack", "other key table", "no xml", "language gone"])
def test_check_names_the_damaged_language(tmp_path, capsys, damage, named):
    d = _translations_dir(tmp_path)
    assert ctp.main(["write", str(d)]) == 0
    assert _cli(tmp_path, "check", str(d), str(d)) == 0
    damage(d)
    capsys.readouterr()
    assert _cli(tmp_path, "check", str(d), str(d)) == 1
    said = "".join(capsys.readouterr())
    assert all(lang in said for lang in named), said


def _staged_copy(tmp_path, src):
    staged = tmp_path / "staged" / "ui_xml" / "translations"
    shutil.copytree(src, staged)
    return staged


def test_ship_leaves_the_packs_and_no_translation_xml(tmp_path):
    src = _translations_dir(tmp_path)
    ctp.write_dir(src)
    staged = _staged_copy(tmp_path, src)
    assert _cli(tmp_path, "ship", str(src), str(staged)) == 0
    assert sorted(p.name for p in staged.iterdir()) == _hxtr_names(src)


def test_ship_refuses_a_staged_tree_missing_a_pack_and_leaves_it_as_is(tmp_path):
    src = _translations_dir(tmp_path)
    ctp.write_dir(src)
    staged = _staged_copy(tmp_path, src)
    (staged / "qy.hxtr").unlink()
    assert _cli(tmp_path, "ship", str(src), str(staged)) == 1
    assert (staged / "qy.xml").exists()
