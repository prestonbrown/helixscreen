#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
Build the K-Touch boot splash: the HelixScreen logo on the default dark theme's
screen background, as a small indexed PNG the firmware embeds in its app image
(firmware/helixscreen-esp32/components/helixapp/boot_splash.png) and draws before anything else
boots, decoding it with the app's own PNG thumbnail decoder (thumbnail_png_stream.h)
over the ROM's inflater, so the splash adds no decoder code.

The app image sits within a few tens of KB of its budget (size_budget.json), so
the encoding is chosen for size:
  - the logo at the 800x480 desktop splash size (400 px wide, PRE_RENDERED_IMAGES.md),
    composited on the background, so the PNG needs no alpha;
  - k-means to PALETTE_COLORS colours with one entry pinned to the exact
    background, so the firmware reads the fill colour from the corner pixel;
  - filter 0 on every row (the sub/up filters only grow palette indices), zlib 9.
The firmware's decoder takes 8-bit, non-interlaced PNGs of at most
FIRMWARE_MAX_SIDE a side (kThumbnailMaxSide); --check holds the PNG to that.

Usage:
    python3 scripts/esp32_splash_image.py           # writes the PNG
    python3 scripts/esp32_splash_image.py --check   # fails if it no longer matches the logo
"""
import argparse
import io
import json
import struct
import sys
import zlib
from pathlib import Path

import numpy as np
from PIL import Image

REPO = Path(__file__).resolve().parent.parent
LOGO = REPO / "assets/images/helixscreen-logo.png"
THEME = REPO / "assets/config/themes/defaults/helixscreen.json"
OUT = REPO / "firmware/helixscreen-esp32/components/helixapp/boot_splash.png"

LOGO_WIDTH = 400
PALETTE_COLORS = 32
KMEANS_ITERATIONS = 30
# The committed PNG against a fresh render of the logo, both reduced to the panel's
# RGB565. The encoder reaches about 35.6 dB; a different logo lands far below this.
MIN_PSNR_DB = 33.0
# include/thumbnail_png_stream.h: kThumbnailMaxSide.
FIRMWARE_MAX_SIDE = 640


def background_rgb() -> tuple[int, int, int]:
    value = json.loads(THEME.read_text())["dark"]["screen_bg"].lstrip("#")
    return tuple(int(value[i:i + 2], 16) for i in (0, 2, 4))


def render_logo(bg: tuple[int, int, int]) -> Image.Image:
    src = Image.open(LOGO).convert("RGBA")
    height = round(src.height * LOGO_WIDTH / src.width)
    logo = src.resize((LOGO_WIDTH, height), Image.LANCZOS)
    canvas = Image.new("RGBA", logo.size, bg + (255,))
    canvas.alpha_composite(logo)
    return canvas.convert("RGB")


def quantize(img: Image.Image, bg: tuple[int, int, int]) -> tuple[np.ndarray, np.ndarray]:
    """Palette indices (h x w) and palette (n x 3). Entry 0 is exactly `bg`."""
    pixels = np.asarray(img).reshape(-1, 3).astype(np.float64)
    colors, inverse, counts = np.unique(pixels, axis=0, return_inverse=True, return_counts=True)
    inverse = inverse.reshape(-1)
    seed = img.quantize(PALETTE_COLORS - 1, method=Image.MEDIANCUT, dither=Image.NONE)
    palette = np.array(seed.getpalette()[:3 * (PALETTE_COLORS - 1)], np.float64).reshape(-1, 3)
    palette = np.vstack([np.array(bg, np.float64), palette])

    def assign(pal: np.ndarray) -> np.ndarray:
        return ((colors[:, None, :] - pal[None]) ** 2).sum(-1).argmin(1)

    for _ in range(KMEANS_ITERATIONS):
        labels = assign(palette)
        for k in range(1, len(palette)):
            members = labels == k
            if members.any():
                weights = counts[members, None]
                palette[k] = (colors[members] * weights).sum(0) / weights.sum()
    palette = np.round(palette)
    labels = assign(palette)
    return labels[inverse].reshape(img.height, img.width).astype(np.uint8), palette.astype(np.uint8)


def _chunk(kind: bytes, data: bytes) -> bytes:
    return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))


def encode_png(indices: np.ndarray, palette: np.ndarray) -> bytes:
    height, width = indices.shape
    raw = b"".join(b"\x00" + indices[y].tobytes() for y in range(height))
    header = struct.pack(">IIBBBBB", width, height, 8, 3, 0, 0, 0)
    return (b"\x89PNG\r\n\x1a\n" + _chunk(b"IHDR", header) + _chunk(b"PLTE", palette.tobytes()) +
            _chunk(b"IDAT", zlib.compress(raw, 9)) + _chunk(b"IEND", b""))


def build() -> bytes:
    bg = background_rgb()
    indices, palette = quantize(render_logo(bg), bg)
    return encode_png(indices, palette)


def _rgb565(img: Image.Image) -> np.ndarray:
    a = np.asarray(img.convert("RGB")).astype(np.int32)
    return np.stack([a[..., 0] >> 3, a[..., 1] >> 2, a[..., 2] >> 3], -1) * [8, 4, 8]


def mismatch(png: bytes) -> str | None:
    """Why `png` is not the splash for the current logo and theme, or None."""
    if png[:8] != b"\x89PNG\r\n\x1a\n" or png[12:16] != b"IHDR":
        return "not a PNG"
    width, height, depth, _, _, _, interlace = struct.unpack(">IIBBBBB", png[16:29])
    if depth != 8 or interlace or max(width, height) > FIRMWARE_MAX_SIDE:
        return (f"the firmware decodes 8-bit non-interlaced PNGs up to {FIRMWARE_MAX_SIDE} a "
                f"side; this is {width}x{height}, {depth}-bit, interlace {interlace}")
    bg = background_rgb()
    expected = render_logo(bg)
    shown = Image.open(io.BytesIO(png))
    if shown.size != expected.size:
        return f"splash is {shown.size}, the logo renders at {expected.size}"
    if shown.convert("RGB").getpixel((0, 0)) != bg:
        return f"corner pixel {shown.convert('RGB').getpixel((0, 0))} is not the background {bg}"
    mse = ((_rgb565(shown) - _rgb565(expected)) ** 2).mean()
    psnr = 10 * np.log10(255 ** 2 / max(mse, 1e-9))
    if psnr < MIN_PSNR_DB:
        return f"splash is {psnr:.1f} dB from the current logo (needs {MIN_PSNR_DB})"
    return None


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--check", action="store_true",
                        help="fail if the committed splash no longer matches the logo")
    args = parser.parse_args()
    if args.check:
        problem = mismatch(OUT.read_bytes())
        if problem:
            print(f"{OUT.relative_to(REPO)}: {problem}; run scripts/esp32_splash_image.py",
                  file=sys.stderr)
            return 1
        return 0
    data = build()
    OUT.write_bytes(data)
    print(f"{OUT.relative_to(REPO)}: {len(data)} bytes")
    return 0


if __name__ == "__main__":
    sys.exit(main())
