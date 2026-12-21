# SPDX-License-Identifier: GPL-3.0-or-later
"""Include lines the plugin adds to printer.cfg.

A feature that needs Klipper to read files the plugin writes adds two lines
to printer.cfg: a marker naming who added it, and an [include <dir>/*.cfg].
Both are matched on their stripped text, so whitespace never defeats a
removal and a user's own include of the same directory in any other spelling
is never taken for ours. Each feature passes its own pair, so removing one
never touches another's.
"""

from __future__ import annotations

import os
from pathlib import Path
from typing import Callable, Optional, Tuple

import helix_config
import helix_gcode_reader

# printer.cfg's single rolling backup, beside the file.
BACKUP_SUFFIX = ".helixscreen-bak"


def include_present(text: str, line: str) -> bool:
    """True when the include is there and Klipper reads it: an include below
    the SAVE_CONFIG header counts as absent, because it makes Klipper discard
    the saved values and so has to be moved."""
    lines = text.splitlines(True)
    header = _header_at(lines)
    return any(l.strip() == line for l in (lines if header is None else lines[:header]))


def strip_include(text: str, marker: str, line: str) -> Tuple[str, int]:
    """`text` without the marker and include, and how many lines went."""
    lines = text.splitlines(True)
    kept = [l for l in lines if l.strip() not in (marker, line)]
    return "".join(kept), len(lines) - len(kept)


def _header_at(lines: list) -> Optional[int]:
    """Where the SAVE_CONFIG header sits in `lines` (line endings kept)."""
    return helix_config.find_autosave_header([l.rstrip("\r\n") for l in lines])


def add_include(text: str, marker: str, line: str) -> Optional[str]:
    """`text` with the marker and include added above the SAVE_CONFIG block
    (Klipper discards the saved values when anything but the block follows its
    header), or at the end when there is none. Returns None when the include
    is already there. A marker left behind by a hand-removed include is
    dropped first, so the file never carries two; an include sitting below
    the header moves above it and nothing else changes."""
    lines = text.splitlines(True)
    header = _header_at(lines)
    ours_below = header is not None and any(
        l.strip() in (marker, line) for l in lines[header:])
    if include_present(text, line) and not ours_below:
        return None
    if ours_below:
        lines = lines[:header] + [l for l in lines[header:] if l.strip() not in (marker, line)]
    if ours_below and include_present("".join(lines), line):
        # Ours was below the header and the same include already sits above.
        return "".join(lines)
    if any(l.strip() == marker for l in lines):
        lines = [l for l in lines if l.strip() != marker]
        header = _header_at(lines)
    block = [marker + "\n", line + "\n"]
    if header is None:
        if lines and not lines[-1].endswith("\n"):
            lines[-1] += "\n"
        return "".join(lines + block)
    # Stay clear of the blank line Klipper writes before its header.
    at = header
    while at > 0 and not lines[at - 1].strip():
        at -= 1
    return "".join(lines[:at] + block + lines[at:])


def write_change(path: Path, old_text: str, new_text: str,
                 replace: Callable[[str, str], None] = os.replace) -> None:
    """Back `path` up to its single rolling backup beside it, then write
    `new_text` atomically. The backup is the text the caller read, so it is
    the file as it stood; a failure at any point leaves `path` as it was, and
    a half-written config never exists."""
    backup = Path(path).with_name(Path(path).name + BACKUP_SUFFIX)
    with open(str(backup), "wb") as f:
        f.write(old_text.encode("utf-8"))
        f.flush()
        os.fsync(f.fileno())
    helix_gcode_reader.atomic_write_text(str(path), new_text, replace=replace)
