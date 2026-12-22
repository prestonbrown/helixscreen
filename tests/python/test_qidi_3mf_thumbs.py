# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for config/qidi_3mf_thumbs.py.

The helper materialises the .3mf plate thumbnails QIDI's customized Moonraker
points metadata at (.thumbs/<subdir>/<stem>/plate_N.png under the gcodes root),
which nothing writes once the stock screen client is stopped
(prestonbrown/helixscreen#1713).
"""

import io
import os
import subprocess
import sys
import zipfile
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parents[2]
SCRIPT = REPO_ROOT / "config" / "qidi_3mf_thumbs.py"


def run_helper(root):
    return subprocess.run(
        [sys.executable, str(SCRIPT), str(root)],
        capture_output=True,
        text=True,
    )


def make_3mf(path, plates, extra_members=()):
    """Write a .3mf zip; plates maps plate number -> png bytes."""
    with zipfile.ZipFile(path, "w") as zf:
        for n, data in plates.items():
            zf.writestr("Metadata/plate_%d.png" % n, data)
        for name, data in extra_members:
            zf.writestr(name, data)
    return path


PNG1 = b"\x89PNG plate one"
PNG2 = b"\x89PNG plate two"


@pytest.fixture()
def root(tmp_path):
    gcodes = tmp_path / "gcodes"
    gcodes.mkdir()
    return gcodes


def put(path, data=PNG1):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)
    return path


def plates(root):
    """Every plate thumbnail under the root's .thumbs, with its bytes."""
    thumbs = root / ".thumbs"
    return {p.relative_to(thumbs).as_posix(): p.read_bytes() for p in thumbs.rglob("plate_*.png")}


def test_one_run_extracts_every_readable_plate(root):
    stem = "Журнал «Тест»"
    make_3mf(root / "Foo (PLA).gcode.3mf", {1: PNG1})
    # .thumbs sits at the gcodes root with the upload's subdir under it, not
    # one per directory as upstream has it.
    (root / "USB").mkdir()
    make_3mf(root / "USB" / "Bar.3mf", {1: PNG1})
    make_3mf(root / f"{stem}.3mf", {1: PNG1, 2: PNG2})
    make_3mf(root / "Upper.3MF", {1: PNG1})
    make_3mf(root / "Only.3mf", {}, extra_members=[("Metadata/thumbnail.png", b"x"),
                                                   ("3D/3dmodel.model", b"y")])
    (root / ".cache").mkdir()
    make_3mf(root / ".cache" / "Ghost.3mf", {1: PNG1})
    (root / "Bad.3mf").write_bytes(b"this is not a zip file")
    make_corrupt_member_3mf(root / "Broken.3mf")
    make_3mf(root / "Huge.3mf", {1: b"\0" * (16 * 1024 * 1024 + 1)})

    res = run_helper(root)
    assert res.returncode == 0, res.stderr
    assert plates(root) == {
        "Foo (PLA).gcode/plate_1.png": PNG1, "USB/Bar/plate_1.png": PNG1,
        f"{stem}/plate_1.png": PNG1, f"{stem}/plate_2.png": PNG2, "Upper/plate_1.png": PNG1,
    }
    assert not (root / "USB" / ".thumbs").exists()
    for said in ("Bad.3mf", "Broken.3mf", "too large"):
        assert said in res.stderr


def test_a_run_prunes_only_the_plates_whose_archive_is_gone(root):
    # The archive is found whatever the case of its extension.
    make_3mf(root / "Mixed.3mF", {1: PNG1})
    for name in ("Mixed/plate_1.png", "Gone/plate_1.png", "Gone/plate_7.png",
                 "Keeper/plate_2.png", "Keeper/notes.txt", "Mixed-300x300.png"):
        put(root / ".thumbs" / name)

    assert run_helper(root).returncode == 0

    assert sorted(plates(root)) == ["Mixed/plate_1.png"]
    assert not (root / ".thumbs" / "Gone").exists()
    assert (root / ".thumbs" / "Keeper" / "notes.txt").exists()
    assert (root / ".thumbs" / "Mixed-300x300.png").exists()


def test_only_a_stale_thumbnail_is_rewritten(root):
    src = make_3mf(root / "Stale.3mf", {1: PNG1})
    stale = put(root / ".thumbs" / "Stale" / "plate_1.png", b"old")
    old = src.stat().st_mtime - 500
    os.utime(stale, (old, old))
    # A current thumbnail of an archive whose member cannot be read: silence
    # proves it was never decompressed, because reading it raises and logs.
    make_corrupt_member_3mf(root / "Fresh.3mf")
    fresh = put(root / ".thumbs" / "Fresh" / "plate_1.png", b"existing")
    before = fresh.stat().st_mtime_ns

    res = run_helper(root)

    assert (res.returncode, res.stderr) == (0, "")
    assert plates(root) == {"Stale/plate_1.png": PNG1, "Fresh/plate_1.png": b"existing"}
    assert fresh.stat().st_mtime_ns == before
    assert [p.name for p in stale.parent.iterdir()] == ["plate_1.png"]


def test_missing_root_exits_nonzero(tmp_path):
    res = run_helper(tmp_path / "nowhere")
    assert res.returncode != 0
    assert res.stderr.strip()


def make_corrupt_member_3mf(path):
    """A zip whose central directory is intact but whose plate member's
    deflate stream has a flipped byte: it opens fine, and only reading the
    member raises."""
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("Metadata/plate_1.png", bytes(range(256)) * 16)
    raw = bytearray(buf.getvalue())
    header = raw.index(b"PK\x03\x04")
    name_len = raw[header + 26] | (raw[header + 27] << 8)
    extra_len = raw[header + 28] | (raw[header + 29] << 8)
    data_start = header + 30 + name_len + extra_len
    # Byte 0 is the deflate header (BFINAL/BTYPE); corrupting it raises
    # zlib.error from read(), where a mid-stream flip only fails the CRC.
    raw[data_start] ^= 0xFF
    path.write_bytes(bytes(raw))
    return path
