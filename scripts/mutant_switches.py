#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Rewrite src/ and include/ so one test binary holds thousands of switchable breaks.

  scripts/mutant_switches.py apply TREE --map mutants.tsv [--drop ids.txt]

Run it on a throwaway tree only: it edits the sources in place, and refuses a main
checkout, a git tree with uncommitted changes, and a tree it already rewrote. Three kinds:

  cond   if (c)            ->  if ((static_cast<bool>(c)) != HM(n))
  ret    return a == b;    ->  return ((a == b) != HM(n));
  call   foo.bar(x);       ->  if (!HM(n)) foo.bar(x);

HM(n) (tests/mutant_switch.h) records that the line was reached and is true only
while mutant n is the active one, so with none active the program is unchanged.
Loops, `if constexpr`, declarations, macros and logging calls are left alone.
MAP gets: id, kind, file, line, text. IDs in --drop (sites that do not compile)
are left unswitched and keep their number.
"""

from __future__ import annotations

import argparse
import re
import subprocess
import sys
from pathlib import Path

SKIP_FILES = re.compile(r"(^|/)(generated|vendor|third_party)/|catch_amalgamated|mutant_switch|translations?_data|_font")
CALL_SKIP = re.compile(r"^(spdlog::|return\b|delete\b|throw\b|using\b|static_assert|assert\b|REQUIRE|CHECK|LV_LOG|SPDLOG|HELIX_LOG|co_|goto\b|case\b|else\b|if\b|for\b|while\b|switch\b|do\b|operator|typedef|namespace|template)")
CALL_RE = re.compile(r"^(\s+)((?:\(void\))?[A-Za-z_][\w:]*(?:<[\w:, *]+>)?(?:(?:\.|->|::)[A-Za-z_]\w*)*\(.*\);)\s*(//.*)?$")
IDENT_DECL = re.compile(r"^[A-Za-z_][\w:<>]*\s+[A-Za-z_]\w*\(")


def blank(text: str) -> str:
    """The text with comments, strings and preprocessor lines spaced out, same length."""
    out = list(text)

    def wipe(a, b):
        for i in range(a, b):
            if out[i] != "\n":
                out[i] = " "

    pat = re.compile(
        r'//[^\n]*|/\*.*?\*/|R"([^(\s]*)\(.*?\)\1"|"(?:\\.|[^"\\\n])*"|(?<![0-9a-fA-F])\'(?:\\.|[^\'\\\n])+\'|^[ \t]*#(?:[^\n\\]|\\.|\\\n)*',
        re.S | re.M,
    )
    for m in pat.finditer(text):
        s, e = m.span()
        if m.group().startswith(('"', "R\"", "'")):
            wipe(s + 1, e - 1)
        else:
            wipe(s, e)
    return "".join(out)


def close(b: str, i: int) -> int:
    depth = 0
    for j in range(i, min(len(b), i + 4000)):
        if b[j] == "(":
            depth += 1
        elif b[j] == ")":
            depth -= 1
            if depth == 0:
                return j
    return -1


def assigns(s: str) -> bool:
    return bool(re.search(r"(?<![=!<>+\-*/%&|^])=(?!=)", s))


def constexpr_spans(b: str) -> list[tuple[int, int]]:
    spans = []
    for m in re.finditer(r"\b(?:constexpr|consteval)\b[^;{}=]*\([^;{}]*\)[^;{}]*\{", b):
        depth = 0
        for j in range(m.end() - 1, len(b)):
            depth += (b[j] == "{") - (b[j] == "}")
            if depth == 0:
                spans.append((m.start(), j))
                break
    return spans


def sites(text: str):
    b = blank(text)
    spans = constexpr_spans(b)
    free = lambda p: not any(s <= p <= e for s, e in spans)
    found = []
    for m in re.finditer(r"\bif\s*\(", b):
        o = m.end() - 1
        c = close(b, o)
        inner = b[o + 1 : c] if c > 0 else ";"
        if ";" in inner or "{" in inner or assigns(inner) or not free(o):
            continue
        found.append((o + 1, c, "cond"))
    for m in re.finditer(r"\breturn\s+([^;{}]*?);", b):
        s = m.group(1)
        flat = s
        while True:
            n = re.sub(r"\([^()]*\)", "", flat)
            if n == flat:
                break
            flat = n
        if "?" in flat or "," in flat or assigns(flat) or "[" in flat or "<<" in flat or not free(m.start()):
            continue
        if re.search(r"==|!=|&&|\|\||\s[<>]=?\s", flat) or re.match(r"!\s*\w", flat):
            found.append((m.start(1), m.end(1), "ret"))
    pos = 0
    prev = ";"
    raw_lines = text.split("\n")
    for raw, bl in zip(raw_lines, b.split("\n")):
        m = CALL_RE.match(bl)
        body = bl.strip()
        if m and re.search(r"[;{}:]$", prev) and not CALL_SKIP.match(body) and not IDENT_DECL.match(body):
            s = pos + len(m.group(1))
            e = pos + m.end(2)
            depth_ok = close(b, b.index("(", s if not body.startswith("(void)") else s + 6)) <= e
            ctor_like = re.match(r"[A-Z]\w*\(", body) is not None  # a constructor's declaration
            if not ctor_like and free(s) and depth_ok and body.count(";") == 1 and "spdlog" not in body:
                found.append((s, e, "call"))
        if body:
            prev = body
        pos += len(raw) + 1
    return sorted(found)


def refusal(tree: Path) -> str | None:
    """Why TREE must not be rewritten, or None."""
    def git(*args: str) -> str | None:
        r = subprocess.run(["git", "-C", str(tree), *args], capture_output=True, text=True)
        return r.stdout.strip() if r.returncode == 0 else None

    if git("rev-parse", "--is-inside-work-tree") == "true":
        if git("rev-parse", "--absolute-git-dir") == git("rev-parse", "--path-format=absolute", "--git-common-dir"):
            return "it is a main checkout; use a worktree or a copy"
        if git("status", "--porcelain", "--untracked-files=no", "--", "src", "include"):
            return "src/ or include/ has uncommitted changes"
    for d in ("include", "src"):
        for p in (tree / d).rglob("*"):
            if p.suffix in (".cpp", ".h") and not p.is_symlink() and "HM(" in p.read_text(errors="replace"):
                return f"it is already rewritten ({p.relative_to(tree)})"
    return None


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("mode", choices=["apply"])
    ap.add_argument("tree", type=Path)
    ap.add_argument("--map", type=Path, required=True)
    ap.add_argument("--drop", type=Path)
    a = ap.parse_args()
    why = refusal(a.tree)
    if why:
        print(f"mutant_switches.py: refusing {a.tree}: {why}", file=sys.stderr)
        return 1
    drop = set(map(int, a.drop.read_text().split())) if a.drop and a.drop.exists() else set()
    n = 0
    rows = []
    for d in ("include", "src"):
        for p in sorted((a.tree / d).rglob("*")):
            rel = p.relative_to(a.tree).as_posix()
            if p.suffix not in (".cpp", ".h") or p.is_symlink() or SKIP_FILES.search(rel):
                continue
            text = p.read_text(errors="surrogateescape")
            if p.suffix == ".h" and 'extern "C"' in text:
                continue
            edits = []
            for s, e, kind in sites(text):
                n += 1
                if n in drop:
                    continue
                rows.append((n, kind, rel, text.count("\n", 0, s) + 1, " ".join(text[s:e].split())[:160]))
                if kind == "cond":
                    edits += [(s, "(static_cast<bool>("), (e, f")) != HM({n})")]
                elif kind == "ret":
                    edits += [(s, "(("), (e, f") != HM({n}))")]
                else:
                    edits.append((s, f"if (!HM({n})) "))
            # Inner edits at one offset must open after and close before outer ones.
            for at, ins in sorted(edits, key=lambda x: -x[0]):
                text = text[:at] + ins + text[at:]
            if edits:
                p.write_text(text, errors="surrogateescape")
    a.map.write_text("".join("\t".join(map(str, r)) + "\n" for r in rows))
    kinds = {k: sum(r[1] == k for r in rows) for k in ("cond", "ret", "call")}
    print(f"{len(rows)} switchable breaks {kinds}, highest id {n}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
