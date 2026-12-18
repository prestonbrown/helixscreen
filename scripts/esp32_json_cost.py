#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""What nlohmann/json costs in an ESP32 firmware image, from its ELF alone.

The app is linked with LTO, so the map no longer says which object a function came
from. The DWARF line table still does: every address maps to the source file and line
the compiler attributes it to, and inlined code maps to the line of the function that
was inlined. So bytes on the vendored json.hpp's lines are JSON template code wherever
they sit, and a function's translation unit is the .cpp file holding most of its bytes.

Buckets:
  out-of-line   functions named nlohmann::... (parser, lexer, dump, iterators)
  std<json>     std:: functions instantiated over basic_json
  inlined       json.hpp bytes inside every other function, split by construct
                (building: json_ref and the initializer-list constructors;
                iteration: begin/end, iter_impl, items())
  callback      the callback parser's functions (json_sax_dom_callback_parser)

Line numbers are matched against this tree's vendored json.hpp, so measure an ELF built
from the same json.hpp, or name the one it was built from with --json-hpp. Host binutils read the Xtensa ELF; no IDF toolchain is needed.

usage: scripts/esp32_json_cost.py build/helixscreen_esp32.elf [--top 20] [--json]
"""

import argparse
import bisect
import collections
import json
import os
import re
import subprocess
import sys

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
VENDORED_JSON_HPP = os.path.join(
    REPO, "firmware/helixscreen-esp32/components/helixnet/shim/nlohmann/json.hpp"
)
JSON_FILE_MARK = "/nlohmann/json.hpp"

# Construct -> regexes for the first line of each block in json.hpp. A block runs from
# that line to the brace that closes it.
CONSTRUCTS = {
    "building": [
        r"^class json_ref\b",
        r"^\s*static basic_json array\(",
        r"^\s*static basic_json object\(",
        r"^\s*basic_json\(initializer_list_t init,",
    ],
    "iteration": [
        r"^\s*(const_)?iterator c?(begin|end)\(\)( const)? noexcept",
        r"^class iter_impl\b",
        r"^template<typename IteratorType> class iteration_proxy_value\b",
        r"^template<typename IteratorType> class iteration_proxy\b",
        r"^auto get\(const nlohmann::detail::iteration_proxy_value",
    ],
}


def block_end(lines, start):
    """Index of the line holding the brace that closes the block opened at or after start."""
    depth = 0
    opened = False
    for i in range(start, len(lines)):
        text = lines[i].split("//", 1)[0]
        text = re.sub(r"'(\\.|[^'])'", "", text)
        text = re.sub(r'"(\\.|[^"])*"', "", text)
        for ch in text:
            if ch == "{":
                depth += 1
                opened = True
            elif ch == "}":
                depth -= 1
                if opened and depth == 0:
                    return i
        if not opened and text.rstrip().endswith(";"):
            return i
    return len(lines) - 1


def construct_ranges(json_hpp_lines):
    """construct -> list of (first, last) 1-based json.hpp line ranges."""
    out = collections.defaultdict(list)
    for name, pats in CONSTRUCTS.items():
        for pat in pats:
            rx = re.compile(pat)
            for i, line in enumerate(json_hpp_lines):
                if rx.search(line):
                    out[name].append((i + 1, block_end(json_hpp_lines, i) + 1))
    return out


def classify_line(line_no, ranges):
    for name, spans in ranges.items():
        for lo, hi in spans:
            if lo <= line_no <= hi:
                return name
    return "other"


def parse_line_table(text_lines):
    """readelf -W --debug-dump=decodedline -> (sorted addresses, [(file, line)] per address)."""
    rows = {}
    cur = None
    row_re = re.compile(r"^\S+\s+(\d+)\s+0x([0-9a-f]+)")
    for line in text_lines:
        if line.endswith(":\n") and ("/" in line or "<" in line):
            cur = os.path.normpath(line[:-2].removeprefix("CU: "))
            continue
        m = row_re.match(line)
        if m and cur is not None:
            rows[int(m.group(2), 16)] = (cur, int(m.group(1)))
    addrs = sorted(rows)
    return addrs, [rows[a] for a in addrs]


def parse_nm(text_lines):
    """nm -S output -> [(addr, size, name)] for sized code symbols, one per address."""
    seen = {}
    for line in text_lines:
        parts = line.split(None, 3)
        if len(parts) < 4 or parts[2] not in "tTwW":
            continue
        addr, size = int(parts[0], 16), int(parts[1], 16)
        if size == 0 or addr in seen:
            continue
        seen[addr] = (addr, size, parts[3].strip())
    return sorted(seen.values())


def symbol_kind(name):
    if re.match(r"_ZNK?8nlohmann", name):
        return "nlohmann"
    if re.match(r"_ZNK?St|_ZSt", name):
        return "std<json>" if "nlohmann" in name else "std"
    return "other"


def measure(funcs, addrs, rows, ranges):
    totals = collections.Counter()
    by_tu = collections.Counter()
    by_construct = collections.Counter()
    construct_funcs = collections.defaultdict(set)
    callback = 0
    for addr, size, name in funcs:
        kind = symbol_kind(name)
        if kind == "nlohmann":
            totals["out-of-line"] += size
            if "json_sax_dom_callback_parser" in name:
                callback += size
            continue
        if kind == "std<json>":
            totals["std<json>"] += size
            continue
        end = addr + size
        per_file = collections.Counter()
        json_bytes = 0
        i = max(bisect.bisect_right(addrs, addr) - 1, 0)
        while i < len(addrs) and addrs[i] < end:
            lo = max(addrs[i], addr)
            hi = min(addrs[i + 1] if i + 1 < len(addrs) else end, end)
            if hi > lo:
                path, line_no = rows[i]
                per_file[path] += hi - lo
                if JSON_FILE_MARK in path:
                    json_bytes += hi - lo
                    c = classify_line(line_no, ranges)
                    by_construct[c] += hi - lo
                    construct_funcs[c].add(addr)
            i += 1
        if json_bytes:
            cpp = [(v, p) for p, v in per_file.items() if re.search(r"\.(cpp|cc|c)$", p)]
            by_tu[max(cpp)[1] if cpp else "-"] += json_bytes
            totals["inlined"] += json_bytes
    totals["callback"] = callback
    return {
        "totals": dict(totals),
        "inlined_by_construct": {
            k: {"bytes": v, "functions": len(construct_funcs[k])} for k, v in by_construct.items()
        },
        "inlined_by_tu": by_tu.most_common(),
    }


def short_tu(path):
    for mark in ("/src/", "/firmware/", "/lib/"):
        if mark in path:
            return mark.strip("/") + "/" + path.split(mark, 1)[1]
    return path


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("elf")
    ap.add_argument("--top", type=int, default=20, help="translation units to list")
    ap.add_argument("--json", action="store_true", help="print the report as JSON")
    ap.add_argument("--json-hpp", default=VENDORED_JSON_HPP,
                    help="the json.hpp the ELF was built from (default: this tree's)")
    ap.add_argument("--readelf", default="readelf")
    ap.add_argument("--nm", default="nm")
    args = ap.parse_args()

    with open(args.json_hpp, errors="replace") as f:
        ranges = construct_ranges(f.readlines())
    lt = subprocess.run(
        [args.readelf, "-W", "--debug-dump=decodedline", args.elf],
        capture_output=True, text=True, errors="replace", check=True,
    )
    addrs, rows = parse_line_table(lt.stdout.splitlines(keepends=True))
    if not addrs:
        sys.exit("esp32_json_cost: no line table in the ELF (built without -g?)")
    nm = subprocess.run(
        [args.nm, "-S", "--defined-only", args.elf],
        capture_output=True, text=True, errors="replace", check=True,
    )
    report = measure(parse_nm(nm.stdout.splitlines()), addrs, rows, ranges)

    if args.json:
        report["inlined_by_tu"] = report["inlined_by_tu"][: args.top]
        print(json.dumps(report, indent=2))
        return
    t = report["totals"]
    print(f"out-of-line nlohmann   {t.get('out-of-line', 0):9,d} B")
    print(f"  callback parser      {t.get('callback', 0):9,d} B")
    print(f"std<json>              {t.get('std<json>', 0):9,d} B")
    print(f"inlined json.hpp       {t.get('inlined', 0):9,d} B")
    for k, v in sorted(report["inlined_by_construct"].items(), key=lambda kv: -kv[1]["bytes"]):
        print(f"  {k:<20} {v['bytes']:9,d} B in {v['functions']} functions")
    print(f"\ntop {args.top} translation units by inlined json.hpp bytes")
    for tu, b in report["inlined_by_tu"][: args.top]:
        print(f"{b:9,d}  {short_tu(tu)}")


if __name__ == "__main__":
    main()
