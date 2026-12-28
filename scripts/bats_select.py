#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Which tests/shell files a change has to run.

Every shell test file is product unless tests/shell/tooling-triggers.tsv gives
it trigger paths. Product files always run. A listed (tooling) file runs only when the change
touches one of its trigger paths or the file itself, because a test of the
build tooling cannot fail on a change the tooling never sees. The change is
everything that differs from the base: committed since it, staged, unstaged and
untracked.

A change to the table runs the files whose rows it added, removed or edited: a row
only decides when its own file runs, and the table check below catches a broken
one. A change to what every file shares (tests/shell/helpers.bash, setup_suite.bash,
fixtures/ or this script) runs everything, as does --all or
BATS_ALL=1. The nightly runs everything, so a trigger the table is missing is
caught within a day.

The table is checked on every run: a listed file that does not exist, a row
listed twice, or a trigger path that matches no tracked path is an error, since
a renamed script would otherwise stop triggering its test without a word.

--gate (land-gate's mode, BATS_GATE=1) narrows the product files too. A
change confined to PRODUCT_QUIET (the app's C++ and XML, the C++ and pytest
suites, docs) runs a product file only when the file names a changed path, or
when it drives the built app and the app's sources changed. Any other change
(scripts/, config/, assets/, the build, the plugin) runs every product file, as
without --gate: the installer and launcher tests read those through sourced
modules no path list can follow. Per-push CI and the nightly run without it.

--app needs|without splits the selection in two for a gate that starts bats
before its app build ends: "needs" keeps the files that drive the binary the
build links (a file calling require_app, or naming build/bin/), "without" keeps
the rest. CI's bats job builds no app, so every "without" file already passes
there with no binary on disk.

Prints the selected files, one per line, and a one-line summary on stderr.

Usage: bats_select.py [--base REF] [--all] [--gate] [--app needs|without] [--check] [--root DIR]
"""

import argparse
import os
import re
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import diff_base  # noqa: E402

SHELL_DIR = 'tests/shell'
TABLE = f'{SHELL_DIR}/tooling-triggers.tsv'
RUN_ALL = (
    f'{SHELL_DIR}/helpers.bash',
    f'{SHELL_DIR}/setup_suite.bash',
    f'{SHELL_DIR}/fixtures/',
    'scripts/bats_select.py',
    'scripts/diff_base.py',
)


# A file that drives the built app: require_app is the helper every such test
# skips through (the app-skip lint in test_code_lint.bats holds it to that), and
# build/bin/ catches a file that runs or reads the binary some other way. A file
# matched only by a comment or a fixture string waits too, which costs a few
# seconds of overlap and never a run against a half-linked binary.
NEEDS_APP = re.compile(r'\brequire_app\b|build/bin/')

# Under --gate, a change confined to these runs a product file only when the
# file names a changed path or drives the app (APP_SOURCES changed). A top-level
# tests/*.cpp or *.h and any *.md count as quiet too (product_quiet).
PRODUCT_QUIET = (
    'src/', 'include/', 'ui_xml/', 'translations/', 'docs/', '.claude/',
    'tests/unit/', 'tests/mocks/', 'tests/test_helpers/', 'tests/python/', 'tests/ui/',
)
APP_SOURCES = ('src/', 'include/', 'ui_xml/', 'translations/')


class TableError(Exception):
    pass


def git(root, *args):
    r = subprocess.run(['git', *args], cwd=root, stdout=subprocess.PIPE,
                       stderr=subprocess.PIPE, text=True, errors='replace')
    if r.returncode != 0:
        raise RuntimeError(f"git {' '.join(args)}: {r.stderr.strip()}")
    return r.stdout


def glob_re(pattern):
    """A trigger path as a regex over repo-relative paths (see the table's header)."""
    if pattern.endswith('/'):
        return re.compile(re.escape(pattern) + '.*')
    out, i = '', 0
    while i < len(pattern):
        if pattern.startswith('**', i):
            out += '.*'
            i += 2
        elif pattern[i] == '*':
            out += '[^/]*'
            i += 1
        elif pattern[i] == '?':
            out += '[^/]'
            i += 1
        else:
            out += re.escape(pattern[i])
            i += 1
    return re.compile(out)


def read_table(root, text=None):
    """{bats file: [trigger patterns]} from the table, or from `text` of another version."""
    rows = {}
    if text is None:
        text = (root / TABLE).read_text()
    for n, line in enumerate(text.splitlines(), 1):
        if not line.strip() or line.startswith('#'):
            continue
        name, sep, rest = line.partition('\t')
        if not sep or not rest.split():
            raise TableError(f'{TABLE}:{n}: want "<bats file> TAB <path> ...": {line!r}')
        if name in rows:
            raise TableError(f'{TABLE}:{n}: {name} is listed twice')
        rows[name] = rest.split()
    # Only a tooling bats file has triggers; the other rows are the growth gate's.
    return {n: p for n, p in rows.items() if n.endswith('.bats') and p != ['product']}


def changed_rows(root, base, rows):
    """Bats files whose table row differs from the base's: added, removed or edited."""
    if TABLE not in changed_paths(root, base):
        return set()
    try:
        old = read_table(root, git(root, 'show', f'{base}:{TABLE}'))
    except (RuntimeError, TableError):
        old = {}
    return {n for n in set(old) | set(rows) if old.get(n) != rows.get(n)}


def in_git_tree(root):
    """Is root a git checkout? An rsynced mirror is not, and has no diff to read."""
    try:
        return git(root, 'rev-parse', '--is-inside-work-tree').strip() == 'true'
    except RuntimeError:
        return False


def check_table(root, rows, tracked):
    """Every listed file exists and, given the tracked paths, every trigger matches one."""
    problems = []
    for name, patterns in rows.items():
        if not (root / name).is_file():
            problems.append(f'{name}: listed in {TABLE} but does not exist')
        if tracked is None:
            continue
        for p in patterns:
            rx = glob_re(p)
            if not any(rx.fullmatch(t) for t in tracked):
                problems.append(f'{name}: trigger {p} matches no tracked path')
    if problems:
        raise TableError('\n'.join(problems))


def changed_paths(root, base):
    """Paths that differ between base and the working tree, untracked included."""
    paths = set(git(root, 'diff', '--name-only', '--no-renames', base, '--').splitlines())
    paths |= set(git(root, 'ls-files', '--others', '--exclude-standard').splitlines())
    return paths


def product_quiet(path):
    """Is path one a product file never reads unless it names it?"""
    if path.startswith(PRODUCT_QUIET) or path.endswith('.md'):
        return True
    return re.fullmatch(r'tests/[^/]+\.(cpp|h)', path) is not None


def gate_wants_product(name, text, changed):
    """Under --gate: (does product file `name` run, why)."""
    loud = sorted(c for c in changed if not product_quiet(c))
    if loud:
        return True, loud[0]
    if name in changed:
        return True, 'changed'
    named = next((c for c in sorted(changed) if c in text), None)
    if named:
        return True, f'names {named}'
    if needs_app(text) and any(c.startswith(APP_SOURCES) for c in changed):
        return True, 'drives the built app'
    return False, ''


def select(all_files, rows, changed, run_all=False, gate_text=None, row_changes=()):
    """(files to run, why) for a change. Pure, for the tests.

    gate_text, a callable from a file to its text, turns on --gate's narrowing
    of the product files."""
    triggers = {name: [glob_re(p) for p in pats] for name, pats in rows.items()}
    if run_all:
        return sorted(all_files), 'everything was asked for'
    shared = sorted(c for c in changed for r in RUN_ALL
                    if c == r or (r.endswith('/') and c.startswith(r)))
    if shared:
        return sorted(all_files), f'{shared[0]} changed, which every file shares'
    chosen = []
    products = 0
    for f in sorted(all_files):
        if f not in triggers:
            products += 1
            if gate_text is None or gate_wants_product(f, gate_text(f), changed)[0]:
                chosen.append(f)
        elif f in changed or f in row_changes or any(rx.fullmatch(c) for rx in triggers[f] for c in changed):
            chosen.append(f)
    tooling = sum(1 for f in chosen if f in triggers)
    product_note = (f'{len(chosen) - tooling} product file(s)' if gate_text is None else
                    f'{len(chosen) - tooling} of {products} product file(s) the change reaches')
    return chosen, (f'{product_note} and {tooling} of '
                    f'{len(triggers)} tooling file(s) whose paths changed')


def needs_app(text):
    """Does a bats file's text drive the binary the app build links?"""
    return NEEDS_APP.search(text) is not None


def split_by_app(root, files, which):
    """The files of one half: 'needs' the built app, or 'without' it."""
    want = which == 'needs'
    return [f for f in files
            if needs_app((root / f).read_text(errors='replace')) == want]


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--base', help='diff against this ref (default: the fork point)')
    ap.add_argument('--all', action='store_true', help='select every file')
    ap.add_argument('--gate', action='store_true',
                    help="land-gate's mode: product files only when the change reaches them")
    ap.add_argument('--app', choices=('needs', 'without'),
                    help='keep only the files that drive the built app, or only the rest')
    ap.add_argument('--check', action='store_true', help='validate the table and exit')
    ap.add_argument('--root', default='.')
    args = ap.parse_args(argv)
    root = Path(args.root).resolve()

    repo = in_git_tree(root)
    try:
        rows = read_table(root)
        check_table(root, rows, git(root, 'ls-files').splitlines() if repo else None)
    except (TableError, RuntimeError) as e:
        print(f'bats_select: {e}', file=sys.stderr)
        return 2
    if args.check:
        print(f'bats_select: {len(rows)} tooling file(s) listed, every path resolves',
              file=sys.stderr)
        return 0

    all_files = {f'{SHELL_DIR}/{p.name}' for p in (root / SHELL_DIR).glob('*.bats')}
    run_all = args.all or os.environ.get('BATS_ALL') == '1'
    changed, base_note = set(), 'every file asked for'
    if not repo:
        run_all, base_note = True, 'not a git checkout, so no change to read'
    if not run_all:
        base, why = diff_base.resolve_base(root, args.base)
        try:
            changed = changed_paths(root, base)
        except RuntimeError as e:
            print(f'bats_select: {e}; running everything', file=sys.stderr)
            run_all = True
        base_note = diff_base.base_line(root, base, why)
    gate = args.gate or os.environ.get('BATS_GATE') == '1'
    gate_text = (lambda f: (root / f).read_text(errors='replace')) if gate else None
    row_changes = changed_rows(root, base, rows) if changed else set()
    chosen, why = select(all_files, rows, changed, run_all, gate_text, row_changes)
    if args.app:
        chosen = split_by_app(root, chosen, args.app)
        why += ('; only those that drive the built app' if args.app == 'needs'
                else '; only those that do not drive the built app')
    print(f'bats_select: {base_note}; {len(changed)} changed path(s); '
          f'running {len(chosen)} of {len(all_files)} file(s): {why}', file=sys.stderr)
    print('\n'.join(chosen))
    return 0


if __name__ == '__main__':
    sys.exit(main())
