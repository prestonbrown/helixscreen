# SPDX-License-Identifier: GPL-3.0-or-later
"""scripts/esp32_serial_snapshot.py: parsing a serial dump and the RGB565 -> PNG step."""
import base64
import importlib.util
import struct
import zlib
from pathlib import Path

import pytest

SCRIPT = Path(__file__).resolve().parents[2] / "scripts" / "esp32_serial_snapshot.py"
spec = importlib.util.spec_from_file_location("snap", SCRIPT)
snap = importlib.util.module_from_spec(spec)
spec.loader.exec_module(snap)


def dump_lines(pixels: bytes, w: int, h: int, noise: bool = True) -> list[str]:
    comp = zlib.compressobj(6, zlib.DEFLATED, -15)
    data = comp.compress(pixels) + comp.flush()
    chunks = [data[i:i + 57] for i in range(0, len(data), 57)]
    lines = ["I (100) app_boot: boot noise",
             f"=====HELIX-SNAP {w} {h} RGB565 DEFLATE {len(data)} {zlib.crc32(data):08x} {len(chunks)}"]
    for seq, chunk in enumerate(chunks):
        lines.append(snap_line(seq, chunk))
        if noise:
            lines.append("W (200) lvgl_glue: a log line from another task")
    lines.append(f"=====HELIX-SNAP-END {len(data)}")
    return lines


def snap_line(seq: int, chunk: bytes) -> str:
    crc = zlib.crc32(chunk, zlib.crc32(f"{seq} ".encode()))
    return f"SNAP:{seq} {crc:08x} {base64.b64encode(chunk).decode()}"


def decode(lines: list[str]) -> tuple[int, int, bytes]:
    w, h, data, missing = snap.parse_dump(lines)
    assert missing == []
    return w, h, snap.decode_pixels(w, h, data)


PIXELS = struct.pack("<6H", 0xF800, 0x07E0, 0x001F, 0xFFFF, 0x0000, 0x8410)
NOISY = bytes(range(256)) * 40  # incompressible enough to span many lines


def test_a_dump_with_interleaved_logs_round_trips():
    assert decode(dump_lines(PIXELS, 3, 2)) == (3, 2, PIXELS)


def test_rgb565_expands_to_full_range_rgb():
    png = snap.rgb565_to_png(struct.pack("<2H", 0xF800, 0xFFFF), 2, 1)
    idat = png[png.index(b"IDAT") + 4:]
    rows = zlib.decompress(idat[:struct.unpack(">I", png[png.index(b"IDAT") - 4:png.index(b"IDAT")])[0]])
    assert rows == bytes([0, 255, 0, 0, 255, 255, 255])


def test_a_truncated_dump_reports_the_lines_it_lacks():
    lines = dump_lines(NOISY, 80, 64, noise=False)
    count = int(lines[1].split()[-1])
    del lines[-3:]  # the last two payload lines and the end marker never arrived
    assert snap.parse_dump(lines)[3] == [count - 2, count - 1]


class FakePort:
    """Answers "snap" with the next scripted dump and "snapline N" from replies[N]."""

    def __init__(self, dumps, replies=None):
        self.dumps, self.replies, self.out, self.writes = list(dumps), replies or {}, b"", []

    def write(self, data):
        cmd = data.decode().strip()
        self.writes.append(cmd)
        if cmd == "snap" and self.dumps:
            self.out += ("\n".join(self.dumps.pop(0)) + "\n").encode()
        elif cmd.startswith("snapline "):
            queue = self.replies.get(int(cmd.split()[1]), [])
            if queue and (reply := queue.pop(0)):
                self.out += (reply + "\n").encode()

    def read(self, n):
        data, self.out = self.out[:n], self.out[n:]
        return data


def capture(port, **kw):
    return snap.capture(port, timeout=1.0, line_wait=0.05, **kw)


def test_a_damaged_line_is_resent_and_the_dump_decodes():
    lines = dump_lines(NOISY, 80, 64, noise=False)
    good = lines[5]
    lines[5] = good[:30] + "I (1) wifi: noise"
    port = FakePort([lines], {3: [None, good]})  # first resend lost, second arrives
    w, h, data = capture(port)
    assert snap.decode_pixels(w, h, data) == NOISY
    assert port.writes.count("snapline 3") == 2


