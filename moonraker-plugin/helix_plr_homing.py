# SPDX-License-Identifier: GPL-3.0-or-later
"""
Power-loss recovery: whether `G28 X Y` leaves Z alone on this printer.

Reads the G-code a home of X and Y would run from configfile.settings: a
[homing_override], a [gcode_macro G28] and every macro they call. Nothing is
rendered: the printer's state at resume time is not known here. A template
branch the call's own parameters decide ('Z' in params) is followed or
dropped; any other branch counts as run. Whatever cannot be read is unsafe.
Python 3.8, stdlib only.
"""

from __future__ import annotations

import ast
import re
from typing import Any, Dict, List, NamedTuple, Optional, Tuple


class HomingCheck(NamedTuple):
    xy_home_safe: bool
    # "override_homes_z" | "override_sets_z" | "override_unknown" | "delta_kinematics" | None
    reason: Optional[str]
    # Something other than Klipper's own homing runs for G28 X Y (it may home
    # only unhomed axes).
    has_override: bool = False


HOMES_Z = "override_homes_z"
SETS_Z = "override_sets_z"
UNKNOWN = "override_unknown"

# Commands that leave Z alone whatever their arguments. G28, G0, G1 and
# RESTORE_GCODE_STATE are read further; anything else is unsafe.
_SAFE_COMMANDS = frozenset((
    "G4", "G90", "G91", "M400", "M204", "M220", "M221", "M114", "M117", "M118", "RESPOND",
    "SET_VELOCITY_LIMIT", "SET_TMC_CURRENT", "SAVE_GCODE_STATE",
))

# Macros called from macros, at most this deep.
_MAX_DEPTH = 8

# Stand-ins in the text a template leaves: the value of an expression, and the
# tags of a branch that may or may not run (_LOOP: of a loop).
_VALUE = "\x00"
_IF, _ENDIF, _LOOP = "\x01", "\x02", "\x03"
_TAGS = _IF + _ENDIF + _LOOP

# Klipper's own split of a line into letters and values (gcode.py, args_r).
_ARGS = re.compile(r"([A-Z_]+|[A-Z*])")

# A command whose parameters are single letters (G28, M204.1).
_LETTERED = re.compile(r"[A-Z]\d+(\.\d+)?")

# An expression standing alone, or joined to another one, could add a
# parameter of its own; one that follows a letter or a KEY= is its value.
_LOOSE_VALUE = re.compile(r"\s%s|%s\S*%s" % (_VALUE, _VALUE, _VALUE))

# Template calls that only report: they leave no text in the G-code.
_REPORTS = ("action_respond_info", "action_raise_error")

Params = Optional[Dict[str, str]]  # None: not known


class _Unreadable(Exception):
    pass


def _tag_end(text: str, start: int, close: str) -> int:
    """Where the tag whose body starts at `start` closes; a brace or `%}` in
    a string, and a dict's own braces, do not close it."""
    depth, quote, i = 0, "", start
    while i < len(text):
        c = text[i]
        if quote:
            if c == "\\":
                i += 1
            elif c == quote:
                quote = ""
        elif c in "'\"":
            quote = c
        elif depth == 0 and text.startswith(close, i):
            return i
        elif c == "{":
            depth += 1
        elif c == "}":
            depth -= 1
        i += 1
    raise _Unreadable("unclosed tag")


def _truth(expr: str, params: Params, names: Dict[str, Optional[bool]]) -> Optional[bool]:
    """A template condition as True, False, or None when the call's parameters
    do not decide it. Reads `'X' in params`, `params.X`, `params.X is
    defined`, names set from those, and not / and / or."""
    try:
        tree = ast.parse(" ".join(expr.split()), mode="eval").body
    except (SyntaxError, ValueError, RecursionError, MemoryError):
        return None

    def is_params(node: ast.AST) -> bool:
        return isinstance(node, ast.Name) and node.id == "params"

    def ev(node: ast.AST) -> Optional[bool]:
        if isinstance(node, ast.BoolOp):
            values = [ev(v) for v in node.values]
            decides = isinstance(node.op, ast.Or)  # True settles an or, False an and
            if decides in values:
                return decides
            return None if None in values else not decides
        if isinstance(node, ast.UnaryOp) and isinstance(node.op, ast.Not):
            value = ev(node.operand)
            return None if value is None else not value
        if isinstance(node, ast.Name):
            return {"true": True, "false": False}.get(node.id, names.get(node.id))
        if isinstance(node, ast.Constant) and isinstance(node.value, bool):
            return node.value
        if params is None:
            return None
        if isinstance(node, ast.Attribute) and is_params(node.value):
            value = params.get(node.attr, "")
            return None if _VALUE in value else bool(value)
        if isinstance(node, ast.Compare) and len(node.ops) == 1:
            op, left, right = node.ops[0], node.left, node.comparators[0]
            if isinstance(op, (ast.In, ast.NotIn)) and is_params(right) \
                    and isinstance(left, ast.Constant) and isinstance(left.value, str):
                return (left.value in params) is isinstance(op, ast.In)
            if isinstance(op, (ast.Is, ast.IsNot)) and isinstance(left, ast.Attribute) \
                    and is_params(left.value) and isinstance(right, ast.Name) \
                    and right.id == "defined":
                return (left.attr in params) is isinstance(op, ast.Is)
        return None

    return ev(tree)


def _reports_only(expr: str) -> bool:
    try:
        node = ast.parse(expr.strip(), mode="eval").body
    except (SyntaxError, ValueError, RecursionError, MemoryError):
        return False
    return isinstance(node, ast.Call) and isinstance(node.func, ast.Name) \
        and node.func.id in _REPORTS


class _Branch:
    """One open {% if %} or {% for %}: whether the current arm can run
    (`live`), and whether it surely does (`sure`)."""

    def __init__(self, tag: str, live: bool, sure: bool) -> None:
        self.tag = tag
        self.outer = (live, sure)
        self.settled = False  # an earlier arm surely ran
        self.maybe = False    # an earlier arm may have run
        self.live, self.sure = live, sure

    def arm(self, truth: Optional[bool]) -> None:
        live, sure = self.outer
        self.live = live and not self.settled and truth is not False
        self.sure = sure and self.live and truth is True and not self.maybe
        self.settled = self.settled or truth is True
        self.maybe = self.maybe or truth is None


def _read_template(text: str, params: Params) -> str:
    """The G-code a template can produce for `params`: every arm that may run,
    in order, with _VALUE for an expression and _TAGS where an undecided arm
    begins or ends."""
    out = []  # type: List[str]
    stack = []  # type: List[_Branch]
    names = {}  # type: Dict[str, Optional[bool]]
    trim, pos = False, 0
    while pos < len(text):
        live, sure = (stack[-1].live, stack[-1].sure) if stack else (True, True)
        start = text.find("{", pos)
        chunk = text[pos:] if start < 0 else text[pos:start]
        if trim:
            chunk = chunk.lstrip()
        is_tag = start >= 0 and text.startswith("{%", start)
        open_len, close = (2, "%}") if is_tag else (1, "}")
        if start >= 0 and text.startswith("-", start + open_len):
            chunk = chunk.rstrip()
        if live:
            out.append(chunk)
        if start < 0:
            break
        end = _tag_end(text, start + open_len, close)
        body = text[start + open_len:end]
        pos = end + len(close)
        trim = body.endswith("-")
        body = body.strip("-+ \t\r\n")
        if not is_tag:
            if live and body == "rawparams" and params is not None:
                out.append(" ".join(k + v for k, v in params.items()))
            elif live and not _reports_only(body):
                out.append(_VALUE)
            continue
        tag = re.match(r"(\w+)\s*(.*)", body, re.S)
        word, rest = tag.groups() if tag else ("", "")
        if word in ("set", "do"):
            if not live:
                continue
            name, eq, value = rest.partition("=")
            name = name.strip()
            if word == "set" and not eq:
                raise _Unreadable("block set")
            if name == "params" or re.search(r"\bparams\s*\.\s*[a-z]\w*\s*\(", rest):
                params = None  # reassigned, or changed through a dict method
            for target in name.split(",") if word == "set" else ():
                names[target.strip()] = _truth(value, params, names) \
                    if sure and target == name else None
            continue
        if word in ("if", "for"):
            branch = _Branch(word, live, sure)
            stack.append(branch)
            if word == "for":
                for target in re.split(r"\bin\b", rest, maxsplit=1)[0].split(","):
                    names[target.strip()] = None
            branch.arm(_truth(rest, params, names) if word == "if" else None)
        elif word in ("elif", "else") and stack:
            branch = stack[-1]
            branch.arm(_truth(rest, params, names) if word == "elif" else True)
        elif word in ("endif", "endfor") and stack and stack[-1].tag == word[3:]:
            branch = stack.pop()
            branch.live, branch.sure = branch.outer
        else:
            raise _Unreadable("tag %s" % word)
        if (live and not sure) or (branch.live and not branch.sure):
            out.append(_LOOP if branch.tag == "for" else _ENDIF if word == "endif" else _IF)
    if stack:
        raise _Unreadable("unclosed %s" % stack[-1].tag)
    return "".join(out)


def _whole_line(line: str) -> str:
    """The command on a line, "" for none. An undecided branch must hold whole
    lines, or be one line of its own: anything else joins text that stands on
    separate lines here (`G28 X` + `_PARK` is a G28 without an axis)."""
    line = line.strip(" \t\r")
    bare = line.strip(_TAGS + " \t\r")
    if not bare or bare == line:
        found = bare
    elif line[0] == _IF and line[-1] == _ENDIF:
        found = line[1:-1]
    else:
        raise _Unreadable("a branch within a line")
    if any(tag in found for tag in _TAGS):
        raise _Unreadable("a branch within a line")
    return found.split(";", 1)[0].strip()


def _split_command(line: str) -> Tuple[str, Dict[str, str]]:
    """(command, its lettered parameters) as Klipper's parser reads a line."""
    parts = _ARGS.split(line.upper())
    return "".join(parts[:3]).strip(), \
        {parts[i]: parts[i + 1].strip() for i in range(3, len(parts), 2)}


class _HomingReader:
    """Follows a home of X and Y through configfile's settings."""

    def __init__(self, settings: Dict[str, Any]) -> None:
        self.macros = {}  # type: Dict[str, Any]
        self.renamed = {}  # type: Dict[str, str]
        for section, fields in settings.items():
            words = str(section).split()
            if len(words) == 2 and words[0].lower() == "gcode_macro" and isinstance(fields, dict):
                name = words[1].upper()
                self.macros[name] = fields.get("gcode", "")
                if fields.get("rename_existing"):
                    self.renamed[str(fields["rename_existing"]).upper()] = name
        override = settings.get("homing_override")
        self.override = override if isinstance(override, dict) else None
        self.override_axes = ""
        if self.override is not None:
            axes = self.override.get("axes", "xyz")
            self.override_axes = "".join(str(a) for a in axes).upper()
        self.stack = []  # type: List[str]

    def problem(self, command: str, params: Params) -> Optional[str]:
        """Why running `command` is unsafe, or None. `params` is None when its
        arguments hold an expression that could be anything."""
        if command in self.macros:
            return self._follow(command, self.macros[command], params)
        # What a macro renamed away is still the command it was.
        command = self.renamed.get(command, command)
        if command == "G28":
            return self._home(params)
        if command in ("G0", "G1"):
            return UNKNOWN if params is None or "Z" in params else None
        if command == "RESTORE_GCODE_STATE":
            # MOVE=1 travels back to a saved position, Z included.
            return UNKNOWN if params is None or "MOVE" in params else None
        return None if command in _SAFE_COMMANDS else UNKNOWN

    def _home(self, params: Params) -> Optional[str]:
        if params is None:
            return UNKNOWN
        axes = [a for a in "XYZ" if a in params]
        if self.override is not None and "homing_override" not in self.stack \
                and (not axes or any(a in self.override_axes for a in axes)):
            if self.override.get("set_position_z") is not None:
                # Klipper declares this Z, replacing the frame prepare declared
                # from the snapshot.
                return SETS_Z
            return self._follow("homing_override", self.override.get("gcode", ""), params)
        return HOMES_Z if not axes or "Z" in axes else None

    def _follow(self, name: str, gcode: Any, params: Params) -> Optional[str]:
        if name in self.stack or len(self.stack) >= _MAX_DEPTH:
            return UNKNOWN
        if isinstance(gcode, list):
            gcode = "\n".join(str(g) for g in gcode)
        self.stack.append(name)
        try:
            for line in _read_template(str(gcode), params).split("\n"):
                found = self._line_problem(line)
                if found is not None:
                    return found
            return None
        except _Unreadable:
            return UNKNOWN
        finally:
            self.stack.pop()

    def _line_problem(self, line: str) -> Optional[str]:
        line = _whole_line(line)
        if not line:
            return None
        command, values = _split_command(line)
        name = command.split(" ", 1)[0]
        if _VALUE in name:
            return UNKNOWN
        if name != command or _LOOSE_VALUE.search(line):
            return self.problem(name, None)
        if values and name in self.macros and not _LETTERED.fullmatch(name):
            return self.problem(name, None)  # KEY=VALUE pairs are not read
        return self.problem(name, values)


def check_xy_homing(configfile_settings: Any, kinematics: str) -> HomingCheck:
    """Whether `G28 X Y` homes only X and Y.

    A delta cannot home XY alone. A [homing_override] or a G28 macro that
    homes or moves Z would bring the nozzle down onto the part.
    """
    if kinematics in ("delta", "rotary_delta", "deltesian"):
        return HomingCheck(False, "delta_kinematics")
    if not isinstance(configfile_settings, dict):
        return HomingCheck(True, None)
    reader = _HomingReader(configfile_settings)
    problem = reader.problem("G28", {"X": "", "Y": ""})
    replaced = "G28" in reader.macros or "X" in reader.override_axes \
        or "Y" in reader.override_axes
    return HomingCheck(problem is None, problem, replaced)
