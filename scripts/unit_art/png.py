# SPDX-License-Identifier: GPL-3.0-or-later
"""The smallest PNG of a baked layer, once limit_colors() has cut it to a palette's 256 colors.

Most layers are masks: white or black at some alpha, or a few hundred shades. A PNG can store
those as gray and alpha, or as a palette with alpha, where rsvg-convert writes four channels.
The app's decoder (LVGL's lodepng) returns 32-bit color for every form, so the choice costs the
runtime nothing.
"""
import struct
import zlib

GRAY_ALPHA, PALETTE, RGBA = 4, 3, 6
# A color on this many pixels of a layer is a flat area, not an edge or a gradient step.
FLAT_PIXELS = 40
# Of zlib's strategies, the ones that ever win here: default, filtered, run length.
STRATEGIES = (zlib.Z_DEFAULT_STRATEGY, zlib.Z_FILTERED, zlib.Z_RLE)


def _chunk(kind, data):
    return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))


def _filtered(kind, row, above, bpp):
    """One scanline under PNG filter @p kind (0 none, 1 sub, 2 up, 3 average, 4 Paeth)."""
    if kind == 0:
        return bytes(row)
    left = bytes(bpp) + row
    if kind == 1:
        return bytes((x - a) & 255 for x, a in zip(row, left))
    if kind == 2:
        return bytes((x - b) & 255 for x, b in zip(row, above))
    if kind == 3:
        return bytes((x - ((a + b) >> 1)) & 255 for x, a, b in zip(row, left, above))
    out = bytearray()
    for x, a, b, c in zip(row, left, above, bytes(bpp) + above):
        pa, pb, pc = abs(b - c), abs(a - c), abs(a + b - 2 * c)
        out.append((x - (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255)
    return bytes(out)


def _scanlines(raw, stride, bpp):
    """The filtered image data worth trying: unfiltered, each row against the one above, and each
    row under the filter that leaves the smallest residue."""
    plain, up, best = bytearray(), bytearray(), bytearray()
    above = bytes(stride)
    for y in range(0, len(raw), stride):
        row = raw[y:y + stride]
        lines = [_filtered(kind, row, above, bpp) for kind in range(5)]
        pick = min(range(5), key=lambda kind: sum(v if v < 128 else 256 - v for v in lines[kind]))
        plain += b"\0" + lines[0]
        up += b"\2" + lines[2]
        best += bytes([pick]) + lines[pick]
        above = row
    return plain, up, best


def _packed(indices, width, bits):
    """Palette indices as scanlines of @p bits each, every row padded to a byte."""
    if bits == 8:
        return bytes(indices)
    per_byte = 8 // bits
    out = bytearray()
    for y in range(0, len(indices), width):
        row = indices[y:y + width]
        row += [0] * (-width % per_byte)
        for i in range(0, len(row), per_byte):
            byte = 0
            for index in row[i:i + per_byte]:
                byte = byte << bits | index
            out.append(byte)
    return bytes(out)


def _forms(width, pixels):
    """(color type, bits, raw scanlines, stride, bytes per pixel, chunks before the data) of each
    way to store the pixels exactly."""
    colors = set(pixels)
    if all(r == g == b for r, g, b, _ in colors):
        yield GRAY_ALPHA, 8, bytes(v for p in pixels for v in (p[0], p[3])), 2 * width, 2, b""
    else:
        yield RGBA, 8, bytes(v for p in pixels for v in p), 4 * width, 4, b""
    if len(colors) > 256:
        return
    # Opaque colors last, so the alpha table stops short of them.
    palette = sorted(colors, key=lambda p: (p[3], p))
    index = {color: i for i, color in enumerate(palette)}
    bits = next(b for b in (1, 2, 4, 8) if len(palette) <= 1 << b)
    alphas = bytes(p[3] for p in palette).rstrip(b"\xff")
    head = _chunk(b"PLTE", bytes(v for p in palette for v in p[:3]))
    if alphas:
        head += _chunk(b"tRNS", alphas)
    yield PALETTE, bits, _packed([index[p] for p in pixels], width, bits), (width * bits + 7) // 8, 1, head


def limit_colors(width, height, rgba, limit=256):
    """@p rgba with at most @p limit colors, so it can be stored as a palette; unchanged when it
    has no more than that already. A color filling a flat area stays exact, where a shift would
    show; the rest are matched as drawn, weighted by their alpha, by k-means from Pillow's octree."""
    import numpy as np
    from PIL import Image

    pixels = np.frombuffer(rgba, np.uint8).reshape(-1, 4)
    colors, which, count = np.unique(pixels, axis=0, return_inverse=True, return_counts=True)
    if len(colors) <= limit:
        return rgba

    def drawn(c):
        c = c.astype(np.float64)
        return np.concatenate([c[:, :3] * c[:, 3:] / 255, c[:, 3:]], axis=1)

    seen, weight = drawn(colors), np.sqrt(count)
    octree = Image.frombytes("RGBA", (width, height), rgba).quantize(
        limit, method=Image.Quantize.FASTOCTREE, dither=Image.Dither.NONE).convert("RGBA")
    centers = drawn(np.unique(np.asarray(octree).reshape(-1, 4), axis=0))
    flat = np.argsort(-count, kind="stable")[:limit // 2]
    flat = flat[count[flat] >= FLAT_PIXELS]
    centers = np.concatenate([seen[flat], centers])[:limit]
    if len(centers) < limit:
        spread = np.linspace(0, len(seen) - 1, limit - len(centers)).astype(int)
        centers = np.concatenate([centers, seen[spread]])

    def nearest():
        gap = (seen ** 2).sum(1)[:, None] - 2 * seen @ centers.T + (centers ** 2).sum(1)[None]
        label = gap.argmin(1)
        return label, np.maximum(gap[np.arange(len(seen)), label], 0)

    for _ in range(14):
        label, error = nearest()
        total = np.bincount(label, weight, limit)
        for k in range(4):
            mean = np.bincount(label, weight * seen[:, k], limit) / np.maximum(total, 1e-9)
            centers[:, k] = np.where(total > 0, mean, centers[:, k])
        # A center nothing chose moves to the color the others serve worst.
        unused = np.flatnonzero(total == 0)
        centers[unused] = seen[np.argsort(-error * weight, kind="stable")[:len(unused)]]
        centers[:len(flat)] = seen[flat]
    label, _ = nearest()
    alpha = centers[:, 3:]
    straight = np.where(alpha > 0, centers[:, :3] * 255 / np.maximum(alpha, 1e-6), 0)
    palette = np.concatenate([straight, alpha], axis=1).round().clip(0, 255).astype(np.uint8)
    return palette[label][which.ravel()].tobytes()


def encode(width, height, rgba):
    """The smallest PNG that decodes to exactly @p rgba (width * height * 4 bytes)."""
    channels = [rgba[c::4] for c in range(4)]
    pixels = list(zip(*channels))
    best = None
    for color_type, bits, raw, stride, bpp, head in _forms(width, pixels):
        for lines in _scanlines(raw, stride, bpp):
            for strategy in STRATEGIES:
                deflate = zlib.compressobj(9, zlib.DEFLATED, 15, 9, strategy)
                data = deflate.compress(lines) + deflate.flush()
                if best is None or len(head) + len(data) < len(best[2]) + len(best[3]):
                    best = (color_type, bits, head, data)
    color_type, bits, head, data = best
    ihdr = struct.pack(">IIBBBBB", width, height, bits, color_type, 0, 0, 0)
    return b"\x89PNG\r\n\x1a\n" + _chunk(b"IHDR", ihdr) + head + _chunk(b"IDAT", data) + _chunk(b"IEND", b"")
