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
    the saved values and so has to be moved, and so does a block split in two
    (a SAVE_CONFIG run after such an include), which Klipper discards whole."""
    lines = text.splitlines(True)
    if helix_config.autosave_header_count([l.rstrip("\r\n") for l in lines]) > 1:
        return False
    return _above_header(text, line)


def _above_header(text: str, line: str) -> bool:
    """True when `line` sits above the SAVE_CONFIG header (anywhere without one)."""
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


class IncludeAdd:
    """What adding an include does to printer.cfg's text: `text` is the new
    file (None when the include is already there), `repair` what
    repair_autosave changed in Klipper's block, and `edits_block` whether
    Klipper's SAVE_CONFIG block is rewritten or our lines leave it."""

    def __init__(self, text: Optional[str], repair: helix_config.AutosaveRepair,
                 edits_block: bool) -> None:
        self.text = text
        self.repair = repair
        self.edits_block = edits_block

    def message(self) -> str:
        """What was done to Klipper's block, and the restart it needs: Klipper
        keeps its own copy of the block until it restarts, and a SAVE_CONFIG
        before then writes that copy over the edit. The restart stays with the
        screen, which knows the printer's own way of restarting."""
        if not self.edits_block:
            return ""
        done = self.repair.message() or "moved the include above the SAVE_CONFIG block"
        return done + "; Klipper must be restarted before any SAVE_CONFIG"


def plan_include(text: str, marker: str, line: str) -> IncludeAdd:
    """The marker and include added above the SAVE_CONFIG block (Klipper
    discards the saved values when anything but the block follows its
    header), or at the end when there is none; `text` None when the include
    is already there. Steps, in order: our lines below the header go,
    repair_autosave makes what is below the header one block Klipper reads
    (merging split blocks, moving any other line above it), a user's own
    include above the block stands in for ours, a marker left behind by a
    hand-removed include is dropped, then the pair is inserted. The file
    never carries two of either."""
    lines = text.splitlines(True)
    header = _header_at(lines)
    ours = (marker, line)
    ours_below = header is not None and any(l.strip() in ours for l in lines[header:])
    if include_present(text, line) and not ours_below:
        return IncludeAdd(None, helix_config.AutosaveRepair(text), False)
    added = _plan_include(text, lines, header, ours_below, marker, line)
    if added.text == text:
        # Nothing would change (an unreadable block repair_autosave leaves as is).
        added.text = None
    return added


def _plan_include(text: str, lines: list, header: Optional[int], ours_below: bool,
                  marker: str, line: str) -> IncludeAdd:
    if ours_below:
        lines = lines[:header] + [l for l in lines[header:] if l.strip() not in (marker, line)]
    repair = helix_config.repair_autosave("".join(lines))
    edits_block = repair.changed or ours_below
    text = repair.text
    if _above_header(text, line):
        return IncludeAdd(text, repair, edits_block)
    lines = text.splitlines(True)
    if any(l.strip() == marker for l in lines):
        lines = [l for l in lines if l.strip() != marker]
    header = _header_at(lines)
    block = [marker + "\n", line + "\n"]
    if header is None:
        if lines and not lines[-1].endswith("\n"):
            lines[-1] += "\n"
        return IncludeAdd("".join(lines + block), repair, edits_block)
    # Stay clear of the blank line Klipper writes before its header.
    at = header
    while at > 0 and not lines[at - 1].strip():
        at -= 1
    return IncludeAdd("".join(lines[:at] + block + lines[at:]), repair, edits_block)


def add_include(text: str, marker: str, line: str) -> Optional[str]:
    """plan_include's new text: None when the include is already there."""
    return plan_include(text, marker, line).text


class PrinterCfgMoved(Exception):
    """printer.cfg changed between the read and the write."""


def backup_block_edit(root: Path, text: str, now: float) -> None:
    """Keep a timestamped copy of printer.cfg's text in .helix_backups (the
    newest BACKUPS_KEPT stay, this one always), before Klipper's SAVE_CONFIG
    block is edited: the single rolling backup beside the file is overwritten
    by the next write."""
    backup = helix_config.write_backup(root, "printer.cfg", text.encode("utf-8"), now)
    helix_config.prune_backups(root, "printer.cfg", exclude=backup)


def write_checked(path: Path, text: str, new_text: str, edits_block: bool, now: float,
                  write: Optional[Callable[[Path, str, str], None]] = None) -> None:
    """Write `new_text` over `text`, the file as it was read: the file is read
    again first, so a change made while the edit was prepared is refused
    (PrinterCfgMoved) and not overwritten. An edit to Klipper's block keeps a
    timestamped backup first."""
    if helix_gcode_reader.read_file_text(str(path)) != text:
        raise PrinterCfgMoved("printer.cfg changed while the edit was prepared")
    if edits_block:
        backup_block_edit(Path(path).parent, text, now)
    (write or write_change)(path, text, new_text)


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
