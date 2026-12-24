#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
Host-side round-trip test for the ESP32 packed asset container (Plan 4
Task 3): pack a small synthetic tree with the real mkfrogfs.py packer, then
read every file back through scripts/frogfs_reader.py and assert byte-exact
recovery. Also exercises the compressed vs. raw-stored code paths (the
frogfs.yaml filter deflates text but stores .png raw) and the djb2 hash
collision-safe path lookup.

The packing tests require the vendored jkent__frogfs component (fetched by
ESP-IDF's component manager into a gitignored managed_components/ tree) and
pyyaml. They skip on a dev box that has never run `idf.py reconfigure` and in
any CI job without ESP-IDF, and they FAIL when $HELIX_FROGFS_REQUIRED is set --
see _skip_or_fail(). The djb2 hash test needs neither and runs everywhere.
"""

import os
import subprocess
import sys
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
sys.path.insert(0, str(REPO_ROOT / "scripts"))

from frogfs_reader import djb2_hash, load  # noqa: E402

import esp32_pack_assets  # noqa: E402

MKFROGFS = (REPO_ROOT / "firmware" / "helixscreen-esp32" / "managed_components" /
           "jkent__frogfs" / "tools" / "mkfrogfs.py")

try:
    import yaml  # noqa: F401
    HAVE_YAML = True
except ImportError:
    HAVE_YAML = False


def _skip_or_fail(reason: str) -> None:
    """Gate the packer-dependent tests: a legitimate skip where the packer
    cannot exist, a hard failure in the one job that owns this coverage.

    managed_components/ is gitignored (firmware/helixscreen-esp32/.gitignore)
    and holds zero tracked files -- it exists only after `idf.py reconfigure`.
    A plain skipif reports green forever while every assertion below is silently
    discarded, so the skip has to be impossible somewhere.

    That somewhere is esp32-build.yml: its build already runs `idf.py
    reconfigure` to vendor the component before packing the storage image, so
    the packer is present and the round-trip is genuinely verifiable there. That
    job runs this module with HELIX_FROGFS_REQUIRED=1, which turns every gate
    below into a failure. Keying on $CI instead made the nightly test-python job
    -- a plain checkout with no ESP-IDF, where the dependency cannot be fetched
    -- fail on a gap it has no way to close. test_esp32_pack_assets_ci.bats pins
    the esp32-build wiring so the skip cannot quietly become universal again."""
    if os.environ.get("HELIX_FROGFS_REQUIRED"):
        pytest.fail(
            f"{reason}\n"
            "HELIX_FROGFS_REQUIRED is set, so this is not a skip: the packer "
            "round-trip is this job's whole reason for running the module. Run "
            "`idf.py reconfigure` in firmware/helixscreen-esp32 first, or fix "
            "the workflow step that was supposed to -- do not let it report green."
        )
    pytest.skip(reason)


def _pack(tmp_path: Path, source_tree: Path) -> Path:
    if not MKFROGFS.is_file():
        _skip_or_fail("jkent__frogfs not vendored -- run 'idf.py reconfigure' "
                      "in firmware/helixscreen-esp32 first")
    # PyYAML is pinned in requirements.txt, which CI installs, so unlike
    # mkfrogfs.py this one should never be missing there -- route it through the
    # same gate so a broken requirements.txt is loud rather than green.
    if not HAVE_YAML:
        _skip_or_fail("pyyaml not installed")

    tmp_path.mkdir(parents=True, exist_ok=True)
    config = tmp_path / "frogfs.yaml"
    config.write_text(
        'define:\n'
        '  staging: ${ENV:FROGFS_TEST_STAGING_DIR}\n'
        'collect:\n'
        '  $staging/: ""\n'
        'filter:\n'
        '  "*":\n'
        '    - compress zlib:\n'
        '        level: 9\n'
        '  "*.png":\n'
        '    - no compress\n',
        encoding="utf-8",
    )
    cache_dir = tmp_path / "cache"
    cache_dir.mkdir(parents=True, exist_ok=True)
    output = tmp_path / "packed.bin"

    env = dict(os.environ)
    env["FROGFS_TEST_STAGING_DIR"] = str(source_tree.resolve())

    result = subprocess.run(
        [sys.executable, str(MKFROGFS), "-C", str(REPO_ROOT), str(config), str(cache_dir),
         str(output)],
        env=env, capture_output=True, text=True,
    )
    assert result.returncode == 0, f"mkfrogfs.py failed:\n{result.stdout}\n{result.stderr}"
    return output


def _build_source_tree(root: Path) -> dict[str, bytes]:
    """A small tree covering: nested dirs, plain text (compresses), a
    deliberately incompressible binary blob, a fake .png (must be stored raw
    per the filter, verified by checking its comp_algo), and filename edge
    cases (a space and non-ASCII characters in the name) that real
    ui_xml/translations/*.xml and assets/images/printers/*.png filenames
    never exercise but that a robust packer/reader round-trip should still
    survive."""
    files = {
        "ui_xml/globals.xml": b"<globals>" + b"<entry/>" * 200 + b"</globals>",
        "ui_xml/translations/en.xml": "<translations><entry>Hello, world! 你好</entry></translations>".encode("utf-8"),
        "assets/config/printer_database.json": b'{"printers": [' + b'{"id": 1},' * 50 + b'{"id": 51}]}',
        "assets/images/printers/voron-v2.png": os.urandom(4096),  # incompressible stand-in for real PNG bytes
        "assets/filaments.json": b'{"filaments": []}',
        "empty.xml": b"",
        "assets/images/printers/creality k1 max.png": os.urandom(512),  # space in filename
        "ui_xml/translations/ünïcode name.xml": "<translations/>".encode("utf-8"),  # non-ASCII filename
    }
    for rel, content in files.items():
        path = root / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(content)
    return files


def test_storage_partition_size_comes_from_the_table(tmp_path):
    table = tmp_path / "partitions.csv"
    table.write_text("# Name, Type, SubType, Offset, Size\n"
                     "ota_0,    app,  ota_0,   0x20000,  0x680000,\n"
                     "storage,  data, spiffs,  0xd20000, 0x2c0000,  # packed assets\n")
    assert esp32_pack_assets.storage_partition_bytes(table) == 0x2C0000
