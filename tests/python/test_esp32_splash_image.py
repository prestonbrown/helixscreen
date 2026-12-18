# SPDX-License-Identifier: GPL-3.0-or-later
"""scripts/esp32_splash_image.py: the committed K-Touch boot splash matches the logo."""
import importlib.util
import io
import subprocess
import sys
from pathlib import Path

from PIL import Image

SCRIPT = Path(__file__).resolve().parents[2] / "scripts" / "esp32_splash_image.py"
_spec = importlib.util.spec_from_file_location("esp32_splash_image", SCRIPT)
splash = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(splash)


def test_committed_splash_matches_the_logo():
    result = subprocess.run([sys.executable, str(SCRIPT), "--check"], capture_output=True,
                            text=True)
    assert result.returncode == 0, result.stderr


def test_check_refuses_a_splash_of_other_art():
    other = Image.new("RGB", splash.render_logo(splash.background_rgb()).size,
                      splash.background_rgb())
    buf = io.BytesIO()
    other.save(buf, "PNG")
    assert "dB" in splash.mismatch(buf.getvalue())


def test_check_refuses_a_splash_on_another_background():
    bg = splash.background_rgb()
    shifted = splash.render_logo(bg)
    shifted.putpixel((0, 0), (255, 255, 255))
    buf = io.BytesIO()
    shifted.save(buf, "PNG")
    assert "corner pixel" in splash.mismatch(buf.getvalue())


def test_encoder_keeps_the_background_exact_and_the_logo_close():
    data = splash.build()
    image = Image.open(io.BytesIO(data))
    assert image.mode == "P"
    assert len(image.getpalette()) // 3 <= splash.PALETTE_COLORS
    assert splash.mismatch(data) is None


def test_check_refuses_a_png_the_firmware_cannot_decode():
    too_wide = Image.new("RGB", (splash.FIRMWARE_MAX_SIDE + 1, 10), splash.background_rgb())
    buf = io.BytesIO()
    too_wide.save(buf, "PNG")
    assert "the firmware decodes" in splash.mismatch(buf.getvalue())
