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
    """A language translating under half the keys (a regional variant) must not need the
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
