#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The license files every HelixScreen package carries.

COPYRIGHT § "THIRD-PARTY COMPONENTS" is the component list: each bullet is
`- Name (path[, path...]) - License`. A path is a directory (its LICENSE /
COPYING files are taken), a license text file, or a source file (its license
comment is taken).

  write OUT
      Write every listed component's license text to OUT. Fails, naming the
      component, when a listed one has no text, when the in-app list
      (ui_xml/about_settings_overlay.xml) names one COPYRIGHT does not, or when
      a lib/ directory is in no bullet.
  lint
      The same failures without writing anything. Where a library in lib/ is not
      checked out, only its name is checked, and the output says so.
  check ARCHIVE...
      Fail when a zip, apk, aab or ipa lacks any of the license files.
"""

import argparse
import os
import re
import subprocess
import sys
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.realpath(__file__)))
NOTICES = 'THIRD-PARTY-NOTICES.txt'
PACKAGE_FILES = ('LICENSE', 'LICENSE-EXCEPTIONS.md', 'COPYRIGHT', NOTICES)
LICENSE_NAME = re.compile(r'^(LICEN[CS]E|COPYING|COPYRIGHTS)([.-].*)?$', re.IGNORECASE)
SOURCE_SUFFIXES = ('.c', '.cpp', '.h', '.hpp')
COMMENT = re.compile(r'/\*.*?\*/|(?:^[ \t]*//[^\n]*\n)+', re.DOTALL | re.MULTILINE)
# Phrases that mark a comment as the license itself, not a mention of one.
GRANT = re.compile(r'Permission is hereby granted|Redistribution and use in source|'
                   r'ALTERNATIVE A|put in the public domain|100% Public Domain|'
                   r'under the terms of the GNU General Public License', re.IGNORECASE)


def read(path):
    with open(path, encoding='utf-8', errors='replace') as f:
        return f.read()


def components(copyright_text):
    """[(name, [paths], license)] from COPYRIGHT's third-party section."""
    section = copyright_text.split('THIRD-PARTY COMPONENTS', 1)[-1].split('\n=====', 1)[0]
    bullets = re.findall(r'^- (.*(?:\n  .*)*)', section, re.MULTILINE)
    found = []
    for bullet in bullets:
        line = ' '.join(part.strip() for part in bullet.split('\n'))
        m = re.match(r'(.+?) \(([^()]+)\) - (.+)$', line)
        if not m:
            raise ValueError(f'COPYRIGHT: cannot read the component line "- {line}"')
        found.append((m.group(1).split(',')[0], [p.strip() for p in m.group(2).split(',')],
                      m.group(3)))
    if not found:
        raise ValueError('COPYRIGHT: no components under THIRD-PARTY COMPONENTS')
    return found


def texts_at(root, path):
    """[(file, text)] of the license text `path` holds."""
    full = os.path.join(root, path)
    if os.path.isdir(full):
        names = sorted(n for n in os.listdir(full)
                       if LICENSE_NAME.match(n) and os.path.isfile(os.path.join(full, n)))
        return [(f'{path}/{n}', read(os.path.join(full, n))) for n in names]
    if not os.path.isfile(full):
        return []
    text = read(full)
    if path.endswith(SOURCE_SUFFIXES):
        blocks = [b.rstrip() for b in COMMENT.findall(text) if GRANT.search(b)]
        text = '\n\n'.join(blocks)
    return [(path, text)] if text.strip() else []


def in_app_names(root):
    xml = read(os.path.join(root, 'ui_xml', 'about_settings_overlay.xml'))
    m = re.search(r'name="licenses_text"[^>]*?\stext="([^"]*)"', xml, re.DOTALL)
    if not m:
        raise ValueError('about_settings_overlay.xml: no licenses_text list')
    names = [line.split(' — ')[0].strip() for line in m.group(1).split('&#10;')]
    return [n for n in names if n and n != 'HelixScreen']


def lib_dirs(root):
    """The directories of lib/ that git tracks, or all of them outside a git checkout. A worktree
    can hold links to libraries of another branch."""
    git = subprocess.run(['git', '-C', root, 'ls-files', '--', 'lib'],
                         stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, universal_newlines=True)
    names = ['/'.join(f.split('/')[:2]) for f in git.stdout.splitlines()]
    if git.returncode != 0 or not names:
        names = [f'lib/{n}' for n in os.listdir(os.path.join(root, 'lib'))]
    return sorted({n for n in names if os.path.isdir(os.path.join(root, n))})


def absent_library(root, path):
    """The lib/ directory `path` is in when nothing is checked out there, else None."""
    parts = path.split('/')
    if parts[0] != 'lib' or len(parts) < 2:
        return None
    library = os.path.join(root, *parts[:2])
    return '/'.join(parts[:2]) if not os.path.isdir(library) or not os.listdir(library) else None


def unlisted(root, listed):
    """Names in the in-app list, and lib/ directories, that no COPYRIGHT bullet covers."""
    problems = []
    lower = [name.lower() for name, _, _ in listed]
    for name in in_app_names(root):
        if not any(n == name.lower() or n.startswith(name.lower() + ' ') for n in lower):
            problems.append(f'{name}: in the in-app license list, not in COPYRIGHT')
    paths = [p for _, ps, _ in listed for p in ps]
    for rel in lib_dirs(root):
        if not any(p == rel or p.startswith(rel + '/') for p in paths):
            problems.append(f'{rel}: no COPYRIGHT component names it')
    return problems


def gather(root, names_only_when_absent=False):
    """(entries, problems, absent): each component with its license texts, what is wrong, and
    the libraries passed over because they are not checked out."""
    listed = components(read(os.path.join(root, 'COPYRIGHT')))
    problems = unlisted(root, listed)
    entries, absent = [], set()
    for name, paths, license_name in listed:
        found = []
        for path in paths:
            library = absent_library(root, path) if names_only_when_absent else None
            if library:
                absent.add(library)
                continue
            texts = texts_at(root, path)
            if not texts:
                problems.append(f'{name}: no license text at {path}')
            found += texts
        entries.append((name, license_name, found))
    return entries, problems, sorted(absent)


def notices(root):
    entries, problems, _ = gather(root)
    if problems:
        raise ValueError('\n'.join(problems))
    out = ['HelixScreen third-party notices', '',
           'HelixScreen itself is GPL-3.0-or-later (LICENSE, LICENSE-EXCEPTIONS.md,',
           'COPYRIGHT). The components below keep their own licenses. One list covers',
           'every platform, so a package need not contain all of them.', '']
    for name, license_name, texts in entries:
        out += ['=' * 80, f'{name} - {license_name}', '=' * 80, '']
        for source, text in texts:
            out += [f'--- {source} ---', '', text.rstrip(), '']
    return '\n'.join(out) + '\n'


def missing_from(archive):
    """The license files `archive` lacks. They sit in a licenses/ folder at any depth."""
    with zipfile.ZipFile(archive) as z:
        present = {i.filename for i in z.infolist() if i.file_size > 0}
    return [f for f in PACKAGE_FILES
            if not any(p == f'licenses/{f}' or p.endswith(f'/licenses/{f}') for p in present)]


def cmd_write(args):
    text = notices(ROOT)
    with open(args.out, 'w', encoding='utf-8') as f:
        f.write(text)
    return 0


def cmd_lint(args):
    entries, problems, absent = gather(ROOT, names_only_when_absent=True)
    for problem in problems:
        print(f'error: {problem}')
    if absent:
        print(f"  not checked out, names only: {', '.join(absent)}")
    if not problems:
        print(f'  ok: {len(entries)} components listed')
    return 1 if problems else 0


def cmd_check(args):
    failed = 0
    for archive in args.archive:
        missing = missing_from(archive)
        if missing:
            print(f"::error::{archive} lacks licenses/{', licenses/'.join(missing)}")
            failed = 1
        else:
            print(f'  ok: {archive} carries its license files')
    return failed


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = ap.add_subparsers(dest='cmd', required=True)
    w = sub.add_parser('write')
    w.add_argument('out')
    w.set_defaults(func=cmd_write)
    sub.add_parser('lint').set_defaults(func=cmd_lint)
    c = sub.add_parser('check')
    c.add_argument('archive', nargs='+')
    c.set_defaults(func=cmd_check)
    args = ap.parse_args(argv)
    try:
        return args.func(args)
    except (OSError, ValueError, zipfile.BadZipFile) as e:
        print(f'error: {e}', file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
