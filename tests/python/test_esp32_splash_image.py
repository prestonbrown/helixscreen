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


