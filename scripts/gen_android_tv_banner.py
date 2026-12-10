#!/usr/bin/env python3
# Copyright (C) 2025-2026 356C LLC
# SPDX-License-Identifier: GPL-3.0-or-later
"""Render the Android TV launcher banner (320x180 xhdpi) from the app logo.

Leanback launchers show `android:banner` on the home row. The banner is the
logo centered on the dark UI background, with margins so the launcher's
rounded-corner crop never touches it.

    ./scripts/gen_android_tv_banner.py            # rewrite the committed PNG
    ./scripts/gen_android_tv_banner.py --out X    # write elsewhere
"""
import argparse
from pathlib import Path

from PIL import Image

ROOT = Path(__file__).resolve().parent.parent
LOGO = ROOT / "assets/images/helixscreen-logo.png"
DEFAULT_OUT = ROOT / "android/app/src/main/res/drawable-xhdpi/tv_banner.png"
SIZE = (320, 180)
MAX_LOGO = (240, 130)
BACKGROUND = (26, 26, 26)


def render(out: Path) -> None:
    logo = Image.open(LOGO).convert("RGBA")
    logo.thumbnail(MAX_LOGO, Image.LANCZOS)
    banner = Image.new("RGBA", SIZE, BACKGROUND + (255,))
    banner.alpha_composite(logo, ((SIZE[0] - logo.width) // 2, (SIZE[1] - logo.height) // 2))
    out.parent.mkdir(parents=True, exist_ok=True)
    banner.convert("RGB").save(out, optimize=True)


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", type=Path, default=DEFAULT_OUT)
    render(ap.parse_args().out)
