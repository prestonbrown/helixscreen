#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Compact translation packs: the ESP32 firmware's form of ui_xml/translations/.

Every <lang>.xml pack repeats the English tags, which are about half its bytes.
The firmware stores them once instead: one key table (`_keys.hxtr`) holding each
tag once, and per language a value table (`<lang>.hxtr`) holding only the
translations, string i translating key i. The loader is
src/system/compact_translation_pack.cpp; docs/devel/TRANSLATION_SYSTEM.md
§ "Compact packs (ESP32)" describes the format.

Both files are a 16-byte header, then exactly `count` NUL-terminated UTF-8
strings that end at the end of the file:

    magic       4 bytes  b"HXK1" (key table) or b"HXV1" (value table)
    count       u32 LE   number of strings
    table_hash  u32 LE   FNV-1a of the key table's body: pairs a value table
                         with the key table it was built against
    body_hash   u32 LE   FNV-1a of this file's body

An empty value means the language has no translation for that key, and the
lookup falls back to the key, as a key absent from its XML pack does. The
generator never writes an empty translation, so nothing is lost.
"""

import struct
import xml.etree.ElementTree as ET
from pathlib import Path

KEYS_MAGIC = b"HXK1"
VALUES_MAGIC = b"HXV1"
HEADER = struct.Struct("<4sIII")
EXTENSION = ".hxtr"
# A leading underscore: no locale code can collide with the key table's name.
KEYS_FILE = "_keys" + EXTENSION


class PackError(ValueError):
    """A pack that does not decode, or an XML pack the format cannot carry."""


def fnv1a(data: bytes) -> int:
    h = 0x811C9DC5
    for b in data:
        h = ((h ^ b) * 0x01000193) & 0xFFFFFFFF
    return h


def read_xml_pack(path: Path) -> dict[str, str]:
    """The tag -> translation map of one per-locale XML pack, as expat reads it.
    A tag without a translation is left out: both forms fall back to the tag."""
    root = ET.parse(path).getroot()
    langs = (root.get("languages") or "").split()
    if len(langs) != 1:
        raise PackError(f"{path}: expected one language, got {langs!r}")
    lang = langs[0]
    out: dict[str, str] = {}
    for el in root.iter("translation"):
        tag = el.get("tag")
        if tag is None:
            raise PackError(f"{path}: <translation> without a tag")
        value = el.get(lang)
        if value:
            out[tag] = value
    return out


def _encode_strings(strings: list[str]) -> bytes:
    parts = []
    for s in strings:
        b = s.encode("utf-8")
        if b"\0" in b:
            raise PackError(f"string holds a NUL byte: {s!r}")
        parts.append(b + b"\0")
    return b"".join(parts)


def _table(magic: bytes, body: bytes, count: int, table_hash: int) -> bytes:
    return HEADER.pack(magic, count, table_hash, fnv1a(body)) + body


def encode(packs: dict[str, dict[str, str]]) -> tuple[bytes, dict[str, bytes]]:
    """(key table, {lang: value table}) for the given per-language maps. The key
    table is the sorted union of every language's tags."""
    keys = sorted(set().union(*packs.values())) if packs else []
    if any(k == "" for k in keys):
        raise PackError("empty tag")
    keys_body = _encode_strings(keys)
    table_hash = fnv1a(keys_body)
    keys_blob = _table(KEYS_MAGIC, keys_body, len(keys), table_hash)
    values = {}
    for lang, pack in packs.items():
        body = _encode_strings([pack.get(k, "") for k in keys])
        values[lang] = _table(VALUES_MAGIC, body, len(keys), table_hash)
    return keys_blob, values


def _decode_table(blob: bytes, magic: bytes) -> tuple[int, list[str]]:
    if len(blob) < HEADER.size:
        raise PackError("shorter than its header")
    got_magic, count, table_hash, body_hash = HEADER.unpack_from(blob)
    if got_magic != magic:
        raise PackError(f"magic {got_magic!r}, expected {magic!r}")
    body = blob[HEADER.size:]
    if fnv1a(body) != body_hash:
        raise PackError("body hash mismatch")
    if count == 0:
        if body:
            raise PackError("bytes after the last string")
        return table_hash, []
    if not body.endswith(b"\0"):
        raise PackError("last string is not terminated")
    strings = body[:-1].split(b"\0")
    if len(strings) != count:
        raise PackError(f"{len(strings)} strings, header says {count}")
    return table_hash, [s.decode("utf-8") for s in strings]


def decode(keys_blob: bytes, values_blob: bytes) -> dict[str, str]:
    """The tag -> translation map a key table and value table carry; raises
    PackError on any defect the device loader also refuses."""
    keys_hash, keys = _decode_table(keys_blob, KEYS_MAGIC)
    if keys_hash != fnv1a(keys_blob[HEADER.size:]):
        raise PackError("key table hash mismatch")
    values_hash, values = _decode_table(values_blob, VALUES_MAGIC)
    if values_hash != keys_hash:
        raise PackError("value table was built against another key table")
    if len(values) != len(keys):
        raise PackError(f"{len(values)} values for {len(keys)} keys")
    return {k: v for k, v in zip(keys, values) if v}


def write_packs(xml_packs: dict[str, Path], out_dir: Path) -> int:
    """Write the key table and one value table per language from the given
    per-locale XML packs, decode them back and compare, and return the bytes
    written. Any difference raises SystemExit: a pack that does not round-trip
    would ship wrong text."""
    packs = {lang: read_xml_pack(path) for lang, path in xml_packs.items()}
    keys_blob, values = encode(packs)
    out_dir.mkdir(parents=True, exist_ok=True)
    (out_dir / KEYS_FILE).write_bytes(keys_blob)
    total = len(keys_blob)
    for lang, blob in values.items():
        (out_dir / f"{lang}{EXTENSION}").write_bytes(blob)
        total += len(blob)
    for lang, pack in packs.items():
        written_keys = (out_dir / KEYS_FILE).read_bytes()
        written_values = (out_dir / f"{lang}{EXTENSION}").read_bytes()
        try:
            round_trip = decode(written_keys, written_values)
        except PackError as e:
            raise SystemExit(f"FAIL: compact pack for {lang} does not decode: {e}")
        if round_trip != pack:
            raise SystemExit(f"FAIL: compact pack for {lang} differs from {xml_packs[lang]}")
    return total
