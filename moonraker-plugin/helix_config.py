# SPDX-License-Identifier: GPL-3.0-or-later
"""
Klipper config read and edit for the HelixPrint plugin.

server.helix.config reads the config the way Klipper does (klippy/configfile.py):
includes are read where their line stands, relative to the including file,
globbed and sorted; a glob that matches nothing is legal and a missing plain
include is an error; each run of lines between includes is parsed on its own,
so a section never continues across an include; the SAVE_CONFIG block at the
end of the root file is read after everything else. Stock Klipper and Kalico
comment out each SAVE_CONFIG option the regular config also defines before
appending the block (PrinterConfig._strip_duplicates), so there the regular
definition wins and the block supplies only what the regular config leaves
undefined. Some builds skip that step (OpenCentauri's COSMOS Kalico patches it
out), and there the block's value wins over the regular one, includes
included. Each option comes back with the file and line that define it as
stock Klipper reads it, every section included, whether or not Klipper used it.

server.helix.config_edit writes edits addressed by (section, option) into the
file and line that define the option, atomically (temp file, fsync, rename)
after a timestamped backup, and returns a unified diff. An edit to an option
the SAVE_CONFIG block also defines deletes the block's copy in the same write,
so the edit takes effect under either reading; stock Klipper's own SAVE_CONFIG
drops that copy the same way. It refuses an option only the SAVE_CONFIG block
defines, since that block belongs to Klipper, and an edit whose `expect` no
longer matches the option's current value. It never restarts Klipper: the
screen decides on FIRMWARE_RESTART.

The parsing and planning functions here are pure and import nothing from
Moonraker; HelixConfig wires them to endpoints.
"""

from __future__ import annotations

import asyncio
import configparser
import difflib
import glob
import io
import logging
import os
import re
import time
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional, Set, Tuple

import helix_gcode_reader as reader

CONFIG_EDIT_FEATURE = "config_edit"
# 2: `edits` is read as sent (a list of objects); 1 read it with get_list,
# which refuses anything but strings.
CONFIG_EDIT_FEATURE_VERSION = 2

# The file Klipper starts from, relative to Moonraker's config root.
ROOT_FILE = "printer.cfg"

# Backups live under this directory of the config root, at the edited file's
# own relative path: .helix_backups/conf.d/probe.cfg.helixbak-20261022-101500.
# Klipper's include globs never match a dot directory, so no [include dir/*]
# can read a backup as config.
BACKUP_DIR = ".helix_backups"
BACKUP_INFIX = ".helixbak-"
BACKUP_STAMP_FORMAT = "%Y%m%d-%H%M%S"
# Backups kept per file; older ones are deleted after each write.
BACKUPS_KEPT = 5

# Indent for continuation lines of a value written as several lines, when the
# option had none to copy.
CONTINUATION_INDENT = "  "

AUTOSAVE_HEADER_LINES = (
    "#*# <---------------------- SAVE_CONFIG ---------------------->",
    "#*# DO NOT EDIT THIS BLOCK OR BELOW. The contents are auto-generated.",
    "#*#",
)

# configparser's section header and option patterns (RawConfigParser.SECTCRE
# and OPTCRE without allow_no_value), as Klipper's parser applies them.
_SECTCRE = re.compile(r"\[(?P<header>.+)\]")
_OPTCRE = re.compile(r"(?P<option>.*?)\s*(?P<vi>[=:])\s*(?P<value>.*)$")


# The shared file-text read and atomic text write live in helix_gcode_reader,
# the one sibling every config-writing module already depends on; these names
# stay for this module's callers.
read_file_text = reader.read_file_text


class ConfigEditRefused(Exception):
    """An edit the plugin will not write. `code` names the rule: autosave,
    moved, outside_root, invalid."""

    def __init__(self, code: str, message: str) -> None:
        super().__init__(message)
        self.code = code


class OptionDef:
    """One definition of an option: where it is and what Klipper reads from it.
    Lines are 1-based."""

    def __init__(self, section: str, option: str, value_lines: List[str], file: str,
                 line: int, autosave: bool, indent: int) -> None:
        self.section = section
        self.option = option
        self.value_lines = value_lines
        self.file = file
        self.line = line
        self.end_line = line
        self.autosave = autosave
        self.indent = indent

    @property
    def value(self) -> str:
        # configparser joins continuation lines with newlines and drops
        # trailing blank ones.
        return "\n".join(self.value_lines).rstrip()

    def to_json(self) -> Dict[str, Any]:
        return {
            "value": self.value,
            "file": self.file,
            "line": self.line,
            "end_line": self.end_line,
            "autosave": self.autosave,
        }


class SectionDef:
    """One [section] header and the last line of its block, in one file."""

    def __init__(self, section: str, file: str, line: int, autosave: bool) -> None:
        self.section = section
        self.file = file
        self.line = line
        self.last_line = line
        self.autosave = autosave

    def to_json(self) -> Dict[str, Any]:
        return {"file": self.file, "line": self.line, "autosave": self.autosave}


class ConfigTree:
    """The config as Klipper reads it. `options` and `sections` are in read
    order; `files` lists each file read, once, in first-read order."""

    def __init__(self) -> None:
        self.files: List[str] = []
        self.options: List[OptionDef] = []
        self.sections: List[SectionDef] = []
        self.errors: List[str] = []

    def effective(self) -> Dict[str, Dict[str, OptionDef]]:
        """Each option's definition stock Klipper uses: the last in the
        regular config, else the SAVE_CONFIG block's."""
        regular: Dict[str, Dict[str, OptionDef]] = {}
        autosave: Dict[str, Dict[str, OptionDef]] = {}
        for opt in self.options:
            target = autosave if opt.autosave else regular
            target.setdefault(opt.section, {})[opt.option] = opt
        result: Dict[str, Dict[str, OptionDef]] = {s: dict(o) for s, o in regular.items()}
        for section, options in autosave.items():
            merged = result.setdefault(section, {})
            for name, opt in options.items():
                if name not in merged:
                    merged[name] = opt
        return result

    def option(self, section: str, option: str) -> Optional[OptionDef]:
        return self.effective().get(section, {}).get(option)

    def autosave_options(self, section: str, option: str) -> List[OptionDef]:
        """The SAVE_CONFIG block's definitions of `option` in `section`."""
        return [o for o in self.options
                if o.autosave and o.section == section and o.option == option]

    def last_regular_section(self, section: str) -> Optional[SectionDef]:
        found = None
        for sec in self.sections:
            if sec.section == section and not sec.autosave:
                found = sec
        return found

    def section_names(self) -> List[str]:
        names: List[str] = []
        for sec in self.sections:
            if sec.section not in names:
                names.append(sec.section)
        return names

    def to_json(self, section: Optional[str] = None) -> Dict[str, Any]:
        effective = self.effective()
        sections: Dict[str, Any] = {}
        for name in self.section_names():
            if section is not None and name != section:
                continue
            sections[name] = {
                "options": {o: d.to_json() for o, d in effective.get(name, {}).items()},
                "defined_in": [s.to_json() for s in self.sections if s.section == name],
            }
        return {
            "root": ROOT_FILE,
            "files": list(self.files),
            "sections": sections,
            "errors": list(self.errors),
        }


# ============================================================================
# Reading
# ============================================================================

def find_autosave_header(lines: List[str]) -> Optional[int]:
    """Index of the first SAVE_CONFIG header in `lines`, the way Klipper finds
    it (after a newline, so never on the first line), or None."""
    header = len(AUTOSAVE_HEADER_LINES)
    for i in range(1, len(lines) - header + 1):
        if tuple(lines[i:i + header]) == AUTOSAVE_HEADER_LINES:
            return i
    return None


def _is_autosave_line(line: str) -> bool:
    # _find_autosave_data's rule for a line below the header.
    return line.startswith("#*#") and (len(line) < 4 or line.startswith("#*# "))


def split_autosave(lines: List[str]) -> Optional[int]:
    """Index of the first SAVE_CONFIG header line in the root file's lines, or
    None when there is no block or Klipper would read it as corrupted (and so
    as plain comments)."""
    header = len(AUTOSAVE_HEADER_LINES)
    start = find_autosave_header(lines)
    if start is None:
        return None
    if any(line.startswith("#*# ") for line in lines[:start]):
        return None
    body = lines[start + header:]
    while body and not body[0].strip():
        body = body[1:]
    while body and not body[-1].strip():
        body = body[:-1]
    if not all(_is_autosave_line(line) for line in body):
        return None
    return start


def autosave_header_count(lines: List[str]) -> int:
    """How many SAVE_CONFIG headers sit at or below the first one (lines
    without their line ends). More than one is a split block: Klipper
    discards all of them."""
    start = find_autosave_header(lines)
    if start is None:
        return 0
    header = len(AUTOSAVE_HEADER_LINES)
    return sum(1 for i in range(start, len(lines) - header + 1)
               if tuple(lines[i:i + header]) == AUTOSAVE_HEADER_LINES)


class AutosaveRepair:
    """What repair_autosave changed: `text` is the repaired file, `changed`
    whether it differs, `blocks` how many SAVE_CONFIG blocks it found, `moved`
    the non-autosave lines it took from below the header to above it, and
    `overridden` the "section: option" names a later block redefined."""

    def __init__(self, text: str) -> None:
        self.text = text
        self.changed = False
        self.blocks = 0
        self.moved: List[str] = []
        self.overridden: List[str] = []
        self.error: Optional[str] = None

    def to_json(self) -> Dict[str, Any]:
        return {"blocks": self.blocks, "moved": list(self.moved),
                "overridden": list(self.overridden)}

    def message(self) -> str:
        parts = []
        if self.blocks > 1:
            parts.append("merged %d SAVE_CONFIG blocks into one" % self.blocks)
        if self.moved:
            parts.append("moved %d line(s) from below the SAVE_CONFIG block to above it"
                         % len(self.moved))
        return "; ".join(parts)


def _merged_autosave_lines(blocks: List[List[str]]) -> Tuple[List[str], List[str]]:
    """The body lines of one SAVE_CONFIG block holding every block's options,
    read the way Klipper reads its autosave (each line cut at '#', a
    strict=False configparser, so a repeated section continues and a repeated
    option keeps its place and takes the later value) and written the way
    cmd_SAVE_CONFIG writes it; and the "section: option" names redefined."""
    parser = configparser.RawConfigParser(strict=False, inline_comment_prefixes=(";", "#"))
    seen: Dict[Tuple[str, str], str] = {}
    overridden: List[str] = []
    data: List[str] = []
    for block in blocks:
        text = "\n".join(line[4:].split("#", 1)[0] for line in block)
        one = configparser.RawConfigParser(strict=False, inline_comment_prefixes=(";", "#"))
        one.read_string(text)
        for section in one.sections():
            for option, value in one.items(section):
                key = (section, option)
                if key in seen and seen[key] != value \
                        and "%s: %s" % key not in overridden:
                    overridden.append("%s: %s" % key)
                seen[key] = value
        data.append(text)
    parser.read_string("\n".join(data))
    out = io.StringIO()
    parser.write(out)
    body = [("#*# " + l).strip() for l in out.getvalue().strip().split("\n")]
    return ([] if body == ["#*#"] else body), overridden


def repair_autosave(text: str) -> AutosaveRepair:
    """`text` with everything from the first SAVE_CONFIG header on made into
    one block Klipper reads, when Klipper would discard it now. Two or more
    blocks (a SAVE_CONFIG run while Klipper discarded the first) merge into
    one, later values winning, written as SAVE_CONFIG writes its block. Any
    other line found below the header (an include, the user's own config)
    moves above the block in its order, never deleted; blank lines between
    blocks go. A file whose lines above the header carry "#*# " (corrupt to
    Klipper whatever is below) or whose block is already read is unchanged."""
    result = AutosaveRepair(text)
    raw = text.splitlines(True)
    lines = [l.rstrip("\r\n") for l in raw]
    start = find_autosave_header(lines)
    if start is None:
        return result
    header = len(AUTOSAVE_HEADER_LINES)
    result.blocks = autosave_header_count(lines)
    if any(line.startswith("#*# ") for line in lines[:start]):
        return result
    if split_autosave(lines) is not None and result.blocks == 1:
        return result
    blocks: List[List[str]] = []
    moved: List[str] = []
    i = start
    while i < len(lines):
        if tuple(lines[i:i + header]) == AUTOSAVE_HEADER_LINES:
            blocks.append([])
            i += header
            continue
        line = lines[i]
        if _is_autosave_line(line):
            blocks[-1].append(line)
        elif line.strip():
            moved.append(line)
        i += 1
    if len(blocks) > 1:
        try:
            body, result.overridden = _merged_autosave_lines(blocks)
        except configparser.Error as e:
            # Blocks configparser cannot read stay as they are, for a person.
            result.error = str(e)
            return result
    else:
        body = blocks[0]
        while body and body[0] == "#*#":
            body = body[1:]
        while body and body[-1] == "#*#":
            body = body[:-1]
    nl = "\r\n" if "\r\n" in text else "\n"
    # cmd_SAVE_CONFIG's layout: the regular part right-stripped, one blank
    # line, the header, the body, a final newline.
    regular = "".join(raw[:start]).rstrip()
    above = ([regular] if regular else []) + moved
    out = nl.join(above) + nl + nl + nl.join(list(AUTOSAVE_HEADER_LINES) + body) + nl
    result.moved = moved
    result.text = out
    result.changed = out != text
    return result


_OPTION_RE = re.compile(r"^([A-Za-z0-9_.]+)\s*[:=]")


def included_options(config_dir: Path, text: str,
                     depth: int = 5) -> Set[Tuple[str, str]]:
    """The (section, option) names defined by the files `text` includes
    (`[include <glob>]`, relative to `config_dir`, followed to `depth` levels):
    where Klipper holds the included value, the block's own is not loaded."""
    found: Set[Tuple[str, str]] = set()
    if depth <= 0:
        return found
    section = None
    for line in text.splitlines():
        stripped = line.split("#", 1)[0].rstrip()
        if stripped.startswith("["):
            section = stripped.strip("[] ")
            if section.startswith("include "):
                pattern = section[len("include "):].strip()
                for path in sorted(glob.glob(os.path.join(str(config_dir), pattern))):
                    try:
                        with open(path, encoding="utf-8") as f:
                            body = f.read()
                    except (OSError, UnicodeDecodeError):
                        continue
                    found |= _defined_options(body)
                    found |= included_options(Path(os.path.dirname(path)), body, depth - 1)
                section = None
    return found


def _defined_options(text: str) -> Set[Tuple[str, str]]:
    """The (section, option) names `text` defines, as Klipper reads them."""
    out: Set[Tuple[str, str]] = set()
    section = None
    for line in text.splitlines():
        stripped = line.split("#", 1)[0].rstrip()
        if stripped.startswith("["):
            section = stripped.strip("[] ")
        elif section is not None and not line[:1].isspace():
            m = _OPTION_RE.match(stripped)
            if m:
                out.add((section, m.group(1).lower()))
    return out


def autosave_values(text: str,
                    skip: Optional[Set[Tuple[str, str]]] = None) -> Dict[str, Dict[str, str]]:
    """The options Klipper reads from the SAVE_CONFIG block of `text`
    ({section: {option: value}}, as the loaded `configfile` config shows them):
    the block's own, minus any option the regular config above the header also
    defines (or `skip` names, the options an included file defines), where
    Klipper keeps the regular value. Empty without a readable block."""
    lines = [l.rstrip("\r\n") for l in text.splitlines(True)]
    start = find_autosave_header(lines)
    if start is None or split_autosave(lines) is None:
        return {}
    regular = _defined_options("\n".join(lines[:start])) | (skip or set())
    body = [l[4:].split("#", 1)[0] for l in lines[start + len(AUTOSAVE_HEADER_LINES):]
            if _is_autosave_line(l)]
    parser = configparser.RawConfigParser(strict=False, inline_comment_prefixes=(";", "#"))
    try:
        parser.read_string("\n".join(body))
    except configparser.Error:
        return {}
    out: Dict[str, Dict[str, str]] = {}
    for sec in parser.sections():
        for option, value in parser.items(sec):
            if (sec, option) not in regular:
                out.setdefault(sec, {})[option] = value.strip()
    return out


def _strip_comment(raw: str) -> Tuple[str, bool]:
    """A line as configparser sees it once Klipper has cut it at the first
    '#': its value text, and whether configparser read a ';' comment on it
    (a line Klipper emptied is a blank line to configparser, not a comment)."""
    pos = raw.find("#")
    line = raw[:pos] if pos >= 0 else raw
    if line.strip().startswith(";"):
        return "", True
    # An inline ';' needs whitespace before it.
    index = -1
    while True:
        index = line.find(";", index + 1)
        if index == -1:
            break
        if index == 0 or line[index - 1].isspace():
            return line[:index].strip(), True
    return line.strip(), False


class _Chunk:
    """configparser's state over one run of lines Klipper parses as a unit."""

    def __init__(self, tree: ConfigTree) -> None:
        self.tree = tree
        self.section: Optional[SectionDef] = None
        self.option: Optional[OptionDef] = None
        self.indent_level = 0

    def feed(self, raw: str, file: str, lineno: int, autosave: bool) -> None:
        value, comment = _strip_comment(raw)
        if not value:
            if not comment and self.section is not None and self.option is not None:
                self.option.value_lines.append("")
            return
        indent = len(raw) - len(raw.lstrip())
        if self.section is not None and self.option is not None and indent > self.indent_level:
            self.option.value_lines.append(value)
            self.option.end_line = lineno
            self.section.last_line = lineno
            return
        self.indent_level = indent
        mo = _SECTCRE.match(value)
        if mo:
            self.section = SectionDef(mo.group("header"), file, lineno, autosave)
            self.tree.sections.append(self.section)
            self.option = None
            return
        if self.section is None:
            self.tree.errors.append(f"{file}:{lineno}: option outside any section")
            return
        mo = _OPTCRE.match(value)
        name = mo.group("option").rstrip().lower() if mo else ""
        if not name:
            self.tree.errors.append(f"{file}:{lineno}: not an option")
            self.option = None
            return
        self.option = OptionDef(self.section.section, name, [mo.group("value").strip()],
                                file, lineno, autosave, indent)
        self.tree.options.append(self.option)
        self.section.last_line = lineno


def _display_path(path: str, root_dir: str) -> str:
    rel = os.path.relpath(path, root_dir)
    if rel == os.pardir or rel.startswith(os.pardir + os.sep):
        return path
    return rel.replace(os.sep, "/")


def read_config(root_dir: Path, read_text: Optional[Callable[[str], str]] = None,
                root_file: str = ROOT_FILE) -> ConfigTree:
    """The include-resolved config under `root_dir`, as Klipper reads it.
    `read_text` reads a file by absolute path (the edit planner passes one
    that serves its in-memory copies); a file it cannot read is an error in
    the tree, never an exception."""
    tree = ConfigTree()
    root_abs = os.path.abspath(str(root_dir))
    reader = read_text or read_file_text
    reading: List[str] = []

    def load(path: str) -> Optional[List[str]]:
        try:
            data = reader(path)
        except (OSError, UnicodeDecodeError) as e:
            tree.errors.append(f"{_display_path(path, root_abs)}: {e}")
            return None
        return data.replace("\r\n", "\n").split("\n")

    def parse_file(path: str, lines: List[str], chunk: _Chunk,
                   autosave_at: Optional[int]) -> _Chunk:
        name = _display_path(path, root_abs)
        if name not in tree.files:
            tree.files.append(name)
        reading.append(path)
        end = autosave_at if autosave_at is not None else len(lines)
        for index in range(end):
            raw = lines[index]
            cut = raw.find("#")
            line = raw[:cut] if cut >= 0 else raw
            mo = _SECTCRE.match(line)
            header = mo.group("header") if mo else None
            if header is not None and header.startswith("include "):
                spec = header[8:].strip()
                include_files(path, spec, index + 1)
                chunk = _Chunk(tree)
                continue
            chunk.feed(raw, name, index + 1, False)
        reading.pop()
        return chunk

    def include_files(source: str, spec: str, lineno: int) -> None:
        pattern = os.path.join(os.path.dirname(source), spec)
        # Klipper's own glob: no recursive=True, so ** is one path segment.
        matches = sorted(p for p in glob.glob(pattern) if os.path.isfile(p))
        if not matches and not glob.has_magic(pattern):
            tree.errors.append(
                f"{_display_path(source, root_abs)}:{lineno}: include file "
                f"'{spec}' does not exist"
            )
            return
        for match in matches:
            target = os.path.abspath(match)
            if target in reading:
                tree.errors.append(
                    f"{_display_path(source, root_abs)}:{lineno}: recursive include of "
                    f"'{spec}'"
                )
                continue
            lines = load(target)
            if lines is not None:
                parse_file(target, lines, _Chunk(tree), None)

    root_path = os.path.join(root_abs, root_file)
    lines = load(root_path)
    if lines is None:
        return tree
    autosave_at = split_autosave(lines)
    chunk = parse_file(root_path, lines, _Chunk(tree), autosave_at)
    if autosave_at is not None:
        name = _display_path(root_path, root_abs)
        for index in range(autosave_at + len(AUTOSAVE_HEADER_LINES), len(lines)):
            raw = lines[index]
            if not raw.startswith("#*#"):
                continue
            chunk.feed(raw[4:], name, index + 1, True)
    return tree


# ============================================================================
# Planning edits
# ============================================================================

# Characters that would end a section header or an option name early, or start
# a comment or another line, when written into a config file
_SECTION_FORBIDDEN = frozenset("\r\n[]#;")
_OPTION_FORBIDDEN = _SECTION_FORBIDDEN | frozenset("=: \t")


def _valid_name(name: str, forbidden: frozenset) -> bool:
    return not any(c in forbidden or ord(c) < 32 for c in name)


def _parse_edit(raw: Any) -> Dict[str, Any]:
    if not isinstance(raw, dict):
        raise ConfigEditRefused("invalid", "each edit must be an object")
    section = raw.get("section")
    option = raw.get("option")
    action = raw.get("action", "set")
    if not isinstance(section, str) or not section:
        raise ConfigEditRefused("invalid", "edit has no section")
    if not isinstance(option, str) or not option.strip():
        raise ConfigEditRefused("invalid", f"[{section}] edit has no option")
    if not _valid_name(section, _SECTION_FORBIDDEN) or section != section.strip():
        raise ConfigEditRefused("invalid", f"section name {section!r} is not one Klipper reads")
    if not _valid_name(option.strip(), _OPTION_FORBIDDEN):
        raise ConfigEditRefused(
            "invalid", f"[{section}] option name {option!r} is not one Klipper reads")
    if action not in ("set", "remove"):
        raise ConfigEditRefused("invalid", f"[{section}] {option}: unknown action '{action}'")
    if "expect" not in raw:
        raise ConfigEditRefused(
            "invalid", f"[{section}] {option}: an edit carries the value it expects to replace"
        )
    expect = raw["expect"]
    if expect is not None and not isinstance(expect, str):
        raise ConfigEditRefused("invalid", f"[{section}] {option}: expect is a string or null")
    value = raw.get("value")
    if action == "set" and not isinstance(value, str):
        raise ConfigEditRefused("invalid", f"[{section}] {option}: set needs a string value")
    return {"section": section, "option": option.strip().lower(), "action": action,
            "value": value, "expect": expect}


def _value_lines(option: str, delimiter_text: str, value: str, indent: str) -> List[str]:
    parts = value.split("\n")
    first = f"{option}{delimiter_text}{parts[0]}".rstrip()
    return [first] + [indent + p if p else "" for p in parts[1:]]


def _comment_tail(raw: str) -> str:
    """The inline comment of a line, with the whitespace before it."""
    pos = raw.find("#")
    for index in range(len(raw)):
        if raw[index] == ";" and index > 0 and raw[index - 1].isspace():
            if pos < 0 or index < pos:
                pos = index
            break
    if pos <= 0:
        return ""
    start = pos
    while start > 0 and raw[start - 1].isspace():
        start -= 1
    return raw[start:]


def _set_lines(lines: List[str], opt: OptionDef, value: str) -> List[str]:
    """`lines` with the definition of `opt` replaced by `value`, keeping its
    key spelling, delimiter and inline comment."""
    raw = lines[opt.line - 1]
    mo = re.match(r"(\s*)(.*?)(\s*[=:]\s*)", raw)
    prefix, key, delimiter = (mo.group(1), mo.group(2), mo.group(3)) if mo else ("", opt.option, ": ")
    if not delimiter.endswith(" ") and value:
        delimiter += " "
    indent = CONTINUATION_INDENT
    if opt.end_line > opt.line:
        follow = lines[opt.line]
        indent = follow[:len(follow) - len(follow.lstrip())] or CONTINUATION_INDENT
    new = _value_lines(prefix + key, delimiter, value, indent)
    if "\n" not in value:
        new[0] += _comment_tail(raw)
    return lines[:opt.line - 1] + new + lines[opt.end_line:]


def _add_lines(lines: List[str], after_line: int, option: str, value: str) -> List[str]:
    new = _value_lines(option, ": ", value, CONTINUATION_INDENT)
    return lines[:after_line] + new + lines[after_line:]


def _remove_lines(lines: List[str], opt: OptionDef) -> List[str]:
    out = list(lines)
    for index in range(opt.line - 1, opt.end_line):
        if out[index].strip():
            out[index] = "#" + out[index]
    return out


def _new_section_lines(lines: List[str], section: str, option: str, value: str) -> List[str]:
    """`lines` of the root file with a new section appended above its
    SAVE_CONFIG block, or at the end."""
    at = split_autosave(lines)
    if at is None:
        at = len(lines)
        while at > 0 and not lines[at - 1].strip():
            at -= 1
    block = ["", f"[{section}]"] + _value_lines(option, ": ", value, CONTINUATION_INDENT)
    if at < len(lines):
        block.append("")
    return lines[:at] + block + lines[at:]


def _drop_autosave_lines(lines: List[str], tree: ConfigTree, section: str,
                         option: str) -> Optional[List[str]]:
    """The root file's `lines` without the SAVE_CONFIG block's definitions of
    `option` in `section`, or None when the block defines none. A block
    section left with no option loses its header and the `#*#` separator line
    after it. Lines are deleted, never commented out: a line in the block that
    does not start with "#*# " makes Klipper read the whole block as
    corrupted."""
    defs = tree.autosave_options(section, option)
    if not defs:
        return None
    drop = set()
    for opt in defs:
        drop.update(range(opt.line - 1, opt.end_line))
    block_start = split_autosave(lines)
    first_body = (block_start + len(AUTOSAVE_HEADER_LINES)) if block_start is not None else 0
    for sec in tree.sections:
        if not sec.autosave or sec.section != section:
            continue
        kept = [o for o in tree.options if o.autosave and o.section == section
                and sec.line < o.line <= sec.last_line and (o.line - 1) not in drop]
        if kept:
            continue
        drop.add(sec.line - 1)
        after, before = sec.last_line, sec.line - 2
        if after < len(lines) and lines[after].strip() == "#*#":
            drop.add(after)
        elif before >= first_body and lines[before].strip() == "#*#":
            drop.add(before)
    return [line for index, line in enumerate(lines) if index not in drop]


class EditPlan:
    """The files an edit list changes: original and new text by display path."""

    def __init__(self) -> None:
        self.original: Dict[str, str] = {}
        self.changed: Dict[str, str] = {}

    def diff(self) -> str:
        out: List[str] = []
        for name in sorted(self.changed):
            out.extend(difflib.unified_diff(
                self.original[name].splitlines(keepends=True),
                self.changed[name].splitlines(keepends=True),
                fromfile=f"a/{name}", tofile=f"b/{name}",
            ))
        return "".join(out)


def plan_edits(root_dir: Path, raw_edits: List[Any],
               read_text: Optional[Callable[[str], str]] = None) -> EditPlan:
    """The new text of every file `raw_edits` touches, applied one after
    another against the config as each leaves it. Raises ConfigEditRefused
    and changes nothing when any edit is refused."""
    if not isinstance(raw_edits, list) or not raw_edits:
        raise ConfigEditRefused("invalid", "no edits")
    edits = [_parse_edit(e) for e in raw_edits]
    root_abs = os.path.abspath(str(root_dir))
    reader = read_text or read_file_text
    plan = EditPlan()

    def path_of(name: str) -> str:
        return name if os.path.isabs(name) else os.path.join(root_abs, name)

    def current_text(path: str) -> str:
        name = _display_path(path, root_abs)
        if name in plan.changed:
            return plan.changed[name]
        return reader(path)

    def lines_of(name: str) -> Tuple[List[str], bool]:
        text = current_text(path_of(name))
        if name not in plan.original:
            plan.original[name] = text
        crlf = "\r\n" in text
        return text.replace("\r\n", "\n").split("\n"), crlf

    def store(name: str, lines: List[str], crlf: bool) -> None:
        text = "\n".join(lines)
        plan.changed[name] = text.replace("\n", "\r\n") if crlf else text

    for edit in edits:
        section, option = edit["section"], edit["option"]
        label = f"[{section}] {option}"
        tree = read_config(Path(root_abs), current_text)
        current = tree.option(section, option)
        if current is not None and current.autosave:
            raise ConfigEditRefused(
                "autosave", f"{label} is in the SAVE_CONFIG block, which Klipper owns"
            )
        found = current.value if current is not None else None
        if found != edit["expect"]:
            raise ConfigEditRefused(
                "moved", f"{label} changed since it was read: expected "
                f"{edit['expect']!r}, found {found!r}"
            )
        target = current.file if current is not None else None
        if target is None:
            sec = tree.last_regular_section(section)
            target = sec.file if sec is not None else ROOT_FILE
        if os.path.isabs(target):
            raise ConfigEditRefused("outside_root", f"{label} is defined outside the config root")

        lines, crlf = lines_of(target)
        if edit["action"] == "remove":
            if current is None:
                continue
            lines = _remove_lines(lines, current)
        elif current is not None:
            lines = _set_lines(lines, current, edit["value"])
        else:
            sec = tree.last_regular_section(section)
            if sec is not None:
                lines = _add_lines(lines, sec.last_line, option, edit["value"])
            else:
                lines = _new_section_lines(lines, section, option, edit["value"])
        store(target, lines, crlf)

        # The SAVE_CONFIG block's copy of the option would override this edit
        # on a build that does not strip it.
        tree = read_config(Path(root_abs), current_text)
        if tree.autosave_options(section, option):
            root_lines, root_crlf = lines_of(ROOT_FILE)
            dropped = _drop_autosave_lines(root_lines, tree, section, option)
            if dropped is not None:
                store(ROOT_FILE, dropped, root_crlf)

    for name in [n for n, text in plan.changed.items() if text == plan.original[n]]:
        del plan.changed[name]
    return plan


# ============================================================================
# Writing
# ============================================================================

def backup_base(root: Path, name: str) -> Path:
    """Where the backups of config file `name` go, before their stamp."""
    return Path(root) / BACKUP_DIR / f"{name}{BACKUP_INFIX}"


def backup_name(root: Path, name: str, now: float) -> Path:
    """A free timestamped backup path for config file `name`."""
    stamp = time.strftime(BACKUP_STAMP_FORMAT, time.localtime(now))
    base = str(backup_base(root, name))
    candidate = Path(base + stamp)
    n = 1
    while candidate.exists():
        candidate = Path(f"{base}{stamp}-{n}")
        n += 1
    return candidate


def _write_durably(path: Path, data: bytes) -> None:
    with open(str(path), "wb") as f:
        f.write(data)
        f.flush()
        os.fsync(f.fileno())


atomic_write = reader.atomic_write_text


def write_backup(root: Path, name: str, data: bytes, now: float) -> Path:
    """Write `data` durably to a new timestamped backup of config file
    `name` and return its path."""
    backup = backup_name(root, name, now)
    backup.parent.mkdir(parents=True, exist_ok=True)
    _write_durably(backup, data)
    return backup


def prune_backups(root: Path, name: str, keep: int = BACKUPS_KEPT,
                  exclude: Optional[Path] = None) -> List[Path]:
    """Delete all but the newest `keep` backups of config file `name`, never
    the one at `exclude` (the backup just written, whatever its stamp sorts
    as when the clock ran behind)."""
    base = backup_base(root, name)
    backups = sorted(base.parent.glob(glob.escape(base.name) + "*"), key=lambda p: p.name)
    if exclude is not None:
        others = [b for b in backups if b != exclude]
        kept = others[max(0, len(others) - (keep - 1)):] if keep > 1 else []
        removed = [b for b in others if b not in kept]
    else:
        removed = backups[:-keep] if keep > 0 else backups
    for old in removed:
        try:
            old.unlink()
        except OSError:
            pass
    return removed


def write_plan(root_dir: Path, plan: EditPlan, now: float,
               replace: Callable[[str, str], None] = os.replace) -> List[Dict[str, str]]:
    """Back each changed file up and write it atomically. A file whose text
    changed since it was planned is refused before anything is written; a
    write that fails puts the files already written back from their backups."""
    root = Path(root_dir)
    for name, original in plan.original.items():
        if name in plan.changed and read_file_text(str(root / name)) != original:
            raise ConfigEditRefused("moved", f"{name} changed while the edit was prepared")
    backups: List[Dict[str, str]] = []
    written: List[Tuple[str, Path, Path]] = []
    try:
        for name in sorted(plan.changed):
            path = root / name
            backup = write_backup(root, name, path.read_bytes(), now)
            backups.append({"file": name, "backup": _display_path(str(backup), str(root))})
            atomic_write(path, plan.changed[name], replace)
            written.append((name, path, backup))
    except BaseException:
        for _, path, backup in written:
            try:
                atomic_write(path, read_file_text(str(backup)))
            except OSError:
                logging.exception(f"HelixConfig: could not restore {path} from {backup}")
        raise
    for name, _, backup in written:
        prune_backups(root, name, exclude=backup)
    return backups


# ============================================================================
# Moonraker wiring
# ============================================================================

class HelixConfig:
    """server.helix.config and server.helix.config_edit inside a running
    Moonraker. helix_print.py creates one in component_init."""

    def __init__(self, helix: Any) -> None:
        self.helix = helix
        self.server = helix.server
        self._lock = asyncio.Lock()

    def start(self) -> None:
        self.server.register_endpoint("/server/helix/config", ["GET"], self.handle_config)
        self.server.register_endpoint(
            "/server/helix/config_edit", ["POST"], self.handle_config_edit
        )

    def config_root(self) -> Path:
        fm = self.helix.file_manager
        path = fm.get_directory("config") if fm is not None else ""
        if not path:
            raise self.server.error("Config directory unknown", 503)
        return Path(path)

    async def _check_enabled(self) -> None:
        if not await self.helix.feature_enabled(CONFIG_EDIT_FEATURE):
            raise self.server.error("Config read and edit is unavailable", 503)

    async def handle_config(self, web_request: Any) -> Dict[str, Any]:
        await self._check_enabled()
        section = web_request.get_str("section", "") or None
        root = self.config_root()
        tree = await self.server.get_event_loop().run_in_thread(read_config, root)
        return tree.to_json(section)

    async def handle_config_edit(self, web_request: Any) -> Dict[str, Any]:
        await self._check_enabled()
        edits = web_request.get("edits", [])
        dry_run = web_request.get_boolean("dry_run", False)
        root = self.config_root()
        loop = self.server.get_event_loop()
        async with self._lock:
            try:
                plan = await loop.run_in_thread(plan_edits, root, edits)
                backups: List[Dict[str, str]] = []
                if not dry_run and plan.changed:
                    backups = await loop.run_in_thread(write_plan, root, plan, time.time())
            except ConfigEditRefused as e:
                raise self.server.error(f"{e.code}: {e}", 409)
            except OSError as e:
                raise self.server.error(f"Config write failed: {e}", 500)
        if not dry_run and plan.changed:
            logging.info(
                "HelixConfig: wrote %d edit(s) to %s", len(edits), ", ".join(sorted(plan.changed))
            )
        return {
            "dry_run": dry_run,
            "files": sorted(plan.changed),
            "backups": backups,
            "diff": plan.diff(),
        }
