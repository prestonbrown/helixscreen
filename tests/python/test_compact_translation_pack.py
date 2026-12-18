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


def test_keys_are_shared_and_a_missing_value_stays_missing():
    keys, values = ctp.encode({"qx": ctp.read_xml_pack(FIXTURES / "qx.xml"),
                               "qy": ctp.read_xml_pack(FIXTURES / "qy.xml")})
    qx = ctp.decode(keys, values["qx"])
    qy = ctp.decode(keys, values["qy"])
    assert "Only in qy" not in qx and "Untranslated here" not in qx
    assert qy == {"Cancel": "Abbrechen", "Only in qy": "Nur in qy",
                  "Untranslated here": "Hier übersetzt", "buffer|Neutral": "Neutral"}


def test_a_sparse_language_has_a_key_table_of_its_own(tmp_path):
    """A language translating under half the keys (en-GB) must not need the
    shared key table, which would cost more than its own strings."""
    ctp.write_packs(_fixture_xml(), tmp_path)
    own_keys = (tmp_path / ctp.own_keys_file("qv")).read_bytes()
    assert ctp.decode(own_keys, (tmp_path / "qv.hxtr").read_bytes()) == {"Cancel": "Cancel (qv)"}
    assert not (tmp_path / ctp.own_keys_file("qx")).exists()
    assert not (tmp_path / ctp.own_keys_file("qy")).exists()


@pytest.mark.parametrize("damage", ["truncate", "flip", "magic", "extra"])
def test_a_damaged_value_table_does_not_decode(damage):
    keys = (FIXTURES / ctp.KEYS_FILE).read_bytes()
    values = bytearray((FIXTURES / "qx.hxtr").read_bytes())
    if damage == "truncate":
        values = values[:-5]
    elif damage == "flip":
        values[ctp.HEADER.size + 3] ^= 0x20
    elif damage == "magic":
        values[0:4] = ctp.KEYS_MAGIC
    else:
        values += b"x\0"
    with pytest.raises(ctp.PackError):
        ctp.decode(keys, bytes(values))


def test_a_value_table_for_another_key_table_does_not_decode():
    other_keys, _ = ctp.encode({"qx": {"Something else": "Autre chose"}})
    with pytest.raises(ctp.PackError, match="another key table"):
        ctp.decode(other_keys, (FIXTURES / "qx.hxtr").read_bytes())


def test_a_string_with_a_nul_is_refused():
    with pytest.raises(ctp.PackError):
        ctp.encode({"qx": {"a\0b": "x"}})


def test_a_pack_with_more_than_one_language_is_refused(tmp_path):
    p = tmp_path / "two.xml"
    p.write_text('<translations languages="de fr"/>', encoding="utf-8")
    with pytest.raises(ctp.PackError):
        ctp.read_xml_pack(p)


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


def test_write_dir_packs_each_loaded_language_beside_its_xml(tmp_path):
    d = _translations_dir(tmp_path)
    ctp.write_dir(d)
    assert _hxtr_names(d) == sorted([ctp.KEYS_FILE, ctp.own_keys_file("qv"),
                                     "qv.hxtr", "qx.hxtr", "qy.hxtr"])
    assert ctp.check_dir(d, d) == []


def test_write_dir_removes_the_pack_of_a_language_whose_xml_is_gone(tmp_path):
    d = _translations_dir(tmp_path)
    ctp.write_dir(d)
    (d / "qy.xml").unlink()
    ctp.write_dir(d)
    assert "qy.hxtr" not in _hxtr_names(d)


def test_check_dir_names_a_language_without_a_pack(tmp_path):
    d = _translations_dir(tmp_path)
    ctp.write_dir(d)
    (d / "qx.hxtr").unlink()
    problems = ctp.check_dir(d, d)
    assert len(problems) == 1 and "qx" in problems[0]


def test_check_dir_names_a_pack_older_than_its_xml(tmp_path):
    d = _translations_dir(tmp_path)
    ctp.write_dir(d)
    xml = d / "qy.xml"
    xml.write_text(xml.read_text(encoding="utf-8").replace("Abbrechen", "Abbruch"),
                   encoding="utf-8")
    problems = ctp.check_dir(d, d)
    assert len(problems) == 1 and "qy" in problems[0]


def test_check_dir_names_a_pack_paired_with_another_key_table(tmp_path):
    d = _translations_dir(tmp_path)
    ctp.write_dir(d)
    other_keys, _ = ctp.encode({"zz": {"Something else": "Autre chose"}})
    (d / ctp.KEYS_FILE).write_bytes(other_keys)
    problems = ctp.check_dir(d, d)
    assert sorted(p.split(":")[0] for p in problems) == ["qx", "qy"]


def test_check_dir_names_a_pack_with_no_xml_behind_it(tmp_path):
    d = _translations_dir(tmp_path)
    ctp.write_dir(d)
    shutil.copy(d / "qx.hxtr", d / "qz.hxtr")
    problems = ctp.check_dir(d, d)
    assert len(problems) == 1 and "qz" in problems[0]


def test_cli_check_exits_nonzero_on_a_missing_pack(tmp_path):
    d = _translations_dir(tmp_path)
    assert ctp.main(["write", str(d)]) == 0
    assert _cli(tmp_path, "check", str(d), str(d)) == 0
    (d / "qv.hxtr").unlink()
    assert _cli(tmp_path, "check", str(d), str(d)) == 1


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


def test_check_names_a_language_whose_xml_is_missing_along_with_its_pack(tmp_path):
    """The languages expected come from translations/*.yml, not from the XML
    present, so a pack set missing a whole language still fails."""
    d = _translations_dir(tmp_path)
    ctp.write_dir(d)
    (d / "qy.xml").unlink()
    (d / "qy.hxtr").unlink()
    assert _cli(tmp_path, "check", str(d), str(d)) == 1
    problems = ctp.check_dir(d, d, expected=["qv", "qx", "qy"])
    assert len(problems) == 1 and problems[0].startswith("qy:")


def test_check_expects_the_repository_languages_by_default(tmp_path):
    """Without --yaml-dir the expected set is the repository's translations/*.yml,
    which the fixture's made-up languages do not cover."""
    d = _translations_dir(tmp_path)
    ctp.write_dir(d)
    assert ctp.main(["check", str(d), str(d)]) == 1


def test_a_write_builds_its_set_outside_the_translations_dir(tmp_path, monkeypatch):
    """Every package copies ui_xml/ whole, and a killed write never cleans up, so
    the half-written set must sit outside it."""
    d = _translations_dir(tmp_path)
    seen = []

    def records(xml_packs, out_dir):
        seen.append(Path(out_dir).resolve())
        return 0

    monkeypatch.setattr(ctp, "write_packs", records)
    ctp.write_dir(d, scratch_dir=tmp_path / "scratch")
    assert seen and d.resolve() not in seen[0].parents
    assert sorted(p.name for p in d.iterdir() if p.name.startswith(".")) == []
