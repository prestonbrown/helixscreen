#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Hot-code ordering: place the code a running screen touches in one contiguous region.

The idle loop on a small board touches a few MB of code spread across the whole
text segment, and the kernel's fault-around keeps the 64 kB window around every
touched page mapped. Linking the touched input sections first, in one output
section, lets the rest of the binary stay out of memory once reclaim has run.

Subcommands:

  trace-to-list MAP PAGEMAP SEG_START [--source TEXT]
      Turn a device trace into a hot list. MAP is the GNU ld link map of the
      traced binary (-Wl,-Map), PAGEMAP the /proc/<pid>/pagemap bytes for its
      r-x segment (one u64 per 4 kB page, bit 63 = present), SEG_START the
      segment's start address in hex. The list goes to stdout.

  gen-ld LIST
      Write the linker script for a hot list to stdout. The script uses INSERT,
      so bfd keeps its built-in default script and only these sections move.
      A name that matches nothing in a link is ignored by ld: a stale list costs
      part of the saving, never the link.

  coverage LIST MAP [--warn-below PCT] [--out FILE]
      How much of a hot list the link actually placed. Prints one summary line,
      and a warning below the threshold. Always exits 0: a low number is a
      reason to refresh the list, never a reason to fail a build.

List format, one hot input section per line, in placement order:
    <output section>\\t<ld input pattern>\\t<bytes when traced>
Output section is .text or .rodata. Lines starting with # are comments.
"""
import argparse
import os
import re
import struct
import sys
from dataclasses import dataclass

PAGE = 4096
OUTPUTS = ('.text', '.rodata')
HOT_SECTION = {'.text': '.text.helix_hot', '.rodata': '.rodata.helix_hot'}
DEFAULT_WARN_BELOW = 85.0

# GCC numbers the clones and LTO-local copies it makes per build, so the same
# function is .isra.3 in one link and .isra.5 in the next.
_CLONE_COUNTER = re.compile(r'\.(isra|constprop|lto_priv|part|cold|localalias)\.\d+')
# What may appear in a list pattern. Mangled names and archive member names fit;
# anything else could change the meaning of the linker script, so it is skipped.
_SAFE_SECTION = re.compile(r'^\.[A-Za-z0-9_.$*]+$')
_SAFE_FILE = re.compile(r'^\*[A-Za-z0-9_.+\-]*(\.a:[A-Za-z0-9_.+\-]+\.o)?$')
_ARCHIVE_MEMBER = re.compile(r'^(?:.*/)?([^/(]+\.a)\((.+)\)$')


@dataclass
class InputSection:
    output: str
    name: str
    addr: int
    size: int
    file: str


@dataclass
class ListEntry:
    output: str
    pattern: str
    size: int


def normalize_section_name(name):
    """Replace per-build clone counters with a wildcard."""
    return _CLONE_COUNTER.sub(lambda m: f'.{m.group(1)}.*', name)


def _is_ltrans(path):
    return '.ltrans' in path or path.startswith('/tmp/')


def _is_linker_generated(path):
    return ' ' in path or path.startswith('linker')


def _is_merged(name):
    return name.startswith('.rodata.str') or name.startswith('.rodata.cst')


def input_pattern(name, path, wildcard=True):
    """The ld input-section pattern that selects this section in any later link."""
    if wildcard:
        name = normalize_section_name(name)
    m = _ARCHIVE_MEMBER.match(path)
    if m:
        return f'*{m.group(1)}:{m.group(2)}({name})'
    if _is_ltrans(path):
        return f'*({name})'
    return f'*{path.rsplit("/", 1)[-1]}({name})'


def parse_map(text, outputs):
    """Input sections, and the script statement each sits under, per output section.

    Returns (sections, statements): sections is a list of InputSection in map
    order; statements maps each output section to [(statement, [InputSection])].
    """
    sections = []
    statements = {o: [] for o in outputs}
    out = None
    pending = None
    current = None
    lines = text.splitlines()
    for i, line in enumerate(lines):
        if not line.startswith(' '):
            m = re.match(r'^(\.\S+)(?:\s+0x[0-9a-fA-F]+\s+0x[0-9a-fA-F]+)?\s*$', line)
            out = m.group(1) if m else None
            pending = None
            current = None
            continue
        if out not in outputs:
            continue
        stripped = line.strip()
        if line.startswith(' *') and not line.startswith(' *fill*'):
            current = (stripped, [])
            statements[out].append(current)
            pending = None
            continue
        m = re.match(r'^ (\.\S+)\s+0x([0-9a-fA-F]+)\s+0x([0-9a-fA-F]+)\s+(\S.*)$', line)
        if m:
            name, addr, size, path = m.group(1), int(m.group(2), 16), int(m.group(3), 16), m.group(4)
        else:
            m = re.match(r'^ (\.\S+)\s*$', line)
            if m:
                pending = m.group(1)
                continue
            m = re.match(r'^\s+0x([0-9a-fA-F]+)\s+0x([0-9a-fA-F]+)\s+(\S.*)$', line)
            if not (m and pending):
                continue
            name, addr, size, path = pending, int(m.group(1), 16), int(m.group(2), 16), m.group(3)
        pending = None
        sec = InputSection(out, name, addr, size, path.strip())
        sections.append(sec)
        if current is not None:
            current[1].append(sec)
    return sections, statements


def present_pages(pagemap, seg_start):
    """Page numbers whose pagemap entry has the present bit (63) set."""
    first = seg_start // PAGE
    return {first + i for i in range(len(pagemap) // 8)
            if struct.unpack_from('<Q', pagemap, i * 8)[0] >> 63}


def _placeable(s):
    if s.size == 0 or _is_linker_generated(s.file):
        return False
    if s.output == '.rodata' and _is_merged(s.name):
        return False
    # One ltrans partition's unnamed bulk: matching it would move all of it.
    return not (s.name == s.output and _is_ltrans(s.file))


def trace_to_list(map_text, pagemap, seg_start):
    """Hot list entries for every placeable input section that overlaps a present page.

    A clone counter becomes a wildcard so the entry survives the next build. GCC
    also numbers same-named statics from different files (every font's
    glyph_bitmap is glyph_bitmap.lto_priv.N), and there the wildcard would pull
    in every font. So an entry keeps its exact name when the wildcard would match
    more cold bytes than hot ones.
    """
    pages = present_pages(pagemap, seg_start)
    sections, _ = parse_map(map_text, OUTPUTS)
    placeable = [s for s in sections if _placeable(s)]
    hot_secs = [s for s in placeable
                if any(p in pages for p in range(s.addr // PAGE, (s.addr + s.size - 1) // PAGE + 1))]
    all_bytes, hot_bytes = {}, {}
    for group, secs in ((all_bytes, placeable), (hot_bytes, hot_secs)):
        for s in secs:
            key = (s.output, input_pattern(s.name, s.file))
            group[key] = group.get(key, 0) + s.size
    entries = {}
    for s in hot_secs:
        key = (s.output, input_pattern(s.name, s.file))
        if all_bytes[key] - hot_bytes[key] > hot_bytes[key]:
            key = (s.output, input_pattern(s.name, s.file, wildcard=False))
        if key in entries:
            entries[key].size += s.size
        else:
            entries[key] = ListEntry(s.output, key[1], s.size)
    return list(entries.values())


def format_list(entries, source):
    lines = ['# hotcode list: <output section>\t<ld input pattern>\t<bytes when traced>',
             f'# source: {source}']
    lines += [f'{e.output}\t{e.pattern}\t{e.size}' for e in entries]
    return '\n'.join(lines) + '\n'


def parse_list(text):
    """List entries; a malformed line raises ValueError naming it."""
    entries = []
    for n, line in enumerate(text.splitlines(), 1):
        if not line.strip() or line.startswith('#'):
            continue
        parts = line.split('\t')
        if len(parts) != 3 or parts[0] not in OUTPUTS or not parts[2].isdigit():
            raise ValueError(f'hot list line {n} is malformed: {line!r}')
        entries.append(ListEntry(parts[0], parts[1], int(parts[2])))
    return entries


def is_safe_pattern(pattern):
    m = re.match(r'^([^()]*)\(([^()]*)\)$', pattern)
    return bool(m and _SAFE_FILE.match(m.group(1)) and _SAFE_SECTION.match(m.group(2)))


def generate_ld(entries):
    """(script text, number of entries skipped as unsafe)."""
    safe = [e for e in entries if is_safe_pattern(e.pattern)]
    skipped = len(entries) - len(safe)
    blocks = []
    for output in OUTPUTS:
        pats = [e.pattern for e in safe if e.output == output]
        if not pats:
            continue
        hot = HOT_SECTION[output]
        tag = output.lstrip('.')
        body = '\n'.join(f'    {p}' for p in pats)
        blocks.append(
            f'SECTIONS\n{{\n  {hot} :\n  {{\n'
            f'    HIDDEN(__helix_hot_{tag}_start = .);\n{body}\n'
            f'    HIDDEN(__helix_hot_{tag}_end = .);\n  }}\n}}\nINSERT BEFORE {output};\n')
    header = ('/* Generated by scripts/hotcode.py gen-ld from the hot list. Do not edit. */\n')
    return header + '\n'.join(blocks), skipped


@dataclass
class Coverage:
    listed_bytes: int
    placed_bytes: int
    listed_names: int
    matched_names: int
    missing: list  # ListEntry, largest first

    @property
    def byte_pct(self):
        return 100.0 * self.placed_bytes / self.listed_bytes if self.listed_bytes else 0.0


def _squash(s):
    return re.sub(r'\s+', '', s)


def compute_coverage(entries, map_text):
    """Compare a hot list with what the link placed in the hot output sections.

    Each list pattern counts up to the bytes it was traced at, so a function that
    grew, or a wildcard that now matches two clones, never pushes coverage past
    what the list asked for.
    """
    _, statements = parse_map(map_text, tuple(HOT_SECTION.values()))
    matched = {}
    for output, hot in HOT_SECTION.items():
        for stmt, secs in statements[hot]:
            key = (output, _squash(stmt))
            matched[key] = matched.get(key, 0) + sum(s.size for s in secs)
    listed = placed = names = 0
    missing = []
    for e in entries:
        got = matched.get((e.output, _squash(e.pattern)), 0)
        listed += e.size
        placed += min(got, e.size)
        if got:
            names += 1
        else:
            missing.append(e)
    missing.sort(key=lambda e: -e.size)
    return Coverage(listed, placed, len(entries), names, missing)


def coverage_report(cov, warn_below):
    """(summary line, warning line or None, detail lines)."""
    line = (f'hotcode coverage: {cov.byte_pct:.1f}% of listed bytes placed '
            f'({cov.placed_bytes / 1024:,.1f} of {cov.listed_bytes / 1024:,.1f} kB), '
            f'{cov.matched_names:,} of {cov.listed_names:,} patterns matched')
    warning = None
    if cov.byte_pct < warn_below:
        warning = (f'hotcode coverage {cov.byte_pct:.1f}% is under {warn_below:g}%: '
                   'refresh the hot list (docs/devel/BUILD_SYSTEM.md, "Hot-code ordering")')
    detail = [f'  missing {e.size:>7} B  {e.output}  {e.pattern}' for e in cov.missing[:20]]
    return line, warning, detail


def _warn(msg):
    if os.environ.get('GITHUB_ACTIONS') == 'true':
        print(f'::warning title=hotcode coverage::{msg}')
    else:
        print(f'WARNING: {msg}')


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    sub = ap.add_subparsers(dest='cmd', required=True)
    t = sub.add_parser('trace-to-list')
    t.add_argument('map')
    t.add_argument('pagemap')
    t.add_argument('seg_start')
    t.add_argument('--source', default='')
    g = sub.add_parser('gen-ld')
    g.add_argument('list')
    c = sub.add_parser('coverage')
    c.add_argument('list')
    c.add_argument('map')
    c.add_argument('--warn-below', type=float, default=DEFAULT_WARN_BELOW)
    c.add_argument('--out')
    a = ap.parse_args(argv)

    if a.cmd == 'trace-to-list':
        with open(a.map, errors='replace') as f:
            map_text = f.read()
        with open(a.pagemap, 'rb') as f:
            pagemap = f.read()
        entries = trace_to_list(map_text, pagemap, int(a.seg_start, 16))
        sys.stdout.write(format_list(entries, a.source or os.path.basename(a.map)))
        by_out = {o: sum(e.size for e in entries if e.output == o) for o in OUTPUTS}
        print(f'{len(entries)} patterns: ' + ', '.join(
            f'{o} {b // 1024:,} kB' for o, b in by_out.items()), file=sys.stderr)
        return 0

    if a.cmd == 'gen-ld':
        with open(a.list) as f:
            try:
                entries = parse_list(f.read())
            except ValueError as e:
                print(f'hotcode: {a.list}: {e}', file=sys.stderr)
                return 1
        script, skipped = generate_ld(entries)
        if skipped:
            print(f'hotcode: skipped {skipped} list entries with characters a linker '
                  'script cannot carry', file=sys.stderr)
        sys.stdout.write(script)
        return 0

    # coverage: report, never fail the build.
    try:
        with open(a.list) as f:
            entries = parse_list(f.read())
        with open(a.map, errors='replace') as f:
            map_text = f.read()
    except (OSError, ValueError) as e:
        _warn(f'hotcode coverage could not be computed: {e}')
        return 0
    line, warning, detail = coverage_report(compute_coverage(entries, map_text), a.warn_below)
    print(line)
    if warning:
        _warn(warning)
        print('\n'.join(detail))
    if a.out:
        with open(a.out, 'w') as f:
            f.write('\n'.join([line] + ([warning] if warning else []) + detail) + '\n')
    return 0


if __name__ == '__main__':
    sys.exit(main())
