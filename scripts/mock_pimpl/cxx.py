# Copyright (C) 2025-2026 356C LLC
# SPDX-License-Identifier: GPL-3.0-or-later
"""Just enough C++ reading for the MoonrakerClientMock split.

The class body is cut into member chunks: each chunk is the comment lines above a
member, the member's own text (a declaration, an inline function, a nested type, a
data member) and any comment that trails it on its last line. Access specifiers are
chunks of their own. Nothing here understands C++ beyond brackets, strings and
comments; it does not have to, because the mock's header has no preprocessor lines
and no templates inside the class.
"""

from __future__ import annotations

import re
from dataclasses import dataclass, field

IDENT = re.compile(r"[A-Za-z_]\w*")


def blank_comments_and_strings(text: str) -> str:
    """Same length as text, with comments, string and char literals turned to spaces.

    Newlines are kept, so offsets and line numbers agree with the original.
    """
    out = list(text)
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        if text.startswith("//", i):
            j = text.find("\n", i)
            j = n if j < 0 else j
            for k in range(i, j):
                out[k] = " "
            i = j
        elif text.startswith("/*", i):
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            for k in range(i, j):
                if out[k] != "\n":
                    out[k] = " "
            i = j
        elif c == 'R' and text.startswith('R"', i) and (i == 0 or not (text[i - 1].isalnum() or text[i - 1] == "_")):
            m = re.match(r'R"([^(]*)\(', text[i:])
            if not m:
                i += 1
                continue
            end = ")" + m.group(1) + '"'
            j = text.find(end, i + m.end())
            j = n if j < 0 else j + len(end)
            for k in range(i, j):
                if out[k] != "\n":
                    out[k] = " "
            i = j
        elif c in "\"'":
            if c == "'" and i > 0 and text[i - 1].isalnum():
                # digit separator (1'000) or a suffix; not a char literal
                i += 1
                continue
            j = i + 1
            while j < n and text[j] != c:
                j += 2 if text[j] == "\\" else 1
            j = min(j + 1, n)
            for k in range(i + 1, j - 1):
                out[k] = " "
            i = j
        else:
            i += 1
    return "".join(out)


@dataclass
class Chunk:
    start: int  # offset of the first character (comments included)
    code_start: int  # offset of the member's own text
    end: int  # offset one past the last character (trailing comment included)
    text: str
    code: str  # the member text with comments blanked, stripped
    kind: str = ""  # access | function | data | type | friend | using | ctor | dtor
    access: str = ""
    name: str = ""
    static: bool = False
    virtual: bool = False
    override: bool = False
    has_body: bool = False
    params: list = field(default_factory=list)  # [(decl_text, name)]

    @property
    def lead(self) -> str:
        return self.text[: self.code_start - self.start]

    @property
    def body_text(self) -> str:
        return self.text[self.code_start - self.start :]


def class_body_span(text: str, class_name: str) -> tuple[int, int]:
    """Offsets of the text between a class's opening brace and its closing brace."""
    blank = blank_comments_and_strings(text)
    m = re.search(r"^class\s+" + re.escape(class_name) + r"\b[^;{]*\{", blank, re.M)
    if not m:
        raise SystemExit(f"class {class_name} not found")
    open_at = m.end() - 1
    depth = 0
    for i in range(open_at, len(blank)):
        if blank[i] == "{":
            depth += 1
        elif blank[i] == "}":
            depth -= 1
            if depth == 0:
                return open_at + 1, i
    raise SystemExit("unbalanced class body")


def chunk_class_body(text: str, start: int, end: int) -> list[Chunk]:
    blank = blank_comments_and_strings(text)
    chunks: list[Chunk] = []
    i = start
    access = "private"
    while i < end:
        # The lead: whitespace and comment lines before the member.
        lead_start = i
        j = i
        while j < end and blank[j].isspace():
            j += 1
        code_start = j
        if code_start >= end:
            if chunks:
                # trailing whitespace/comments before the closing brace
                last = chunks[-1]
                last.end = end
                last.text = text[last.start : end]
            break
        m = re.match(r"(public|protected|private)\s*:", blank[code_start:end])
        if m:
            k = code_start + m.end()
            k = _consume_line_tail(text, blank, k, end)
            access = m.group(1)
            chunks.append(
                Chunk(lead_start, code_start, k, text[lead_start:k], m.group(0), kind="access", access=access)
            )
            i = k
            continue
        depth_paren = depth_brace = 0
        k = code_start
        stop = None
        while k < end:
            c = blank[k]
            if c in "([":
                depth_paren += 1
            elif c in ")]":
                depth_paren -= 1
            elif c == "{":
                depth_brace += 1
            elif c == "}":
                depth_brace -= 1
                if depth_brace == 0 and depth_paren == 0:
                    nxt = k + 1
                    while nxt < end and blank[nxt] in " \t":
                        nxt += 1
                    if nxt < end and blank[nxt] == ";":
                        k = nxt
                        stop = k + 1
                        break
                    # a function body ends without a semicolon, unless this
                    # brace closed an initializer and the declaration goes on
                    pre = blank[code_start:k]
                    if _is_function_head(pre):
                        stop = k + 1
                        break
            elif c == ";" and depth_paren == 0 and depth_brace == 0:
                stop = k + 1
                break
            k += 1
        if stop is None:
            raise SystemExit(f"unterminated member at offset {code_start}: {text[code_start:code_start+80]!r}")
        stop = _consume_line_tail(text, blank, stop, end)
        ch = Chunk(lead_start, code_start, stop, text[lead_start:stop], blank[code_start:stop].strip(), access=access)
        classify(ch)
        chunks.append(ch)
        i = stop
    return chunks


def _consume_line_tail(text: str, blank: str, k: int, end: int) -> int:
    """Take a trailing comment on the same line (and the newline) into the chunk."""
    j = k
    while j < end and text[j] in " \t":
        j += 1
    if text.startswith("//", j) or text.startswith("/*", j):
        nl = text.find("\n", j)
        return end if nl < 0 or nl > end else nl + 1
    if j < end and text[j] == "\n":
        return j + 1
    return k


def _top_level_paren(code: str) -> int:
    """Offset of the first '(' outside <...> before any top-level '=' or '{', or -1."""
    angle = 0
    for i, c in enumerate(code):
        if c == "<":
            angle += 1
        elif c == ">":
            angle = max(0, angle - 1)
        elif angle == 0 and c in "={;":
            if c == "=" and code[i - 1 : i + 1] in ("==",) or code[i : i + 2] == "==":
                continue
            return -1
        elif angle == 0 and c == "(":
            # [[nodiscard("...")]] and alignas(...) are not declarators
            pre = code[:i].rstrip()
            if pre.endswith(("nodiscard", "alignas", "deprecated", "maybe_unused")):
                continue
            return i
    return -1


def _is_function_head(pre: str) -> bool:
    p = _top_level_paren(pre)
    return p >= 0


def _matching(code: str, open_at: int) -> int:
    depth = 0
    for i in range(open_at, len(code)):
        if code[i] in "([{":
            depth += 1
        elif code[i] in ")]}":
            depth -= 1
            if depth == 0:
                return i
    return -1


def split_top_level(s: str, sep: str = ",") -> list[str]:
    parts, depth, angle, cur = [], 0, 0, []
    for c in s:
        if c in "([{":
            depth += 1
        elif c in ")]}":
            depth -= 1
        elif c == "<":
            angle += 1
        elif c == ">":
            angle = max(0, angle - 1)
        if c == sep and depth == 0 and angle == 0:
            parts.append("".join(cur))
            cur = []
        else:
            cur.append(c)
    if "".join(cur).strip():
        parts.append("".join(cur))
    return parts


def classify(ch: Chunk) -> None:
    code = ch.code
    words = code.split()
    first = words[0] if words else ""
    if first == "friend":
        ch.kind = "friend"
        return
    if first in ("using", "typedef"):
        ch.kind = "type"
        m = re.match(r"using\s+(\w+)", code)
        ch.name = m.group(1) if m else ""
        return
    if re.match(r"(enum\s+class|enum|struct|class|union)\b", code):
        p = _top_level_paren(code)
        brace = code.find("{")
        if p < 0 or (0 <= brace < p):
            ch.kind = "type"
            m = re.match(r"(?:enum\s+class|enum|struct|class|union)\s+(\w+)", code)
            ch.name = m.group(1) if m else ""
            return
    if re.search(r"\boperator\s*[^\w\s]", code):
        ch.kind = "operator"
        ch.name = "operator" + re.search(r"\boperator\s*([^\w\s(]+)", code).group(1)
        return
    p = _top_level_paren(code)
    if p < 0:
        ch.kind = "data"
        head = re.split(r"[={;]", code, maxsplit=1)[0]
        head = re.sub(r"\[[^\]]*\]\s*$", "", head.strip())  # array extent
        names = IDENT.findall(head)
        ch.name = names[-1] if names else ""
        ch.static = bool(re.match(r"(?:\[\[[^\]]*\]\]\s*)*(?:inline\s+)?static\b", code))
        return
    pre = code[:p].rstrip()
    m = re.search(r"(~?\s*[A-Za-z_]\w*|operator\s*\S+)$", pre)
    name = re.sub(r"\s+", "", m.group(1)) if m else ""
    ch.name = name
    close = _matching(code, p)
    after = code[close + 1 :]
    ch.has_body = "{" in after.split("=")[0] if "=" in after else "{" in after
    ch.static = bool(re.search(r"(^|\s|\])static\b", pre))
    ch.virtual = bool(re.search(r"(^|\s|\])virtual\b", pre))
    ch.override = bool(re.search(r"\boverride\b", after.split("{")[0]))
    params = code[p + 1 : close]
    ch.params = [_param(x.strip(), idx) for idx, x in enumerate(split_top_level(params)) if x.strip() and x.strip() != "void"]
    if name.startswith("~"):
        ch.kind = "dtor"
    elif name.startswith("operator"):
        ch.kind = "operator"
    else:
        ch.kind = "function"


def _param(decl: str, idx: int) -> tuple[str, str]:
    """(declaration with any default stripped, parameter name or '')."""
    no_default = split_top_level(decl, "=")[0].strip() if "=" in decl else decl
    no_default = re.sub(r"\[\[[^\]]*\]\]\s*", "", no_default).strip()
    m = re.search(r"([A-Za-z_]\w*)\s*(\[[^\]]*\])?$", no_default)
    name = ""
    if m:
        cand = m.group(1)
        typeish = no_default[: m.start()].strip()
        # a lone type ("int", "const json&") has no name
        if typeish and not typeish.endswith(("::", "<", ",")) and cand not in (
            "int", "double", "float", "bool", "char", "long", "short", "unsigned", "signed",
            "size_t", "uint32_t", "int32_t", "uint64_t", "int64_t", "uint8_t", "json",
        ):
            name = cand
    return no_default, name
