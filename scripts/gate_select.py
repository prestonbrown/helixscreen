#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Which land-gate stages, and which C++ test cases, a change can reach.

make land-gate runs only what a change can reach. The full C++ suite and every
bats file run nightly (nightly.yml), on every push to main (build.yml), at a
release (.claude/commands/release.md runs the gate with HELIX_GATE_FULL=1), and
on a release/* or release-prep/* branch, so what a selection leaves out is still run within a
day. The change is everything between the base and the working tree:
committed since the base, staged, unstaged and untracked.

Subcommands:

  plan     one line per gate stage, "<stage> TAB <run|skip|select|full> TAB <why>"
  changed  the changed paths, one per line (what plan and cxx read)
  cxx      after the test build: the Catch2 input file (-f) of the test cases
           the change reaches, for one filter (the fast suite or the [slow] tier)

THE C++ RULE

A test translation unit (a tests/unit/**.cpp) is reached when:

  1. it changed itself;
  2. its dependency file (the build's .d) lists a changed file: a header, or a
     .cpp it includes;
  3. its .d lists a header a changed production .cpp implements: the headers
     in that .cpp's own .d whose stem is the .cpp's stem, or failing that the
     longest stem that prefixes it at a '_' (printer_state_x.cpp implements
     printer_state.h);
  3a. its .d lists the header of an owner of a changed class: a header that
     forward-declares the class (a changed header, or one a changed .cpp
     implements, named by its stem in CamelCase) and whose own implementing
     .cpp includes the class's header. printer_state.h forward-declares
     PrinterPrintState and printer_state.cpp includes printer_print_state.h,
     so a test that includes printer_state.h alone still reaches
     printer_print_state.cpp through PrinterState::print_state();
  4. a changed file is data the tests read at run time (ui_xml/, assets/,
     config/, translations/, tests/fixtures/, anything that is not C++ source),
     and the unit's text, or a tests/ header it includes, names the file (its
     basename as a word, or for ui_xml/ its component name; any
     translations/ file reaches units that say "translations"), or that
     include the header of the production code loading the file: a source
     under src/ naming it (printer_detector.cpp names printer_database.json,
     so a change to the database reaches every unit including
     printer_detector.h). A source naming more than LOADER_FANOUT data files
     is an asset list (the Android extractor), no one file's loader. ui_xml/globals.xml reaches
     every unit that builds UI from XML (one that includes an LVGL test fixture).

The whole suite runs instead (a "valve") when any of these hold, because a
dependency file cannot say what such a change reaches:

  - HELIX_GATE_FULL=1, or the branch is release/* or release-prep/* (the
    release procedure's own branch);
  - more than MAX_CHANGED paths changed;
  - the build system or a submodule changed: Makefile, mk/, lv_conf.h, patches/,
    lib/, .gitmodules, or a build step whose output the test link compiles
    (CXX_FULL names them);
  - the test harness changed: a tests/*.cpp (the Catch2 main and amalgamation,
    the shared fixtures and UI test utilities, linked into every test), or this
    selector;
  - the reached units are more than SELECTED_FRACTION of all of them, where a
    selection saves nothing worth its blind spot. A core header lands here: a
    header half the units include selects them all.

Changes that reach no C++ test: docs/ and any *.md, scripts/ (other than those build
steps), tests/shell/, tests/python/, tests/ui/, moonraker-plugin/, .github/,
android/, firmware/, server/, .claude/, .githooks/.

What the rule cannot see: data a loader names only in pieces (a directory and
a file name joined at run time), and a production .cpp whose behaviour a test
reaches only through another class (bar.cpp calls foo.cpp, the test includes bar.h
alone). Rules 3 and 3a cover the class the .cpp implements and the classes
that own it behind a forward declaration, not its callers, and the selector
does not follow callers: one hop would select most of the suite for any change
to a class many others use. The backstop is CI: build.yml runs the
whole C++ suite on every push to main, so such a break reds main within the
hour, and the nightly runs everything again.
"""

import argparse
import os
import re
import subprocess
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

MAX_CHANGED = 200
# Where the data the app loads at run time lives, and how many data files a
# source may name and still count as one file's loader.
DATA_ROOTS = ('assets', 'config')
LOADER_FANOUT = 4
# A path the gate can hand to make (and the test host's shell) as one word of
# a comma-separated list.
SAFE_PATH = re.compile(r'[A-Za-z0-9_./@+=-]+')
SELECTED_FRACTION = 0.5

# Paths whose change makes the whole C++ suite run. A trailing / is a directory.
CXX_FULL = (
    'Makefile', 'mk/', 'lv_conf.h', 'patches/', 'lib/', '.gitmodules',
    'scripts/gate_select.py',
    # The build steps whose output the test link compiles. A generator whose
    # output is committed (unit art, icon constants, translations) is not one:
    # its output changes in the same commit, or a freshness check fails.
    'scripts/gen-git-hash.sh', 'scripts/gen-contributors.sh',
    'scripts/gpu_lib_return_kinds.py', 'scripts/apply_submodule_patch.sh',
    'scripts/check_patch_markers.py', 'scripts/gen_patch_markers.py',
    'scripts/pick-fast-linker.sh',
)
# The test harness: every tests/*.cpp is linked into every test.
HARNESS_RE = re.compile(r'tests/[^/]+\.(cpp|c)$')

# Paths whose change reaches no C++ test.
CXX_NONE = (
    'docs/', 'scripts/', 'tests/shell/', 'tests/python/', 'tests/ui/',
    'moonraker-plugin/', '.github/', 'android/', 'firmware/', 'server/',
    '.claude/', '.githooks/', 'tools/screensaver-perf/',
)
SOURCE_EXT = ('.cpp', '.c', '.cc', '.h', '.hpp', '.inc', '.mm')
HEADER_EXT = ('.h', '.hpp', '.inc')

# A unit that includes one of these builds UI from the XML components.
XML_FIXTURES = ('tests/lvgl_test_fixture.h', 'tests/lvgl_ui_test_fixture.h')

DOC_FILES = ('LICENSE', 'COPYRIGHT', 'THANKS.md', 'CONTRIBUTING.md')

# --------------------------------------------------------------------------
# Stage triggers. A stage runs when a changed path matches one of its
# patterns (a segment glob over the repo-relative path, see glob_re; a trailing / is a directory).
# --------------------------------------------------------------------------

# The build inputs of the desktop app: what tests/ui drives and no-mocks scans.
APP_INPUTS = (
    'src/', 'include/', 'ui_xml/', 'assets/', 'config/', 'translations/', 'lib/',
    'patches/', 'Makefile', 'mk/', 'lv_conf.h', '.gitmodules', 'tools/',
    'CONTRIBUTORS.txt', 'VERSION.txt', 'requirements.txt',
)

STAGE_TRIGGERS = {
    # tests/ui boots the built app and drives it with ctl.
    'ui': APP_INPUTS + ('tests/ui/', 'scripts/screenshot-recipes.sh'),
    # The plugin suite imports moonraker-plugin/ alone, plus the two repo files
    # its tests read.
    'plugin': ('moonraker-plugin/', 'tests/fixtures/journal/',
               'assets/config/helix_macros.cfg', 'requirements.txt'),
    # check_no_mocks.py compiles the branch's packaged units with mocks off.
    'no-mocks': ('src/', 'include/', 'Makefile', 'mk/', 'lv_conf.h',
                 'scripts/check_no_mocks.py'),
    # The release link drops src/remote/ and the mocks, so any source or build change can break it.
    'packaging-link': ('src/', 'include/', 'Makefile', 'mk/', 'lv_conf.h', 'lib/', 'patches/'),
}

# tests/python reads scripts/ and the repo data the scripts process. A change
# to C++ source alone runs only the files that read C++ source.
PYTHON_ALL = (
    'scripts/', 'tests/python/', 'tests/fixtures/', 'config/', 'ui_xml/', '.github/workflows/',
    'translations/', 'assets/', 'firmware/', 'requirements.txt', 'lib/lvgl',
    'docs/images/doc-screenshots.yml',
)
PYTHON_CXX_READERS = (
    'tests/python/test_cpp_escape_decoding.py',
    'tests/python/test_cpp_translation_coverage.py',
    'tests/python/test_doc_screenshots.py',
    'tests/python/test_toolhead_art.py',
    'tests/python/test_unit_art_kit.py',
)

# Stages each step of the gate has, in the gate's order.
STAGES = ('app-build', 'ci-shards', 'slow', 'bats', 'ui', 'plugin', 'python',
          'theme-tokens', 'xml-schema', 'lint-xml', 'lvgl-event-codes', 'no-mocks',
          'splash-link', 'packaging-link', 'quality')

# helix-splash and helix-watchdog: the makefiles naming their sources, the
# dependency-file directories the app build leaves those sources' .d in, and
# the paths whose change rebuilds them whatever a source includes.
AUX_MAKEFILES = ('mk/splash.mk', 'mk/watchdog.mk', 'mk/display-lib.mk')
AUX_DEP_DIRS = ('build/obj', 'build/display', 'build/x86-fbdev/splash',
                'build/x86-fbdev/watchdog', 'build/x86-fbdev/display')
# Only the submodules whose headers or objects the splash and watchdog link
# (helix-xml is not among them).
AUX_BUILD_INPUTS = ('Makefile', 'mk/', 'lv_conf.h', 'lib/lvgl', 'lib/libhv', 'lib/spdlog',
                    'patches/')
AUX_SOURCE_RE = re.compile(r'(?:src|tools)/[\w/]*\w\.cpp')



def git(root, *args, check=True):
    r = subprocess.run(['git', *args], cwd=root, stdout=subprocess.PIPE,
                       stderr=subprocess.PIPE, text=True, errors='replace')
    if check and r.returncode != 0:
        raise RuntimeError(f"git {' '.join(args)}: {r.stderr.strip()}")
    return r.stdout


_GLOBS = {}


def glob_re(pattern):
    """A pattern as a regex over repo-relative paths: * and ? stay within one
    path segment, as in tests/shell/tooling-triggers.tsv."""
    if pattern not in _GLOBS:
        _GLOBS[pattern] = re.compile(''.join(
            '[^/]*' if ch == '*' else '[^/]' if ch == '?' else re.escape(ch) for ch in pattern))
    return _GLOBS[pattern]


def matches(path, patterns):
    """Does path fall under any pattern (dir/, exact path, or a segment glob)?"""
    for p in patterns:
        if p.endswith('/'):
            if path.startswith(p):
                return True
        elif path == p or glob_re(p).fullmatch(path):
            return True
    return False


def is_doc(path):
    return path.startswith('docs/') or path.endswith('.md') or path in DOC_FILES


# Under docs/ only prose and its pictures are documentation. The manifest,
# generators and data files there are read by tools and tests.
DOCS_PROSE_EXT = ('.md', '.png')


def is_ci_doc(path):
    """A path no build, compile or link step reads: a page under docs/, or a
    document at the repo root. A Markdown file in a source directory
    (translations/GLOSSARY.md, a test fixture's README) stays code here, though
    is_doc counts it: the CI build skip is the stricter rule."""
    if path.startswith('docs/'):
        return path.endswith(DOCS_PROSE_EXT)
    return '/' not in path and is_doc(path)


def ci_docs_only(changed):
    """True when every changed path is is_ci_doc. No paths is not docs-only."""
    return bool(changed) and all(is_ci_doc(c) for c in changed)


def is_test(path):
    """A test or test data: a tests-only change runs the light test gate."""
    return path.startswith('tests/') or path.startswith('moonraker-plugin/tests/')


def changed_paths(root, base):
    """Paths that differ between base and the working tree, untracked included."""
    paths = set(git(root, 'diff', '--name-only', '--no-renames', base, '--').splitlines())
    paths |= set(git(root, 'ls-files', '--others', '--exclude-standard').splitlines())
    return sorted(p for p in paths if p)


def forced_full(root):
    """Why everything runs regardless of the change, or None."""
    if os.environ.get('HELIX_GATE_FULL') == '1':
        return 'HELIX_GATE_FULL=1'
    branch = git(root, 'symbolic-ref', '--quiet', '--short', 'HEAD', check=False).strip()
    if branch.startswith(('release/', 'release-prep/')):
        return f'the branch is {branch}'
    return None



def cxx_path_verdict(changed):
    """('full', why) | ('none', why) | ('select', why) from the paths alone."""
    if len(changed) > MAX_CHANGED:
        return 'full', f'{len(changed)} changed paths, over {MAX_CHANGED}'
    odd = next((c for c in changed if not SAFE_PATH.fullmatch(c)), None)
    if odd:
        return 'full', f'{odd!r} cannot travel in TEST_SELECT_CHANGED'
    for c in changed:
        if matches(c, CXX_FULL):
            return 'full', f'{c} changed (build system or submodule)'
        if HARNESS_RE.fullmatch(c):
            return 'full', f'{c} changed (test harness, linked into every test)'
    relevant = [c for c in changed if not matches(c, CXX_NONE) and not is_doc(c)]
    if not relevant:
        return 'none', 'no changed path reaches a C++ test'
    return 'select', f'{len(relevant)} changed path(s) reach C++ tests'


# --------------------------------------------------------------------------
# Dependency files
# --------------------------------------------------------------------------

def norm(p):
    return os.path.normpath(p)


def parse_depfile(text):
    """(target source, [prerequisites]) from one make .d file."""
    first = text.split('\n\n', 1)[0]
    body = first.replace('\\\n', ' ')
    _, _, rest = body.partition(':')
    deps = [norm(d) for d in rest.split() if d]
    return (deps[0] if deps else None), deps


def load_depfiles(obj_dir):
    """{source path: set(prerequisites)} for every .d under obj_dir."""
    out = {}
    for d in Path(obj_dir).rglob('*.d'):
        try:
            src, deps = parse_depfile(d.read_text(errors='replace'))
        except OSError:
            continue
        if src:
            out[src] = set(deps)
    return out


def implemented_headers(cpp, deps):
    """The headers a .cpp implements, from its own prerequisites."""
    stem = Path(cpp).stem
    headers = [d for d in deps if d.endswith(HEADER_EXT)]
    same = [h for h in headers if Path(h).stem == stem]
    if same:
        return same
    prefix = [h for h in headers if stem.startswith(Path(h).stem + '_')]
    if not prefix:
        return []
    longest = max(len(Path(h).stem) for h in prefix)
    return [h for h in prefix if len(Path(h).stem) == longest]


class DepIndex:
    """The test units' dependency files, and which units list each file."""

    def __init__(self, deps):
        self.tests = {s: d for s, d in deps.items() if s.startswith('tests/unit/')}
        self.deps = deps
        self._texts = {}
        self._stems = None
        self._data = None
        self._prod_rev = None
        self.rev = {}
        for u, d in self.tests.items():
            for f in d:
                self.rev.setdefault(f, []).append(u)

    def includers(self, f):
        return self.rev.get(f, [])

    def texts(self, unit):
        """The unit and the tests/ headers it includes: where it names its data."""
        if unit not in self._texts:
            self._texts[unit] = [unit] + sorted(
                h for h in self.tests[unit] if h.startswith('tests/') and h.endswith(HEADER_EXT))
        return self._texts[unit]

    def loaders(self, root, path):
        """The production sources that load a data file: those naming it (its
        file name, or with its directory when another data file shares the
        name), unless a source names more than LOADER_FANOUT data files, which
        makes it an asset list rather than one file's loader."""
        if self._data is None:
            self._data = {}
            for top in DATA_ROOTS:
                for f in (root / top).rglob('*'):
                    if f.is_file() and not f.name.endswith(SOURCE_EXT):
                        self._data[f.name] = self._data.get(f.name, 0) + 1
            self._sources = sorted(str(f.relative_to(root)) for f in (root / 'src').rglob('*')
                                   if f.suffix in ('.cpp', '.c', '.cc', '.mm'))
        name = Path(path).name
        if name not in self._data:
            return []
        out = []
        for src in self._sources:
            words = text_words(root, src)
            if self._data[name] == 1:
                if name not in words:
                    continue
            elif f'{Path(path).parent.name}/{name}' not in read_text(root, src):
                continue
            if len(words & set(self._data)) > LOADER_FANOUT:
                continue
            out.append(src)
        return out

    def owner_headers(self, root, header):
        """[(owner header, its implementing .cpp)] for the headers that forward-declare
        `header`'s class (its stem in CamelCase) and whose implementing production
        .cpp includes `header`: the classes that hold it behind a pointer."""
        if self._prod_rev is None:
            self._prod_rev = {}
            for src, d in self.deps.items():
                if not src.startswith('tests/') and src.endswith(('.cpp', '.c', '.cc', '.mm')):
                    for f in d:
                        self._prod_rev.setdefault(f, []).append(src)
        cls = ''.join(part[:1].upper() + part[1:] for part in Path(header).stem.split('_'))
        fwd = re.compile(r'(?<![\w:])(?:class|struct)\s+' + re.escape(cls) + r'\s*;')
        out = []
        for src in self._prod_rev.get(header, []):
            for h in implemented_headers(src, self.deps[src]):
                if h != header and fwd.search(read_text(root, h)):
                    out.append((h, src))
        return out

    def headers_by_stem(self, root, cpp):
        """Fallback for a .cpp with no .d (not built here): same-stem headers in the tree."""
        if self._stems is None:
            self._stems = {}
            for top in ('include', 'src', 'tests'):
                for h in (root / top).rglob('*.h'):
                    self._stems.setdefault(h.stem, []).append(str(h.relative_to(root)))
        return self._stems.get(Path(cpp).stem, [])


class CxxSelection:
    def __init__(self, verdict, why, units=(), reasons=None):
        self.verdict = verdict          # full | none | select
        self.why = why
        self.units = sorted(units)
        self.reasons = reasons or {}    # unit -> first reason it was reached


def select_units(root, changed, index):
    """The test units a change reaches, by the module docstring's rule."""
    verdict, why = cxx_path_verdict(changed)
    if verdict != 'select':
        return CxxSelection(verdict, why)
    if not isinstance(index, DepIndex):
        index = DepIndex(index)
    tests, deps, includers = index.tests, index.deps, index.includers
    if not tests:
        return CxxSelection('full', 'no test dependency files to read (tests not built)')
    total = len(tests)
    reasons = {}

    def reach(unit, why):
        reasons.setdefault(unit, why)

    relevant = [c for c in changed if not matches(c, CXX_NONE) and not is_doc(c)]
    needles = set()
    for c in relevant:
        if c.startswith('tests/unit/') and c.endswith(('.cpp', '.cc')):
            if (root / c).exists():
                reach(c, 'changed')
            continue
        if c.endswith(SOURCE_EXT):
            for u in includers(c):
                reach(u, f'includes {c}')
            hdrs = [c] if c.endswith(HEADER_EXT) else []
            if c.endswith(('.cpp', '.c', '.cc', '.mm')):
                own = deps.get(c)
                hdrs = implemented_headers(c, own) if own else index.headers_by_stem(root, c)
                for h in hdrs:
                    for u in includers(h):
                        reach(u, f'includes {h}, which {c} implements')
            for h in hdrs:
                for owner, src in index.owner_headers(root, h):
                    for u in includers(owner):
                        reach(u, f'includes {owner}, whose {src} owns {h}')
            continue
        # Data the tests read at run time.
        if c == 'ui_xml/globals.xml':
            for u, d in tests.items():
                if any(f in d for f in XML_FIXTURES):
                    reach(u, 'builds UI from XML, and ui_xml/globals.xml changed')
            continue
        needles.add(Path(c).name)
        if c.startswith('ui_xml/') and c.endswith('.xml'):
            needles.add(Path(c).stem)
        if c.startswith(('translations/', 'ui_xml/translations/')):
            needles.add('translations')
        # A test that reaches the file only through the code loading it:
        # the loader's header stands for the file.
        for loader in index.loaders(root, c):
            own = deps.get(loader)
            for h in implemented_headers(loader, own) if own else index.headers_by_stem(root, loader):
                for u in includers(h):
                    reach(u, f'includes {h}, whose {loader} loads {c}')

    if needles:
        for u in tests:
            for t in index.texts(u):
                hit = needles & text_words(root, t)
                if hit:
                    reach(u, f'names {min(hit)}' + (f' (in {t})' if t != u else ''))
                    break

    if not reasons:
        return CxxSelection('none', f'{len(relevant)} changed path(s), none reached by a test unit')
    if len(reasons) > SELECTED_FRACTION * total:
        return CxxSelection('full', f'{len(reasons)} of {total} test units reached, '
                                    f'over {int(SELECTED_FRACTION * 100)}%')
    return CxxSelection('select', f'{len(reasons)} of {total} test units reached',
                        reasons.keys(), reasons)


_TEXTS = {}


def read_text(root, rel):
    if rel not in _TEXTS:
        try:
            _TEXTS[rel] = (root / rel).read_text(errors='replace')
        except OSError:
            _TEXTS[rel] = ''
    return _TEXTS[rel]


_WORDS = {}
WORD_RE = re.compile(r'[A-Za-z0-9_.-]+')


def text_words(root, rel):
    """The words of a file: runs of name characters, so a path's every segment
    and a file name with its extension are each one word, as is each dotted
    part (a sentence's closing period is not part of the word before it)."""
    if rel not in _WORDS:
        try:
            runs = WORD_RE.findall((root / rel).read_text(errors='replace'))
        except OSError:
            runs = []
        words = set()
        for r in runs:
            r = r.strip('.-')
            words.add(r)
            words.update(r.split('.'))
        _WORDS[rel] = words
    return _WORDS[rel]


# --------------------------------------------------------------------------
# Test cases
# --------------------------------------------------------------------------

def list_cases(test_bin, spec):
    """[(name, source file)] for the cases matching a Catch2 test spec."""
    r = subprocess.run([test_bin, *spec.split(), '--list-tests', '--reporter', 'xml'],
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                       errors='replace')
    if r.returncode not in (0, 2):  # 2: no test matched the spec
        raise RuntimeError(f'{test_bin} --list-tests: exit {r.returncode}: {r.stderr.strip()[:200]}')
    out = []
    root = ET.fromstring(r.stdout) if r.stdout.strip() else None
    if root is None:
        return out
    for tc in root.iter('TestCase'):
        out.append((tc.findtext('Name') or '', norm(tc.findtext('SourceInfo/File') or '')))
    return out


def catch2_quote(name):
    """One --input-file line naming exactly this case."""
    return '"' + re.sub(r'([\\,\[\]"])', r'\\\1', name) + '"'


# --------------------------------------------------------------------------
# tests/ui: which pytest files a change reaches
# --------------------------------------------------------------------------
#
# Every tests/ui file boots the built app and drives it through ctl. When the
# ui step runs at all (an app input changed), these run:
#
#   - UI_SMOKE, always: a boot, every XML expression compiling, navigation
#     between the main panels, reading text and state. A few seconds, and what
#     any change to the app can break.
#   - a file that changed, or one of whose UI_TRIGGERS paths changed: the
#     components, sources and data behind the screens it drives (a changed
#     header counts as the same-stem sources it declares);
#   - a file that names a changed ui_xml/ component (its file stem as a word).
#
# Every file runs (a valve) for UI_FULL: the shared harness, ui_xml/globals.xml,
# the UI framework at the top of src/ui/ (and its headers) and the theme, the app's startup,
# navigation and ctl server, the mock printer every file drives (any source or
# header named for a mock: moonraker_client_mock*, ams_backend_mock), fonts, and the
# build. So does a change to a building block, an XML component or widget more
# than UI_BLOCK_USERS other components use (icon, header_bar, ui_button), and a
# selection of more than UI_SELECTED_FRACTION of the files.

UI_EXCLUDED = ('tests/ui/test_screens.py',)  # the goldens: never in CI's slice
UI_SMOKE = (
    'tests/ui/test_navigation.py',
    'tests/ui/test_xml_expressions_boot.py',
    'tests/ui/test_detection_sources_boot.py',
    'tests/ui/test_text.py',
    'tests/ui/test_state.py',
)
UI_FULL = (
    'ui_xml/globals.xml', 'tests/ui/conftest.py', 'tests/ui/helix/',
    'src/ui/*.cpp', 'src/ui/theme/', 'src/ui/components/',
    'src/main.cpp', 'src/xml_registration.cpp', 'src/application/application*',
    'src/application/panel_factory.cpp', 'src/application/subject_initializer.cpp',
    'src/application/display_manager*.cpp', 'src/application/main_loop_handler.cpp',
    'src/application/asset_manager.cpp', 'src/application/session_wiring.cpp',
    'include/application*.h', 'include/panel_factory.h', 'include/subject_initializer.h',
    'include/display_manager.h', 'src/remote/', 'include/remote_control_server.h',
    'src/mock/', 'src/*mock*', 'src/*/*mock*', 'include/*mock*',
    'assets/fonts/', 'config/themes/',
    'Makefile', 'mk/', 'lib/', 'patches/', 'lv_conf.h', '.gitmodules', 'requirements.txt',
)
# The screens each file drives beyond the smoke set: their components, the
# sources that build them and the data they show. The harness files (reset,
# wait_idle, freeze, screenshot, diagnostics, goldens) drive the ctl server and
# tests/ui/helix/, which UI_FULL already names.
UI_TRIGGERS = {
    'tests/ui/test_active_spool_geometry.py': (
        'ui_xml/panel_widget_active_spool.xml', 'ui_xml/ams_loaded_card.xml',
        'src/ui/panel_widgets/active_spool_widget.*', 'src/ui/home/', 'src/printer/spoolman*',
        'include/spoolman*', 'ui_xml/home_panel.xml'),
    'tests/ui/test_callouts_recipe.py': (
        'scripts/screenshot-recipes.sh', 'ui_xml/home_panel.xml', 'src/ui/home/',
        'src/ui/panel_widgets/'),
    'tests/ui/test_filament_grade_warning.py': (
        'ui_xml/print_select*', 'src/ui/print/ui_panel_print_select*', 'src/ui/print/print_select*',
        'src/printer/print_start_checks.cpp', 'src/printer/filament_variants.cpp',
        'include/print_start_checks.h', 'include/filament_variants.h',
        'src/printer/ams_backend.cpp', 'assets/test_gcodes/'),
    'tests/ui/test_history_navigation.py': (
        'ui_xml/history_*', 'src/ui/print/ui_panel_history*', 'src/ui/print/ui_history*',
        'include/*history*', 'src/ui/settings/ui_panel_advanced*', 'ui_xml/advanced_panel.xml'),
    'tests/ui/test_modal_geometry.py': (
        'ui_xml/ams_*', 'ui_xml/klipper_recovery_dialog.xml', 'ui_xml/recovery_fault_modal.xml',
        'ui_xml/fault_path*', 'src/ui/filament/', 'src/ui/modals/', 'src/ui/ui_emergency_stop.cpp',
        'include/ams_*'),
    'tests/ui/test_motion_small_screen_geometry.py': (
        'ui_xml/motion_*', 'src/ui/controls/', 'ui_xml/controls_panel.xml'),
    'tests/ui/test_reset.py': ('ui_xml/runout_guidance_modal.xml',),
    'tests/ui/test_screenshot.py': ('src/diagnostics/screenshot*', 'include/screenshot*'),
}
UI_SELECTED_FRACTION = 0.75
UI_BLOCK_USERS = 8

_COMPONENT_TAG = re.compile(r'<([A-Za-z_][A-Za-z0-9_]*)')
_WIDGET_REG = re.compile(r'lv_xml_register_widget\(\s*"([A-Za-z0-9_]+)"')


def ui_blocks(root):
    """The building blocks: components and XML widgets more than UI_BLOCK_USERS
    other components use, and the sources that register such a widget."""
    stems, uses = set(), {}
    for f in sorted((root / 'ui_xml').rglob('*.xml')):
        if 'translations' in f.parts:
            continue
        stems.add(f.stem)
        uses.setdefault(f.stem, set()).update(_COMPONENT_TAG.findall(f.read_text(errors='replace')))
    registers = {}
    for f in sorted((root / 'src').rglob('*.cpp')):
        tags = set(_WIDGET_REG.findall(f.read_text(errors='replace')))
        if tags:
            registers[str(f.relative_to(root))] = tags
    nodes = stems.union(*registers.values()) if registers else stems
    users = {}
    for comp, tags in uses.items():
        for t in (tags & nodes) - {comp}:
            users[t] = users.get(t, 0) + 1
    blocks = {n for n, k in users.items() if k > UI_BLOCK_USERS}
    block_sources = {src for src, tags in registers.items() if tags & blocks}
    return blocks, block_sources


def ui_files(root):
    return sorted(str(f.relative_to(root)) for f in (root / 'tests/ui').glob('test_*.py')
                  if str(f.relative_to(root)) not in UI_EXCLUDED)


def select_ui(root, changed):
    """(verdict, why, files, reasons) for the ui step: skip, select or full."""
    code = [c for c in changed if not is_doc(c)]
    hit = next((c for c in code if matches(c, STAGE_TRIGGERS['ui'])), None)
    if not hit:
        return 'skip', 'nothing it reads changed', [], {}
    if len(changed) > MAX_CHANGED:
        return 'full', f'{len(changed)} changed paths, over {MAX_CHANGED}', [], {}
    broad = next((c for c in code if matches(c, UI_FULL)), None)
    # The header of a framework source at the top of src/ui/ is framework too.
    broad = broad or next((c for c in code if c.startswith('include/') and c.endswith('.h')
                           and (root / 'src/ui' / (Path(c).stem + '.cpp')).exists()), None)
    if broad:
        return 'full', f'{broad} changed (every file boots or drives it)', [], {}
    blocks, block_sources = ui_blocks(root)
    for c in code:
        if (c.startswith('ui_xml/') and Path(c).stem in blocks) or c in block_sources:
            return 'full', f'{c} changed (a building block most screens use)', [], {}
    files = ui_files(root)
    reasons = {f: 'smoke: runs on every app change' for f in UI_SMOKE if f in files}
    components = {Path(c).stem for c in code if c.startswith('ui_xml/') and c.endswith('.xml')}
    # A header stands for the sources it declares: include/ui_panel_motion.h
    # reaches what src/ui/controls/ui_panel_motion.cpp's trigger reaches.
    as_sources = list(code)
    headers = [c for c in code if c.startswith('include/') and c.endswith(HEADER_EXT)]
    if headers:
        stems = {Path(h).stem for h in headers}
        as_sources += [str(f.relative_to(root)) for f in (root / 'src').rglob('*.cpp') if f.stem in stems]
    for f in files:
        if f in reasons:
            continue
        if f in changed:
            reasons[f] = 'changed'
            continue
        trig = next((c for c in as_sources if matches(c, UI_TRIGGERS.get(f, ()))), None)
        if trig:
            reasons[f] = f'{trig} changed'
            continue
        named = sorted(text_words(root, f) & components)
        if named:
            reasons[f] = f'names {named[0]}'
    chosen = sorted(reasons)
    if len(chosen) > UI_SELECTED_FRACTION * len(files):
        return 'full', f'{len(chosen)} of {len(files)} files reached', [], {}
    return 'select', f'{len(chosen)} of {len(files)} files: smoke and what the change reaches', chosen, reasons

def aux_sources(root):
    """Every source helix-splash and helix-watchdog compile or link whole,
    read from the makefiles that name them."""
    found = set()
    for mk in AUX_MAKEFILES:
        text = read_text(root, mk) or ''
        for line in text.splitlines():
            if not line.lstrip().startswith('#'):
                found.update(AUX_SOURCE_RE.findall(line))
    return sorted(found)


def _mtime(path):
    try:
        return path.stat().st_mtime
    except OSError:
        return 0


def splash_link_verdict(root, changed):
    """(run, why) | (skip, why): does the change reach a source the splash or
    watchdog builds? Their compile flags lack the include path that makes
    "lvgl/lvgl.h" resolve, so a header that gains that include breaks them
    while every app object still compiles. A source's
    reach is the union of its dependency files under the app build and the
    x86-fbdev build this stage leaves behind; helix_splash.cpp and
    helix_watchdog.cpp only get one once that stage has run in the tree, and a
    source with no usable .d (missing, or older than a prerequisite or one of
    the makefiles) falls back to any changed C++ path under src/, include/ or
    tools/."""
    code = [c for c in changed if not is_doc(c)]
    hit = next((c for c in code if matches(c, AUX_BUILD_INPUTS)), None)
    if hit:
        return 'run', f'{hit} changed (build system or submodule)'
    deps = {}
    mk_time = max((_mtime(root / mk) for mk in AUX_MAKEFILES), default=0)
    for d in AUX_DEP_DIRS:
        for dep in Path(root / d).rglob('*.d'):
            try:
                src, found = parse_depfile(dep.read_text(errors='replace'))
                born = dep.stat().st_mtime
            except OSError:
                continue
            # make's own staleness rule: a .d older than a prerequisite, or than
            # a makefile naming the sources, describes a build that has moved on.
            if src and born >= mk_time and all(born >= _mtime(root / f) for f in found):
                deps.setdefault(src, set()).update(found)
    reach = {}
    unbuilt = []
    for src in aux_sources(root):
        if src in deps:
            for f in deps[src] | {src}:
                reach.setdefault(f, src)
        else:
            unbuilt.append(src)
    for c in code:
        if c in reach:
            return 'run', f'{c} reaches {reach[c]}, which helix-splash or helix-watchdog builds'
    if unbuilt:
        c = next((c for c in code if c.endswith(SOURCE_EXT)
                  and c.startswith(('src/', 'include/', 'tools/'))), None)
        if c:
            return 'run', f'{c} changed and {unbuilt[0]} has no dependency file to rule it out'
    return 'skip', 'no changed path reaches a splash or watchdog source'


# --------------------------------------------------------------------------
# Stage plan
# --------------------------------------------------------------------------

def plan(root, changed):
    """(mode, [(stage, verdict, why, arg)]) for the gate.

    verdict: run, skip, select (a narrower run: arg says what) or full. mode:
    full, docs (every path is documentation), tests (every path is a test or
    documentation) or selected."""
    full = forced_full(root)
    if not full and not changed:
        full = 'no change to select from'
    if full:
        return 'full', [(s, 'full' if s in ('ci-shards', 'slow', 'bats') else 'run', full, '')
                        for s in STAGES]
    if all(is_doc(c) for c in changed):
        mode = 'docs'
    elif all(is_test(c) or is_doc(c) for c in changed):
        mode = 'tests'
    else:
        mode = 'selected'
    rows = []
    # Documentation reaches no test step, wherever it lives (scripts/CLAUDE.md).
    code = [c for c in changed if not is_doc(c)]
    cxx, cxx_why = cxx_path_verdict(changed)
    cxx_verdict = {'full': 'full', 'none': 'skip', 'select': 'select'}[cxx]
    for s in STAGES:
        if s == 'app-build':
            if mode == 'docs':
                rows.append((s, 'skip', 'docs-only change: nothing is built', ''))
            else:
                rows.append((s, 'run', 'bats, ui and quality test the binaries it links', ''))
        elif s in ('ci-shards', 'slow'):
            rows.append((s, cxx_verdict, cxx_why, ''))
        elif s == 'bats':
            rows.append((s, 'select', 'tooling files whose paths changed, product files the change reaches', ''))
        elif s == 'python':
            # PYTHON_ALL names a data file under docs/ (the screenshot manifest),
            # so it matches every changed path but a Markdown page.
            hit = next((c for c in changed if matches(c, PYTHON_ALL) and not c.endswith('.md')), None)
            if hit:
                rows.append((s, 'run', f'{hit} changed', ''))
            elif any(c.startswith(('src/', 'include/')) for c in code):
                rows.append((s, 'select', 'C++ source changed: only the files that read it',
                             ' '.join(PYTHON_CXX_READERS)))
            else:
                rows.append((s, 'skip', 'nothing it reads changed', ''))
        elif s == 'splash-link':
            v, why = splash_link_verdict(root, changed)
            rows.append((s, v, why, ''))
        elif s == 'ui':
            v, why, files, _ = select_ui(root, changed)
            rows.append((s, v, why, ' '.join(files)))
        elif s in STAGE_TRIGGERS:
            hit = next((c for c in code if matches(c, STAGE_TRIGGERS[s])), None)
            if hit:
                rows.append((s, 'run', f'{hit} changed', ''))
            else:
                rows.append((s, 'skip', 'nothing it reads changed', ''))
        elif s == 'quality':
            if mode == 'docs':
                rows.append((s, 'select', 'docs-only change: the gates whose triggers match it', 'triggered'))
            else:
                rows.append((s, 'run', 'every change', ''))
        elif mode == 'docs':
            rows.append((s, 'skip', 'docs-only change', ''))
        else:
            # The freshness checks take a second or two each.
            rows.append((s, 'run', 'every change: a second or two', ''))
    return mode, rows


# --------------------------------------------------------------------------
# CLI
# --------------------------------------------------------------------------

def read_changed(root, args):
    if args.changed_from:
        text = Path(args.changed_from).read_text()
        return sorted({l.strip() for l in text.splitlines() if l.strip()})
    if args.changed is not None:
        return sorted({p for p in args.changed.split(',') if p})
    return changed_paths(root, args.base or 'HEAD')


def cmd_cxx(root, args, changed):
    full = forced_full(root)
    if full:
        sel = CxxSelection('full', full)
    else:
        sel = select_units(root, changed, load_depfiles(args.obj_dir))
    out = Path(args.out)
    out.parent.mkdir(parents=True, exist_ok=True)
    if sel.verdict != 'select':
        out.write_text('')
        print(f'{sel.verdict.upper()} {sel.why}')
        return 0
    units = set(sel.units)
    cases = [(n, f) for n, f in list_cases(args.bin, args.filter) if f in units]
    if not cases:
        out.write_text('')
        print(f'NONE {sel.why}, but none has a case matching {args.filter}')
        return 0
    out.write_text(''.join(catch2_quote(n) + '\n' for n, _ in cases))
    files = sorted({f for _, f in cases})
    print(f'SELECT {len(cases)} case(s) in {len(files)} file(s): {sel.why}')
    for f in files:
        print(f'  {f}: {sel.reasons.get(f, "")}')
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('command', choices=('plan', 'changed', 'cxx', 'docs-only'))
    ap.add_argument('--root', default='.')
    ap.add_argument('--base', help='diff the working tree against this commit')
    ap.add_argument('--changed', help='comma-separated changed paths instead of a git diff')
    ap.add_argument('--changed-from', help='a file of changed paths, one per line')
    ap.add_argument('--obj-dir', default='build/obj')
    ap.add_argument('--bin', default='build/bin/helix-tests')
    ap.add_argument('--filter', default='~[.] ~[slow]', help='Catch2 test spec the cases must match')
    ap.add_argument('--out', default='build/test-select/cases.txt')
    args = ap.parse_args(argv)
    root = Path(args.root).resolve()
    try:
        changed = read_changed(root, args)
        if args.command == 'changed':
            print('\n'.join(changed))
            return 0
        if args.command == 'docs-only':
            print('true' if ci_docs_only(changed) else 'false')
            return 0
        if args.command == 'cxx':
            return cmd_cxx(root, args, changed)
        mode, rows = plan(root, changed)
        print(f'# mode\t{mode}\t{len(changed)} changed path(s)\t')
        for s, v, why, arg in rows:
            print(f'{s}\t{v}\t{why}\t{arg}')
        return 0
    except (RuntimeError, OSError, ET.ParseError) as e:
        print(f'gate_select: {e}', file=sys.stderr)
        return 2


if __name__ == '__main__':
    sys.exit(main())
