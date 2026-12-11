#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for scripts/trim_printer_images.py: the crop box and the regions remap."""

import sys
from pathlib import Path

from PIL import Image

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
sys.path.insert(0, str(REPO_ROOT / "scripts"))

import trim_printer_images  # noqa: E402
from trim_printer_images import MARGIN, crop_box, remap_entry  # noqa: E402


def _art(size, content):
    im = Image.new("RGBA", size, (0, 0, 0, 0))
    im.paste((200, 50, 50, 255), content)
    return im


def test_crop_box_is_content_plus_margin():
    assert crop_box(_art((100, 80), (20, 10, 60, 70))) == \
        (20 - MARGIN, 10 - MARGIN, 60 + MARGIN, 70 + MARGIN)


def test_crop_box_ignores_near_transparent_haze():
    im = _art((100, 80), (20, 10, 60, 70))
    im.paste((0, 0, 0, 8), (0, 0, 5, 5))
    assert crop_box(im) == (20 - MARGIN, 10 - MARGIN, 60 + MARGIN, 70 + MARGIN)


def test_crop_box_is_clamped_and_idempotent():
    im = _art((100, 80), (0, 0, 60, 70))
    box = crop_box(im)
    assert box == (0, 0, 60 + MARGIN, 70 + MARGIN)
    cropped = im.crop(box)
    assert crop_box(cropped) == (0, 0, cropped.width, cropped.height)


def test_opaque_rgb_art_is_left_alone():
    assert crop_box(Image.new("RGB", (40, 30))) == (0, 0, 40, 30)


def test_remap_names_the_same_content_pixel():
    entry = {"size": [1000, 500], "nozzle": [0.5, 0.2], "bed": [[0.3, 0.9], [0.7, 0.9]]}
    box = (100, 50, 900, 450)
    out = remap_entry(entry, box)
    assert out["size"] == [800, 400]
    for old, new in [(entry["nozzle"], out["nozzle"])] + list(zip(entry["bed"], out["bed"])):
        assert abs(old[0] * 1000 - (new[0] * 800 + box[0])) <= 1
        assert abs(old[1] * 500 - (new[1] * 400 + box[1])) <= 1


def _run(monkeypatch, tmp_path, *argv):
    monkeypatch.setattr(trim_printer_images, "IMAGES_DIR", tmp_path)
    monkeypatch.setattr(trim_printer_images, "REGIONS", tmp_path / "regions.json")
    monkeypatch.setattr(sys, "argv", ["trim_printer_images.py", *argv])
    return trim_printer_images.main()


def test_check_fails_on_margin_then_passes_after_trim(monkeypatch, tmp_path):
    _art((100, 80), (20, 10, 60, 70)).save(tmp_path / "p.png")
    (tmp_path / "regions.json").write_text(
        '{"p": {"size": [100, 80], "nozzle": [0.4, 0.5], "bed": [[0.2, 0.875], [0.6, 0.875]]}}')
    assert _run(monkeypatch, tmp_path, "--check") == 1
    assert _run(monkeypatch, tmp_path) == 0
    assert _run(monkeypatch, tmp_path, "--check") == 0
    assert Image.open(tmp_path / "p.png").size == (44, 64)
    regions = trim_printer_images.json.loads((tmp_path / "regions.json").read_text())
    assert regions["p"]["size"] == [44, 64]
    assert regions["p"]["nozzle"] == [round((40 - 18) / 44, 3), round((40 - 8) / 64, 3)]


_LANE = {"label": 1, "position": "front", "point": [40, 30],
         "winding": {"include": [{"rect": [26, 16, 54, 44]}], "select": {"min_saturation": 0.5}}}


def _tool_dirs(monkeypatch, tmp_path):
    import printer_filament_mask as tool

    for name, sub in (("MASK_DIR", "masks"), ("SPEC_DIR", "specs")):
        (tmp_path / sub).mkdir(exist_ok=True)
        monkeypatch.setattr(tool, name, tmp_path / sub)
    monkeypatch.setattr(tool, "SOURCE_DIR", tmp_path)
    if not (tmp_path / "regions.json").exists():
        (tmp_path / "regions.json").write_text("{}")
    return tool


def _masked_printer(monkeypatch, tmp_path, lane=_LANE, name="p"):
    """A picture with a red winding, its spec and its mask, as the tool keeps them."""
    tool = _tool_dirs(monkeypatch, tmp_path)
    im = _art((100, 80), (20, 10, 60, 70))
    im.paste((90, 90, 90, 255), (20, 10, 60, 70))
    im.paste((220, 30, 30, 255), (30, 20, 50, 40))
    im.save(tmp_path / f"{name}.png")
    spec = {"source": f"{name}.png", "provenance": {"status": "unconfirmed", "evidence": [], "note": ""},
            "hardware_points": [[25, 60]], "lanes": [lane]}
    tool.write_spec(tool.SPEC_DIR / f"{name}.json", spec)
    tool.generate(tool.SPEC_DIR / f"{name}.json")
    return tool, tool.MASK_DIR / f"{name}.png", tool.SPEC_DIR / f"{name}.json"


def _snapshot(tmp_path):
    return {p.relative_to(tmp_path): p.read_bytes() for p in sorted(tmp_path.rglob("*")) if p.is_file()}


def test_a_crop_moves_the_mask_spec_and_rebuilds_the_mask(monkeypatch, tmp_path):
    tool, mask_path, spec_path = _masked_printer(monkeypatch, tmp_path)
    assert _run(monkeypatch, tmp_path) == 0
    spec = trim_printer_images.json.loads(spec_path.read_text())
    box = (20 - MARGIN, 10 - MARGIN)
    assert spec["lanes"][0]["point"] == [40 - box[0], 30 - box[1]]
    assert spec["lanes"][0]["winding"]["include"][0]["rect"] == [26 - box[0], 16 - box[1], 54 - box[0], 44 - box[1]]
    assert spec["hardware_points"] == [[25 - box[0], 60 - box[1]]]
    mask = Image.open(mask_path)
    assert mask.size == Image.open(tmp_path / "p.png").size == (44, 64)
    x, y = spec["lanes"][0]["point"]
    assert mask.getpixel((x, y))[0] == 1
    hx, hy = spec["hardware_points"][0]
    assert mask.getpixel((hx, hy)) == (0, 0, 0, 0)


def test_a_mask_that_cannot_follow_the_crop_stops_the_run(monkeypatch, tmp_path):
    tool, mask_path, spec_path = _masked_printer(monkeypatch, tmp_path)
    picture = (tmp_path / "p.png").read_bytes()
    hand_made = trim_printer_images.json.loads(spec_path.read_text())
    del hand_made["lanes"][0]["winding"]
    tool.write_spec(spec_path, hand_made)
    assert _run(monkeypatch, tmp_path) == 1
    assert (tmp_path / "p.png").read_bytes() == picture
    spec_path.unlink()
    assert _run(monkeypatch, tmp_path) == 1
    assert (tmp_path / "p.png").read_bytes() == picture


def test_a_bad_spec_anywhere_in_the_batch_leaves_every_file_unchanged(monkeypatch, tmp_path):
    tool, _, _ = _masked_printer(monkeypatch, tmp_path, name="a")
    _, _, bad_spec = _masked_printer(monkeypatch, tmp_path, name="b")
    (tmp_path / "regions.json").write_text('{"a": {"size": [100, 80], "nozzle": [0.4, 0.5]}}')
    spec = trim_printer_images.json.loads(bad_spec.read_text())
    del spec["provenance"]
    tool.write_spec(bad_spec, spec)
    before = _snapshot(tmp_path)
    assert _run(monkeypatch, tmp_path) == 1
    assert _snapshot(tmp_path) == before


def test_regions_follow_what_was_saved_when_a_later_write_fails(monkeypatch, tmp_path):
    tool, _, _ = _masked_printer(monkeypatch, tmp_path, name="a")
    _masked_printer(monkeypatch, tmp_path, name="b")
    (tmp_path / "regions.json").write_text(
        '{"a": {"size": [100, 80], "nozzle": [0.4, 0.5]}, "b": {"size": [100, 80], "nozzle": [0.4, 0.5]}}')
    real_write_mask = tool.write_mask

    def fail_on_b(stem, mask):
        if stem == "b":
            raise OSError("disk full")
        return real_write_mask(stem, mask)

    monkeypatch.setattr(tool, "write_mask", fail_on_b)
    try:
        _run(monkeypatch, tmp_path)
    except OSError:
        pass
    regions = trim_printer_images.json.loads((tmp_path / "regions.json").read_text())
    for stem in ("a", "b"):
        assert regions[stem]["size"] == list(Image.open(tmp_path / f"{stem}.png").size)
