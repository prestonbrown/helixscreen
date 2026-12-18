# SPDX-License-Identifier: GPL-3.0-or-later
"""Every live-filament mask must match its picture and its sidecar's lane positions.

The format is in assets/images/printer_filament/README.md. Each mask's sidecar, its
spec in scripts/printer_filament_specs/<image>.json, names a point inside every
lane's winding, in source-image pixels; these tests check the mask against those
points, never against hard-coded coordinates, so a new printer needs a spec and no
new test.
"""

import json
import sys
from pathlib import Path
from statistics import median

import numpy as np
import pytest
from PIL import Image

ROOT = Path(__file__).resolve().parents[2]
MASK_DIR = ROOT / "assets/images/printer_filament"
SOURCE_DIR = ROOT / "assets/images/printers"
SPEC_DIR = ROOT / "scripts/printer_filament_specs"
# The largest prerendered tier; the runtime samples the mask nearest-neighbor.
MAX_TIER_HEIGHT = 300
# The runtime rejects a mask labeling more slots than PrinterImageFilamentPalette::kMaxSlots.
MAX_LABEL = 16
# A lane shaded far darker than the others renders a white spool charcoal, and a
# median under the floor renders every white spool grey.
MIN_MEDIAN_RATIO = 0.8
MIN_MEDIAN_SHADE = 150

sys.path.insert(0, str(ROOT / "scripts"))
import printer_filament_mask as tool  # noqa: E402

MASKS = sorted(MASK_DIR.glob("*.png"))


def load(mask_path):
    side = json.loads((SPEC_DIR / f"{mask_path.stem}.json").read_text())
    with Image.open(mask_path) as mask_img:
        mode = mask_img.mode
        mask = np.array(mask_img.convert("RGBA"))
    with Image.open(SOURCE_DIR / side["source"]) as source_img:
        source_size = source_img.size
    return side, mode, mask, source_size


def at(mask, source_size, point):
    """The mask pixel the runtime samples for a source-image point."""
    sw, sh = source_size
    mh, mw = mask.shape[:2]
    x, y = point
    return tuple(int(c) for c in mask[y * mh // sh, x * mw // sw])


def test_masks_exist():
    assert MASKS, "no masks found: the glob or the directory moved"


@pytest.mark.parametrize("mask_path", MASKS, ids=lambda p: p.stem)
def test_mask_has_a_sidecar_naming_its_source(mask_path):
    sidecar = SPEC_DIR / f"{mask_path.stem}.json"
    assert sidecar.exists(), f"{mask_path.name} has no sidecar {sidecar}"
    side = json.loads(sidecar.read_text())
    assert side["source"] == mask_path.name
    assert (SOURCE_DIR / side["source"]).exists()
    assert side["provenance"]["status"] in {"confirmed", "owner-reported", "unconfirmed"}
    assert side["lanes"], "a sidecar lists at least one lane"


@pytest.mark.parametrize("mask_path", MASKS, ids=lambda p: p.stem)
def test_mask_matches_its_source_picture(mask_path):
    side, mode, mask, (sw, sh) = load(mask_path)
    mh, mw = mask.shape[:2]
    assert mode == "RGBA"
    assert mh <= MAX_TIER_HEIGHT
    # The runtime's tolerance: integer contain resizes round by a pixel.
    assert abs(mw * sh - mh * sw) <= max(mw, sw) + max(mh, sh)


@pytest.mark.parametrize("mask_path", MASKS, ids=lambda p: p.stem)
def test_sidecar_points_carry_their_labels(mask_path):
    side, _, mask, source_size = load(mask_path)
    for lane in side["lanes"]:
        label, shade, blue, coverage = at(mask, source_size, lane["point"])
        where = f"lane {lane['label']} ({lane['position']}) at {lane['point']}"
        assert label == lane["label"], where
        assert shade > 0, where
        assert coverage == 255, where
        # A loaded front spool never sits inside another lane's empty silhouette.
        assert blue in (0, lane["label"]), where
        if "silhouette_point" in lane:
            assert at(mask, source_size, lane["silhouette_point"])[2] == lane["label"], where
    for point in side.get("hardware_points", []):
        assert at(mask, source_size, point) == (0, 0, 0, 0), f"hardware at {point}"


@pytest.mark.parametrize("mask_path", MASKS, ids=lambda p: p.stem)
def test_labels_are_exactly_the_sidecar_lanes(mask_path):
    side, _, mask, _ = load(mask_path)
    lanes = {lane["label"] for lane in side["lanes"]}
    assert max(lanes) <= MAX_LABEL
    red = set(np.unique(mask[..., 0]).tolist()) - {0}
    blue = set(np.unique(mask[..., 2]).tolist()) - {0}
    assert red == lanes
    assert int(mask[..., 0].min()) == 0
    assert blue <= lanes


@pytest.mark.parametrize("mask_path", MASKS, ids=lambda p: p.stem)
def test_every_lane_shades_alike(mask_path):
    _, _, mask, _ = load(mask_path)
    full = mask[..., 3] == 255
    medians = {
        int(lane): median(mask[..., 1][(mask[..., 0] == lane) & full].tolist())
        for lane in np.unique(mask[..., 0])
        if lane
    }
    assert min(medians.values()) >= MIN_MEDIAN_RATIO * max(medians.values()), medians
    assert min(medians.values()) >= MIN_MEDIAN_SHADE, medians


@pytest.mark.parametrize("mask_path", MASKS, ids=lambda p: p.stem)
def test_generated_mask_matches_its_spec(mask_path):
    spec, _, mask, _ = load(mask_path)
    if not any("winding" in lane for lane in spec["lanes"]):
        pytest.skip("hand-made mask: its sidecar has no shapes to rebuild it from")
    with Image.open(SOURCE_DIR / spec["source"]) as img:
        rebuilt = tool.build(spec, np.array(img.convert("RGBA")))
    assert rebuilt.shape == mask.shape, "rerun scripts/printer_filament_mask.py on the spec"
    # Pillow versions may rasterize a polygon edge a pixel apart; labels otherwise agree.
    agree = (rebuilt[..., 0] == mask[..., 0]).mean()
    assert agree >= 0.995, f"{agree:.4f}: rerun scripts/printer_filament_mask.py on the spec"
    assert np.array_equal(rebuilt[..., 2], mask[..., 2]), "silhouettes differ: rerun the tool"
    both = (rebuilt[..., 0] == mask[..., 0]) & (mask[..., 0] > 0)
    shade_error = np.abs(rebuilt[..., 1].astype(int) - mask[..., 1].astype(int))[both]
    assert (shade_error <= 2).mean() >= 0.995, "shading differs: rerun the tool"


def test_a_spec_must_be_named_after_its_picture(tmp_path):
    spec = json.loads((SPEC_DIR / f"{MASKS[0].stem}.json").read_text())
    misnamed = tmp_path / "some-other-printer.json"
    misnamed.write_text(json.dumps(spec))
    with pytest.raises(tool.SpecError, match="named after its picture"):
        tool.load_spec(misnamed)


def test_every_sidecar_has_its_mask():
    masks = {p.stem for p in MASKS}
    orphans = [p.name for p in SPEC_DIR.glob("*.json") if p.stem not in masks]
    assert not orphans, f"specs without a mask in {MASK_DIR}: {orphans}"
