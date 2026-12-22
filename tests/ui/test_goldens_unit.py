# SPDX-License-Identifier: GPL-3.0-or-later

"""Unit tests for golden comparison. No app required."""

import pytest
from PIL import Image

from helix.goldens import GoldenMismatch, assert_golden


def _solid(w, h, color):
    return Image.new("RGBA", (w, h), color)


def test_golden_check_fails_on_any_difference_or_a_missing_golden(tmp_path):
    goldens, artifacts = tmp_path / "goldens", tmp_path / "artifacts"
    black = (0, 0, 0, 255)

    def check(image, accept=False):
        assert_golden(image, "thing", goldens_dir=goldens,
                      artifacts_dir=artifacts, accept=accept)

    # A golden created silently would assert nothing on its first run.
    with pytest.raises(GoldenMismatch, match="--accept-goldens"):
        check(_solid(4, 4, black))
    assert not (goldens / "thing.png").exists()

    check(_solid(4, 4, black), accept=True)
    check(_solid(4, 4, black))

    one_pixel = _solid(4, 4, black)
    one_pixel.putpixel((0, 0), (1, 0, 0, 255))
    with pytest.raises(GoldenMismatch, match="1 pixel"):
        check(one_pixel)
    assert (artifacts / "thing.actual.png").exists()
    assert (artifacts / "thing.diff.png").exists()

    with pytest.raises(GoldenMismatch, match="actual 8x4, expected 4x4"):
        check(_solid(8, 4, black))
