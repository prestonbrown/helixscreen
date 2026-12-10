#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Doc citation anchors: resolve `path#segment/segment` to a location.
#
# A citation names a file and, optionally, a path of segments into it. Each
# segment is resolved inside the region the previous segment found, so one
# grammar covers C++ scope nesting, XML nesting, make variables and test names:
#
#   src/printer/printer_state.cpp#update_from_status
#   include/ui_nav_manager.h#PanelRequest/overlay_root
#   src/application/application.cpp#instance/"shutdown_requested"
#
# A quoted segment is literal text; a bare segment is a name the language
# scanner recognises as a definition. Resolution never guesses: a segment that
# matches nothing, or more than one place, is an error naming the candidates.
#
# What an anchor cannot express: a name defined once per BUILD ARM. Two
# `#ifdef`/`#else` arms, the two branches of an XML `<if>`/`<else>`, and the
# bodies of a make `ifeq` each define the name once, and only one survives.
# This reader sees bytes, not preprocessor or render semantics, so it reports
# Ambiguous - correct for what it can know. Such a citation keeps its line
# number, because picking an arm would be wrong half the time. Four citations
# in this tree are in that position.
#
# Ambiguity from any other cause is narrowable, and a line number is the wrong
# answer to it:
#
#   overloads      a quoted snippet of the one signature
#                  src/sound/sound_manager.cpp#"play(const std::string& sound_name, SoundPriority priority)"
#   a statement    the enclosing scope, then a snippet inside it
#                  src/ui/controls/temperature_service.cpp#TemperatureService/"on_heater_preset_clicked"
#   a destructor   ~Klass, which is named apart from its class

import argparse
import os
import re
import subprocess
import sys
from dataclasses import dataclass


@dataclass(frozen=True)
class Segment:
    text: str
    is_snippet: bool


@dataclass(frozen=True)
class Citation:
    path: str
    segments: tuple


# A segment is either a double-quoted literal (backslash escapes allowed, so a
# snippet may contain a quote or a slash) or a bare name. Bare names keep `::`
# and `~` so a namespace-qualified name stays one segment, and may open with
# `~` because that is how a destructor is spelled.
_BARE_SEGMENT_RE = re.compile(r"~?[A-Za-z_][\w:~.-]*")
_SEGMENT_RE = re.compile(r'"((?:[^"\\]|\\.)*)"|(~?[A-Za-z_][\w:~.-]*)')


def parse_citation(text):
    """Parse `path` or `path#seg/seg/...` into a Citation."""
    if "#" not in text:
        return Citation(path=text, segments=())
    path, fragment = text.split("#", 1)
    segments = []
    i = 0
    while i < len(fragment):
        if fragment[i] == "/":
            i += 1
            continue
        m = _SEGMENT_RE.match(fragment, i)
        if not m:
            raise ValueError(f"bad segment in {text!r} at offset {i}")
        if m.group(1) is not None:
            segments.append(Segment(_unescape(m.group(1)), True))
        else:
            segments.append(Segment(m.group(2), False))
        i = m.end()
    if not segments:
        raise ValueError(f"citation {text!r} has a '#' but no segments")
    return Citation(path=path, segments=tuple(segments))


def format_citation(citation):
    """Inverse of parse_citation."""
    if not citation.segments:
        return citation.path
    parts = []
    for seg in citation.segments:
        # A name that is not a bare identifier - a markdown heading, anything
        # carrying spaces or punctuation - has to be quoted or it will not parse
        # back. Quoting it keeps format and parse exact inverses for every name
        # a scanner can produce, not only for identifier-shaped ones.
        quoted = seg.is_snippet or not _BARE_SEGMENT_RE.fullmatch(seg.text)
        parts.append(f'"{_escape(seg.text)}"' if quoted else seg.text)
    return citation.path + "#" + "/".join(parts)


def _unescape(text):
    return re.sub(r"\\(.)", r"\1", text)


def _escape(text):
    return text.replace("\\", "\\\\").replace('"', '\\"')


@dataclass(frozen=True)
class Region:
    """A half-open span of 0-based line indices."""

    start: int
    end: int


class NotFound(Exception):
    def __init__(self, segment):
        self.segment = segment
        super().__init__(f"no match for segment {segment.text!r}")


class Ambiguous(Exception):
    def __init__(self, segment, candidates):
        self.segment = segment
        self.candidates = candidates
        lines = ", ".join(str(r.start + 1) for r in candidates)
        super().__init__(f"segment {segment.text!r} matches lines {lines}")


def resolve_segments(lines, segments, ext):
    """Narrow the file to the region named by segments, or raise."""
    region = Region(0, len(lines))
    for segment in segments:
        if segment.is_snippet:
            hits = [
                Region(i, i + 1)
                for i in range(region.start, region.end)
                if segment.text in lines[i]
            ]
        else:
            key = (id(lines), region, ext)
            found = _DEFS_CACHE.get(key)
            if found is None:
                found = _DEFS_CACHE[key] = (lines, definitions(lines, region, ext))
            hits = [r for name, r in found[1] if name == segment.text]
        if not hits:
            raise NotFound(segment)
        if len(hits) > 1:
            raise Ambiguous(segment, hits)
        region = hits[0]
    return region


def block_end(lines, start):
    """Exclusive end of the brace block opening at or after `start`.

    A definition with no brace on its line owns that line alone, which is what
    a member declaration or a forward declaration should resolve to.
    """
    depth = 0
    opened = False
    for i in range(start, len(lines)):
        text = _blank_literals(_strip_comment(lines[i]))
        for ch in text:
            if ch == "{":
                depth += 1
                opened = True
            elif ch == "}":
                depth -= 1
                if opened and depth == 0:
                    return i + 1
        if not opened and ";" in text:
            return i + 1
    return start + 1


def _strip_comment(text):
    return re.sub(r"//.*$", "", text)


def _blank_literals(text):
    """Blank the contents of string/char literals.

    A brace or semicolon inside a literal is not block structure, so counting
    it as one truncates the block at the literal's line.
    """
    out = list(text)
    i, n = 0, len(text)
    while i < n:
        if text[i] in ('"', "'"):
            quote = text[i]
            i += 1
            while i < n and text[i] != quote:
                if text[i] == "\\" and i + 1 < n:
                    out[i] = out[i + 1] = " "
                    i += 2
                    continue
                out[i] = " "
                i += 1
        i += 1
    return "".join(out)


_CPP_KEYWORDS = {
    "if", "for", "while", "switch", "return", "else", "do", "catch", "sizeof",
    "try", "case", "default", "using", "typedef", "friend", "delete", "new",
    "throw", "static_cast", "const_cast", "reinterpret_cast", "dynamic_cast",
}

# Every standard C++ reserved keyword, for rejecting a line before a name is
# even captured. A blocklist of "keywords that don't introduce a
# declaration" fails OPEN: every keyword left off it resolves silently to
# the wrong line. Failing CLOSED instead - reject any leading keyword not
# explicitly allowed in _CPP_DECL_KEYWORDS below - means a keyword nobody
# thought of yields NotFound, not a silent wrong citation.
_CPP_ALL_KEYWORDS = {
    "alignas", "alignof", "and", "and_eq", "asm", "auto", "bitand", "bitor",
    "bool", "break", "case", "catch", "char", "char8_t", "char16_t",
    "char32_t", "class", "compl", "concept", "const", "consteval",
    "constexpr", "constinit", "const_cast", "continue", "co_await",
    "co_return", "co_yield", "decltype", "default", "delete", "do",
    "double", "dynamic_cast", "else", "enum", "explicit", "export",
    "extern", "false", "float", "for", "friend", "goto", "if", "inline",
    "int", "long", "mutable", "namespace", "new", "noexcept", "not",
    "not_eq", "nullptr", "operator", "or", "or_eq", "private", "protected",
    "public", "register", "reinterpret_cast", "requires", "return", "short",
    "signed", "sizeof", "static", "static_assert", "static_cast", "struct",
    "switch", "template", "this", "thread_local", "throw", "true", "try",
    "typedef", "typeid", "typename", "union", "unsigned", "using",
    "virtual", "void", "volatile", "wchar_t", "while", "xor", "xor_eq",
}

# Keywords that CAN legitimately lead a declaration: storage/cv/linkage
# specifiers, builtin type keywords, and the class-like introducers.
# `friend` is deliberately absent - `friend class X;` declares nothing
# named X in this scope - and every statement-leading keyword (`return`,
# `case`, `co_return`, ...) is absent by construction, not by enumeration.
_CPP_DECL_KEYWORDS = {
    "using", "typedef", "static", "const", "constexpr", "consteval",
    "constinit", "inline", "template", "virtual", "explicit", "extern",
    "mutable", "thread_local", "auto", "volatile", "register", "decltype",
    "operator", "struct", "class", "enum", "union", "alignas",
    "void", "bool", "char", "short", "int", "long", "float", "double",
    "signed", "unsigned", "wchar_t", "char8_t", "char16_t", "char32_t",
}

_CPP_STATEMENT_KEYWORDS = _CPP_ALL_KEYWORDS - _CPP_DECL_KEYWORDS

_CPP_LEADING_TOKEN = re.compile(r"^\s*([A-Za-z_]\w*)\b")


def _cpp_leading_keyword_blocks_definition(text):
    """True if the line's first token is a keyword that cannot start a
    definition - shared by every C++ scanner path so `case`/`return`/`friend`/
    etc. are rejected identically everywhere, not by whichever structural
    accident (a missing brace, an unmatched paren) each path happens to hit."""
    m = _CPP_LEADING_TOKEN.match(text)
    return bool(m and m.group(1) in _CPP_STATEMENT_KEYWORDS)


_CPP_SCOPE = re.compile(
    r"^\s*(?:template\s*<[^>]*>\s*)?"
    r"(?:(?:class|struct|union|enum(?:\s+class)?)\s+(?:\w+\s+)?([A-Za-z_]\w*)"
    r"|namespace\s+([A-Za-z_][\w:]*))"
)
# A regex alone cannot tell a function definition from a call that takes a
# lambda: `f(a, [](int x) { ... })` reaches a `{` on the same line without
# ever closing f's own parens, and `x.g().h([](...) {` closes an empty `g()`
# before running into a method call. Both shapes end the line in a brace, so
# the candidate name's own parens have to be walked and balanced by hand, and
# only qualifier tokens are allowed between that closing paren and the brace
# opening its body.
_CPP_FUNC_NAME = re.compile(r"\b([A-Za-z_]\w*)\s*\(")
_CPP_FUNC_PREFIX_OK = re.compile(r"[\w:<>,&*\s~\[\]]*")
_CPP_FUNC_QUALIFIER = re.compile(
    r"(?:\s*(?:const|noexcept|override|final|mutable|&&|&))*"
    r"(?:\s*->\s*[\w:<>,*\s]+)?\s*"
)
# A single colon not part of a `::` scope operator opens a constructor's
# member-initializer list. `case EXPR():` has the same shape, but its leading
# keyword is rejected by _cpp_leading_keyword_blocks_definition before this
# ever runs, so by the time a candidate reaches here the colon can only be an
# initializer list. Qualifiers (e.g. `noexcept`) may still precede it.
_CPP_CTOR_INIT_COLON = re.compile(r"(?<!:):(?!:)")

# A wrapped signature puts the candidate's closing paren, or the brace
# opening its body, on a later physical line than its name. The bound keeps a
# malformed or non-C++ file from turning one candidate into a scan of the
# rest of the file.
_CPP_FUNC_JOIN_LIMIT = 10


def _cpp_func_definition(lines, i):
    """Name of the function whose signature begins at lines[i], or None."""
    text = _strip_comment(lines[i])
    if _cpp_leading_keyword_blocks_definition(text):
        return None
    # The candidate's name must appear on lines[i] itself - only its closing
    # paren and body-opening brace are allowed to land on a later physical
    # line. Without this bound, a blank or comment-only line joins forward
    # into the next real signature and registers a second, wrong-line match
    # for the same definition.
    own_line_len = len(_blank_literals(text))
    end = min(i + _CPP_FUNC_JOIN_LIMIT, len(lines))
    blank = _blank_literals("\n".join(_strip_comment(lines[j]) for j in range(i, end)))
    for m in _CPP_FUNC_NAME.finditer(blank):
        start = m.start(1)
        if start >= own_line_len:
            break
        if not _CPP_FUNC_PREFIX_OK.fullmatch(blank[:start]):
            continue
        depth, j, close = 1, m.end(), None
        while j < len(blank):
            if blank[j] == "(":
                depth += 1
            elif blank[j] == ")":
                depth -= 1
                if depth == 0:
                    close = j
                    break
            j += 1
        if close is None:
            continue
        brace = blank.find("{", close + 1)
        if brace == -1:
            continue
        between = blank[close + 1 : brace]
        # `Foo::~Foo()` and `Foo::Foo()` differ only in the tilde, so a
        # destructor that answered to the bare class name would resolve a
        # citation meaning the constructor onto the destructor's line.
        name = m.group(1)
        if blank[:start].rstrip().endswith("~"):
            name = "~" + name
        if _CPP_FUNC_QUALIFIER.fullmatch(between):
            return name
        colon = _CPP_CTOR_INIT_COLON.search(between)
        if colon:
            qualifiers, init_list = between[: colon.start()], between[colon.end() :]
            if (
                _CPP_FUNC_QUALIFIER.fullmatch(qualifiers)
                and init_list.count("(") == init_list.count(")")
            ):
                return name
    return None


# A declaration needs a type token before the name, separated by whitespace
# or a pointer/reference sigil - otherwise `spdlog::info(...)` (a qualified
# call, no type) and `counter_ = 0;` (an assignment, nothing before the name)
# both read as a name being declared. `_cpp_leading_keyword_blocks_definition`
# rejects a line starting with a keyword outside _CPP_DECL_KEYWORDS the same
# way: `return foo(bar);` and `friend class Foo;` both start with a keyword
# that is not a declaration specifier.
# The qualifier run after a member's parameter list (`const`, `noexcept`,
# `override`, a trailing return type) is where a declaration ends; without it
# `bool ready() const;` reads as unterminated and the member is not a name
# anything can cite.
_CPP_DECL = re.compile(
    r"^\s*[A-Za-z_][\w:<>,&*\s\[\]]*[\s*&]([A-Za-z_]\w*)\s*(?:\([^;]*\))?"
    + _CPP_FUNC_QUALIFIER.pattern
    + r"(?:=[^;]+)?;"
)
_CPP_DEFINE = re.compile(r"^#define\s+([A-Za-z_]\w*)")

_XML_NAME = re.compile(r'<\s*[A-Za-z_][\w-]*[^>]*?\bname\s*=\s*"([^"]+)"')
_MAKE_VAR = re.compile(r"^([A-Za-z_][\w.]*)\s*:?[+?]?=")
_MAKE_TGT = re.compile(r"^([A-Za-z_][\w.%/$()-]*)\s*:(?!=)")
_PY_DEF = re.compile(r"^(\s*)(?:def|class)\s+([A-Za-z_]\w*)")
_SH_FUNC = re.compile(r"^([A-Za-z_]\w*)\s*\(\)\s*\{")
_BATS = re.compile(r'^@test\s+"([^"]+)"')
_MD_HEAD = re.compile(r"^(#{1,6})\s+(.+?)\s*$")
_JSON_KEY = re.compile(r'^\s*"([^"]+)"\s*:')

# GitHub's heading-anchor slug, common subset: lowercase, drop anything that
# is not a word character/space/hyphen, spaces to hyphens. Doc-to-doc
# citations in this repo use this form (it is what actually works as a
# browser fragment); doc_anchors' own anchors use the literal heading text.
# Both need to resolve, since a citation cannot say which convention wrote it.
_SLUG_STRIP_RE = re.compile(r"[^\w\s-]")


def _github_heading_slug(text):
    return _SLUG_STRIP_RE.sub("", text.lower()).replace(" ", "-")


def definitions(lines, region, ext):
    """Every named definition inside `region`, as (name, Region) pairs."""
    scanner = {
        ".xml": _defs_xml,
        ".mk": _defs_make,
        ".py": _defs_python,
        ".sh": _defs_shell,
        ".bash": _defs_shell,
        ".bats": _defs_shell,
        ".md": _defs_markdown,
        ".json": _defs_json,
    }.get(ext, _defs_cpp)
    return scanner(lines, region)


def _match_cpp_define(text):
    m = _CPP_DEFINE.match(text)
    return m.group(1) if m else None


# A declaration may open with one or more C++ attributes. They sit where the
# type token belongs, so `_CPP_DECL` reads `[[nodiscard]] bool ready() const;`
# as having nothing before the name and rejects it. Stripping them first is what
# keeps attributed members citable, and that is most of them: `[[nodiscard]]`
# alone is on over 1500 members here.
_CPP_LEADING_ATTRS = re.compile(r"^\s*(?:\[\[[^\]]*\]\]\s*)+")


def _match_cpp_decl(text):
    text = _CPP_LEADING_ATTRS.sub("", text)
    if _cpp_leading_keyword_blocks_definition(text):
        return None
    m = _CPP_DECL.match(text)
    return m.group(1) if m else None


def _defs_cpp(lines, region):
    out = []
    for i in range(region.start, region.end):
        text = _strip_comment(lines[i])
        m = _CPP_SCOPE.match(text)
        if m:
            name = m.group(1) or m.group(2)
            if name:
                out.append((name, Region(i, block_end(lines, i))))
                continue
        matchers = (_match_cpp_define, lambda t: _cpp_func_definition(lines, i), _match_cpp_decl)
        for matcher in matchers:
            name = matcher(text)
            if name and name not in _CPP_KEYWORDS:
                out.append((name, Region(i, block_end(lines, i))))
                break
    return out


def _defs_xml(lines, region):
    """Widgets keyed by their name= attribute; the region is the element."""
    out = []
    for i in range(region.start, region.end):
        m = _XML_NAME.search(lines[i])
        if m:
            out.append((m.group(1), Region(i, _xml_element_end(lines, i))))
    return out


def _xml_element_end(lines, start):
    if re.search(r"/\s*>", lines[start]):
        return start + 1
    m = re.search(r"<\s*([A-Za-z_][\w-]*)", lines[start])
    if not m:
        return start + 1
    tag = m.group(1)
    depth = 0
    for i in range(start, len(lines)):
        depth += len(re.findall(rf"<\s*{re.escape(tag)}\b(?![^>]*/\s*>)", lines[i]))
        depth -= len(re.findall(rf"</\s*{re.escape(tag)}\s*>", lines[i]))
        if i > start and depth <= 0:
            return i + 1
    return start + 1


def _defs_make(lines, region):
    out = []
    for i in range(region.start, region.end):
        for rex in (_MAKE_VAR, _MAKE_TGT):
            m = rex.match(lines[i])
            if m:
                out.append((m.group(1), Region(i, _indented_block_end(lines, i, "\t"))))
                break
    return out


def _defs_python(lines, region):
    out = []
    for i in range(region.start, region.end):
        m = _PY_DEF.match(lines[i])
        if m:
            indent = m.group(1)
            out.append((m.group(2), Region(i, _indented_block_end(lines, i, indent + " "))))
    return out


def _indented_block_end(lines, start, indent):
    for i in range(start + 1, len(lines)):
        if lines[i].strip() and not lines[i].startswith(indent):
            return i
    return len(lines)


def _defs_shell(lines, region):
    out = []
    for i in range(region.start, region.end):
        m = _SH_FUNC.match(lines[i]) or _BATS.match(lines[i])
        if m:
            out.append((m.group(1), Region(i, block_end(lines, i))))
    return out


def _defs_markdown(lines, region):
    """Headings; a heading owns everything up to the next heading of its level.

    Each heading registers under its literal text and, when that differs, its
    GitHub anchor slug - the two conventions a `#fragment` citation into a
    markdown file may use. Skipping the slug when it equals the literal text
    avoids registering an already-lowercase single-word heading twice under
    the same name, which would turn its own resolution ambiguous.
    """
    out = []
    for i in range(region.start, region.end):
        m = _MD_HEAD.match(lines[i])
        if not m:
            continue
        level = len(m.group(1))
        end = region.end
        for j in range(i + 1, region.end):
            n = _MD_HEAD.match(lines[j])
            if n and len(n.group(1)) <= level:
                end = j
                break
        heading = m.group(2)
        span = Region(i, end)
        out.append((heading, span))
        slug = _github_heading_slug(heading)
        if slug != heading:
            out.append((slug, span))
    return out


def _defs_json(lines, region):
    out = []
    for i in range(region.start, region.end):
        m = _JSON_KEY.match(lines[i])
        if m:
            out.append((m.group(1), Region(i, _indented_block_end(lines, i, " " * (len(lines[i]) - len(lines[i].lstrip())) + " "))))
    return out


def _candidate_paths(path, repo_root, relative_to):
    """Where a citation's path may name a file, in the order `_locate` tries."""
    candidates = [os.path.join(str(repo_root), path)]
    if relative_to is not None:
        candidates.append(os.path.join(str(relative_to), path))
        candidates.append(os.path.join(os.path.dirname(str(relative_to)), path))
    return candidates


def _locate(path, repo_root, relative_to):
    """The on-disk file a citation's path names, or None.

    Repo-root-relative wins on a name collision: it is the only candidate
    that names one specific file rather than "whatever happens to sit next
    to the citing document", so it is tried first and the rest are a
    fallback for a path the author wrote relative to their own document
    (doc-dir-relative, then that directory's parent). The parent-directory
    fallback is unconditional: citations get checked from documents both
    inside and outside docs/devel, and gating it on the citing doc's location
    would make resolution depend on an accident of that path for no
    reader-visible benefit.
    """
    for cand in _candidate_paths(path, repo_root, relative_to):
        if os.path.isfile(cand):
            return cand
    return None


# A check resolves many citations into the same few files, and scanning a
# large source file for definitions dominates its cost. Reads and scans are
# kept per file version (mtime and size), so an edited file is never stale.
_LINES_CACHE = {}
_DEFS_CACHE = {}


def _read_lines(full):
    st = os.stat(full)
    key = (full, st.st_mtime_ns, st.st_size)
    lines = _LINES_CACHE.get(key)
    if lines is None:
        with open(full, encoding="utf-8", errors="replace") as fh:
            lines = fh.read().split("\n")
        _LINES_CACHE[key] = lines
    return lines


def locate(citation_text, repo_root=".", relative_to=None):
    """(on-disk path, 1-based line number) for a citation, or raise.

    Same resolution rules as `resolve` - `relative_to` is the directory a
    doc-relative path is resolved against, typically the directory of the
    document that wrote the citation. `resolve` is this minus the path: a
    consumer that needs to point AT the resolved file, such as a rendered
    link, needs the path too.
    """
    citation = parse_citation(citation_text)
    full = _locate(citation.path, repo_root, relative_to)
    if full is None:
        raise FileNotFoundError(citation.path)
    lines = _read_lines(full)
    region = resolve_segments(lines, citation.segments, _lang_ext(citation.path))
    return full, region.start + 1


# A make file with no extension: the scanner keys on extension, so without
# this a `Makefile#target` citation is read with the C++ grammar and never
# resolves.
_EXTENSIONLESS_MAKE = {"Makefile", "GNUmakefile", "makefile"}


def _lang_ext(path):
    """The extension `definitions()` keys on; a bare Makefile counts as `.mk`."""
    if os.path.basename(path) in _EXTENSIONLESS_MAKE:
        return ".mk"
    return os.path.splitext(path)[1]


def resolve(citation_text, repo_root=".", relative_to=None):
    """1-based line number for a citation, or raise.

    `relative_to` is the directory a doc-relative path (as opposed to a
    repo-root-relative one) is resolved against - typically the directory of
    the document that wrote the citation. Omitted, only repo-root-relative
    paths resolve.
    """
    _, line = locate(citation_text, repo_root=repo_root, relative_to=relative_to)
    return line


# A backticked citation, optionally with a `#fragment`. The one definition of
# what a citation looks like — check_doc_refs.py's PATH_RE matches the same
# shape and is meant to derive from this rather than keep its own copy.
# A path is a dotted filename, or a bare Makefile/GNUmakefile as its last
# component - the one citable file shape with no extension.
CITE_RE = re.compile(
    r"`((?:[A-Za-z0-9_./-]+\.[A-Za-z0-9]+|(?:[A-Za-z0-9_./-]+/)?(?:GNUmakefile|[Mm]akefile))"
    r"(?:#[^`]+)?)`")
# A follow-on shorthand: a backticked line number with no path, meaning "and
# also line N of whatever file the sentence just named". Nothing can resolve
# one - the file is carried in prose, and the number names a line rather than
# a thing - so a reader cannot check it and neither can this tool. `check`
# reports them so a citation that can be verified is written instead.
BARE_REF_RE = re.compile(r"`:(\d+)`")

# Directories holding point-in-time scaffolding: in-flight plans and specs,
# deleted in the change that ships the work (docs/CLAUDE.md). Their bare refs
# describe a tree that no longer exists and are never worth re-pinning, so
# they are exempt rather than counted against the gate.
_SCAFFOLDING_DIRS = ("docs/devel/plans/", "docs/superpowers/")


def is_scaffolding(doc):
    """True for a doc whose whole file is deleted when its work ships."""
    norm = os.path.normpath(doc).replace(os.sep, "/")
    return any(d.rstrip("/") + "/" in "/" + norm for d in _SCAFFOLDING_DIRS)


# A fence opens on ``` or ~~~ (3 or more of either character) and closes only
# on a marker using the SAME character, at least as long as the one that
# opened it - CommonMark's rule, so a stray `~~~` inside a ``` block does not
# end it early.
_FENCE_RE = re.compile(r"^\s*(`{3,}|~{3,})")


def _fence_advance(line, fence_marker, fence_opened_at, lineno):
    """One step of CommonMark fence-tracking; returns (marker, opened_at, is_content).

    `is_content` is true only for a line outside any fence - the one rule
    both `iter_citations` and `render` drive, so a stray `~~~` inside a ```
    block, or an unclosed fence, is handled identically wherever citations
    or links are found.
    """
    m = _FENCE_RE.match(line)
    if m:
        marker = m.group(1)
        if fence_marker is None:
            return marker, lineno, False
        if marker[0] == fence_marker[0] and len(marker) >= len(fence_marker):
            return None, None, False
        return fence_marker, fence_opened_at, False
    if fence_marker is not None:
        return fence_marker, fence_opened_at, False
    return fence_marker, fence_opened_at, True


def iter_citations(paths, problems=None):
    """(doc, doc_line, citation_text) for every citation outside a fence.

    A fenced code block is where a doc shows citation syntax rather than
    making a claim about the tree, so citations inside one are skipped. A
    document this cannot fully read - unopenable, or ending with a fence
    still open - is not silently treated as clean: pass a list as `problems`
    to receive one human-readable line per such document, in addition to
    whatever citations were found before the problem.
    """
    out = []
    for path, lineno, line in _iter_content_lines(paths, problems):
        for cm in CITE_RE.finditer(line):
            out.append((path, lineno, cm.group(1)))
    return out


def _iter_content_lines(paths, problems=None):
    """(doc, lineno, line) for every line of every doc outside a fence."""
    for path in paths:
        try:
            fh = open(path, encoding="utf-8", errors="replace")
        except OSError as exc:
            if problems is not None:
                problems.append(f"{path}: cannot open: {exc}")
            continue
        with fh:
            fence_marker = fence_opened_at = None
            for lineno, line in enumerate(fh, start=1):
                fence_marker, fence_opened_at, is_content = _fence_advance(
                    line, fence_marker, fence_opened_at, lineno)
                if is_content:
                    yield str(path), lineno, line
            if fence_marker is not None and problems is not None:
                problems.append(f"{path}:{fence_opened_at}: fence never closed")


def iter_bare_refs(paths, problems=None):
    """(doc, doc_line, line number) for every bare `:NNN` outside a fence."""
    return [(doc, lineno, int(m.group(1)))
            for doc, lineno, line in _iter_content_lines(paths, problems)
            for m in BARE_REF_RE.finditer(line)]


def check(paths, repo_root=".", only_files=None):
    """Advisory findings: unresolvable, ambiguous, or malformed citations,
    bare `:NNN` refs in a doc that outlives its work, plus any document a
    fenced-code problem or a read error kept from being fully scanned.

    Must never raise: this is `--check`'s whole implementation, and that mode
    is advisory - it exists to report broken citations, so a citation (or a
    document) too broken to even parse has to become a finding, not a
    traceback that hides every OTHER finding behind it.

    `only_files` (repo-root-relative paths) narrows the check to citations
    into those files: nothing else is resolved and bare refs are skipped, so
    a doc cited by a change is judged on what the change can have broken.
    """
    findings = []
    touched = ({os.path.normpath(f) for f in only_files}
               if only_files is not None else None)
    for doc, lineno, text in iter_citations(paths, problems=findings):
        if "#" not in text:
            continue
        if touched is not None and not _cites_any(doc, text, touched):
            continue
        try:
            resolve(text, repo_root=repo_root, relative_to=os.path.dirname(doc))
        except FileNotFoundError:
            findings.append(f"{doc}:{lineno}: no such file: {text}")
        except ValueError as exc:
            findings.append(f"{doc}:{lineno}: malformed citation {text!r}: {exc}")
        except (NotFound, Ambiguous) as exc:
            findings.append(f"{doc}:{lineno}: {text}: {exc}")
    bare = [] if touched is not None else iter_bare_refs(
        [p for p in paths if not is_scaffolding(p)])
    for doc, lineno, n in bare:
        findings.append(
            f"{doc}:{lineno}: bare `:{n}` names no file and cannot be resolved; "
            f"cite the thing it means (`path#name`)")
    return findings


# A local link's target, split at its first `#`: a scheme (`http:`,
# `https:`, `mailto:`, ...) names something outside the working tree and a
# pure #fragment has no path at all - neither has a file to re-base.
_URL_SCHEME_RE = re.compile(r"^[A-Za-z][A-Za-z0-9+.-]*:")

# What render() rewrites on a content line: an unresolved citation (from
# CITE_RE) or a markdown link/image target `[text](target)`. One regex, so
# a citation link and a doc-to-doc or image link go through the same
# rebasing step below rather than two separately-maintained rules for
# "where does this link point". Link text must be non-empty, and the target
# may hold no whitespace - `[…](const MoonrakerError&)` is an inline-code
# C++ lambda in prose, not a link (check_doc_refs.py's LINK_RE excludes
# both shapes for the same reason - an inline code span isn't a fence, so
# fence-tracking alone does not catch it).
_PIN_RE = re.compile(CITE_RE.pattern + r"|\[([^\]]+)\]\(([^)\s]+)\)")


def render(paths, out_dir, repo_root=".", problems=None):
    """Write a copy of each doc with every local relative link re-based.

    The pinned copy is the one to read in a terminal or publish; its line
    numbers and link targets are generated on demand, never committed, so
    moved code - and the pinned tree sitting deeper than the repo it copies
    from - cannot make either stale in git. An unresolved citation
    (`` `path#segment` ``) is resolved and turned into a link; an already-
    formed markdown link or image (`[text](target)`) keeps its text and
    gets its target re-based the same way. Both point at the source's real
    location in the working tree, never at a path inside the pinned tree,
    which holds doc copies only - so a link that resolves from the doc's own
    directory still resolves once the doc sits two levels under `out_dir`. A citation that fails to resolve, or a link whose
    target is a URL, a mailto:, or a pure #fragment, is left exactly as
    written.

    A fenced code block shows this syntax as an example rather than making
    a claim about the tree, so its lines are copied verbatim. A document a
    fenced-code problem or a read error kept from being fully processed is
    still rendered from what it did find - pass a list as `problems` to
    learn which document that happened to and why, instead of it passing
    silently. A doc whose own pinned destination would fall outside
    `out_dir` (for instance, one given by a path outside `repo_root`) is
    skipped rather than written somewhere a caller did not ask for; that
    skip is recorded in `problems` too.
    """
    out_dir = str(out_dir)
    out_root = os.path.abspath(out_dir)
    written = 0
    for path in paths:
        doc = str(path)
        try:
            with open(path, encoding="utf-8", errors="replace") as fh:
                text = fh.read()
        except OSError as exc:
            if problems is not None:
                problems.append(f"{doc}: cannot open: {exc}")
            continue
        dest = os.path.join(out_dir, os.path.relpath(doc, str(repo_root)))
        if os.path.commonpath([out_root, os.path.abspath(dest)]) != out_root:
            if problems is not None:
                problems.append(f"{doc}: pinned path falls outside {out_dir}, skipped")
            continue
        dest_dir = os.path.dirname(dest) or "."
        doc_dir = os.path.dirname(doc)
        rendered = []
        fence_marker = fence_opened_at = None
        for lineno, line in enumerate(text.split("\n"), start=1):
            fence_marker, fence_opened_at, is_content = _fence_advance(
                line, fence_marker, fence_opened_at, lineno)
            rendered.append(_pin_line(line, repo_root, doc_dir, dest_dir) if is_content else line)
        if fence_marker is not None and problems is not None:
            problems.append(f"{doc}:{fence_opened_at}: fence never closed")
        os.makedirs(dest_dir, exist_ok=True)
        with open(dest, "w", encoding="utf-8") as fh:
            fh.write("\n".join(rendered))
        written += 1
    return written


def _rebase(real_path, dest_dir):
    """Relative path from `dest_dir` (a pinned doc's own directory) to
    `real_path`'s actual location in the working tree."""
    return os.path.relpath(real_path, dest_dir)


def _rebase_target(target, doc_dir, dest_dir):
    """Rewrite a local relative link target to resolve from `dest_dir`.

    `doc_dir` is the citing document's own real directory - the base a relative
    target in it is written against. A URL, a mailto: link, or a pure
    #fragment link names nothing in the working tree and passes through
    unchanged; any other #fragment is kept on the rebased target intact.
    """
    path, has_frag, frag = target.partition("#")
    if not path or _URL_SCHEME_RE.match(path):
        return target
    real = os.path.normpath(os.path.join(doc_dir, path))
    rebased = _rebase(real, dest_dir)
    return f"{rebased}#{frag}" if has_frag else rebased


def _pin_line(line, repo_root, doc_dir, dest_dir):
    """Rewrite every citation and local link on a line already known to be
    outside a fence.

    A citation gets a freshly resolved line number and fragment; a plain
    link keeps whatever fragment it already had (see `_rebase_target`).
    Both compute their href the same way, through `_rebase`.
    """

    def replace(m):
        if m.group(1) is not None:
            text = m.group(1)
            if "#" not in text:
                return m.group(0)
            try:
                citation = parse_citation(text)
                full, lineno = locate(text, repo_root=repo_root, relative_to=doc_dir)
            except (NotFound, Ambiguous, FileNotFoundError, ValueError):
                return m.group(0)
            return f"[`{citation.path}:{lineno}`]({_rebase(full, dest_dir)}#L{lineno})"
        link_text, target = m.group(2), m.group(3)
        return f"[{link_text}]({_rebase_target(target, doc_dir, dest_dir)})"

    return _PIN_RE.sub(replace, line)


def _cites_any(doc, text, touched):
    """True when citation `text` in `doc` carries a `#scope` into a path in
    `touched` (normalized), under any base `_locate` would try. A touched
    path also covers everything beneath it, so a submodule's gitlink path
    selects the docs citing files inside the submodule."""
    if "#" not in text:
        return False
    path = text.split("#", 1)[0]
    for cand in _candidate_paths(path, ".", os.path.dirname(str(doc))):
        cand = os.path.normpath(cand)
        while cand not in ("", ".", "/"):
            if cand in touched:
                return True
            cand = os.path.dirname(cand)
    return False


def docs_citing(files, docs, repo_root="."):
    """The docs among `docs` that cite any of `files`, in `docs` order.

    `files` are repo-root-relative paths of changed code, including renamed
    and deleted ones: a citation into a file that is gone is exactly the
    breakage to catch, so nothing here needs the file to exist. A citation
    is matched by every base `_locate` would try for it (repo root, the
    citing doc's directory, that directory's parent), so a doc-relative
    citation counts too. Reads each doc once and resolves nothing, so it
    costs a fraction of `check`.
    """
    touched = {os.path.normpath(f) for f in files}
    if not touched:
        return []
    hits = []
    for doc in docs:
        if any(_cites_any(doc, text, touched)
               for _, _, text in iter_citations([doc])):
            hits.append(str(doc))
    return hits


def all_doc_targets():
    """Every tracked markdown doc a citation could live in.

    A doc outside the agent-facing set `_default_doc_targets` names (the
    README of an asset directory, say) still makes claims about the code.
    Submodule docs and the in-flight plan and research directories, which
    describe a tree that moves on, are left out. Outside a git checkout this
    is the default set.
    """
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import check_doc_refs as refs
    try:
        out = subprocess.run(["git", "ls-files", "-z", "--", "*.md"],
                             capture_output=True, check=True).stdout
    except (OSError, subprocess.CalledProcessError):
        return _default_doc_targets()
    exempt = tuple(os.path.join("docs", "devel", d) + os.sep
                   for d in refs.DEVEL_EXEMPT_SUBDIRS)
    return sorted(p for p in out.decode().split("\0")
                  if p and not p.startswith("lib" + os.sep)
                  and not p.startswith(exempt) and not os.path.islink(p))


def _default_doc_targets():
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import check_doc_refs as refs
    seen, out = set(), []
    for t in list(refs.scan_targets()) + list(refs.scan_devel_targets(["docs/devel"])):
        if t not in seen:
            seen.add(t)
            out.append(t)
    return out


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--resolve", metavar="CITATION",
                        help="print path:line for one citation")
    parser.add_argument("--check", nargs="*", metavar="PATH",
                        help="report unresolvable citations (advisory, always exit 0)")
    parser.add_argument("--strict", action="store_true",
                        help="with --check: exit 1 when any citation is unresolved")
    parser.add_argument("--only-files", nargs="+", metavar="FILE",
                        help="with --check: judge only citations into these files")
    parser.add_argument("--citing", nargs="+", metavar="FILE",
                        help="print the docs that cite any of these changed files")
    parser.add_argument("--render", metavar="OUT_DIR",
                        help="render docs with citations expanded to real line numbers")
    args = parser.parse_args(argv)
    if args.resolve:
        try:
            citation = parse_citation(args.resolve)
        except ValueError as exc:
            print(f"malformed citation {args.resolve!r}: {exc}", file=sys.stderr)
            return 1
        try:
            line = resolve(args.resolve)
        except FileNotFoundError:
            print(f"{citation.path}: no such file", file=sys.stderr)
            return 1
        except (NotFound, Ambiguous) as exc:
            print(f"{citation.path}: {exc}", file=sys.stderr)
            return 1
        print(f"{citation.path}:{line}")
        return 0
    if args.citing:
        for doc in docs_citing(args.citing, all_doc_targets()):
            print(doc)
        return 0
    if args.check is not None:
        # --check is advisory: its whole purpose is surfacing broken
        # citations, so nothing it examines - a malformed citation, an
        # unreadable doc, a bug check() itself does not yet know about - may
        # ever turn into a nonzero exit or an uncaught traceback in place of
        # a finding. The except below is the backstop for the last case.
        paths = args.check or all_doc_targets()
        try:
            findings = check(paths, only_files=args.only_files)
        except Exception as exc:
            findings = [f"internal error while checking: {exc}"]
        for f in findings:
            print(f)
        n = len(findings)
        print("✅ Citation anchors: all resolve" if not n
              else f"⚠️  Citation anchors: {n} finding(s)"
              + ("" if args.strict else ", advisory"))
        return 1 if (n and args.strict) else 0
    if args.render is not None:
        problems = []
        written = render(_default_doc_targets(), args.render, problems=problems)
        for p in problems:
            print(p)
        print(f"✓ rendered {written} doc(s) into {args.render}")
        return 0
    parser.print_help()
    return 0


if __name__ == "__main__":
    sys.exit(main())
