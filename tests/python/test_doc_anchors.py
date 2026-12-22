# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for scripts/doc_anchors.py.

Covers the citation grammar, the region resolver's refuse-to-guess contract,
the per-language definition scanners, the check, render and docs-citing modes.
"""

import os
import subprocess
import sys
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parents[2]
SCRIPT = REPO_ROOT / "scripts" / "doc_anchors.py"
sys.path.insert(0, str(REPO_ROOT / "scripts"))

from doc_anchors import (  # noqa: E402
    CITE_RE,
    Ambiguous,
    NotFound,
    Region,
    Segment,
    _CPP_FUNC_JOIN_LIMIT,
    check,
    definitions,
    docs_citing,
    format_citation,
    main,
    parse_citation,
    render,
    resolve,
    resolve_segments,
)


def _write(root, files):
    for rel, body in files.items():
        p = root / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(body, encoding="utf-8")


# --- the citation grammar ----------------------------------------------------

_HEADING = "Fix 2 — Persist last-known slot (RC2 + floor)"


@pytest.mark.parametrize("text, path, segments", [
    ("src/printer/printer_state.cpp", "src/printer/printer_state.cpp", []),
    ("a.cpp#update_from_status", "a.cpp", [("update_from_status", False)]),
    ("a.h#PanelRequest/overlay_root", "a.h", [("PanelRequest", False), ("overlay_root", False)]),
    ('a.cpp#instance/"shutdown_requested"', "a.cpp",
     [("instance", False), ("shutdown_requested", True)]),
    ('mk/cross.mk#PLATFORM_TARGET/"lib/lvgl"', "mk/cross.mk",
     [("PLATFORM_TARGET", False), ("lib/lvgl", True)]),
    (r'src/a.cpp#f/"says \"hi\""', "src/a.cpp", [("f", False), ('says "hi"', True)]),
    ("a.cpp#helix::ui/attach", "a.cpp", [("helix::ui", False), ("attach", False)]),
    ("src/a.cpp#Klass/~Klass", "src/a.cpp", [("Klass", False), ("~Klass", False)]),
    (f'd.md#"{_HEADING}"', "d.md", [(_HEADING, True)]),
])
def test_a_citation_parses_and_formats_back(text, path, segments):
    c = parse_citation(text)
    assert c.path == path
    assert c.segments == tuple(Segment(*s) for s in segments)
    assert format_citation(c) == text


@pytest.mark.parametrize("text", ["a.cpp#", 'a.cpp#f/"never closed', "a.md#Console sink"])
def test_a_broken_citation_is_an_error(text):
    with pytest.raises(ValueError):
        parse_citation(text)


@pytest.mark.parametrize("text, found", [
    ("see `Makefile#TEST_UNIT_DIR`", "Makefile#TEST_UNIT_DIR"),
    ("see `mk/sub/GNUmakefile#all`", "mk/sub/GNUmakefile#all"),
    ("see `mk/tests.mk#test-build`", "mk/tests.mk#test-build"),
    ("run `make` then read `build/output`", None),  # prose, not a filename
])
def test_cite_re_needs_a_filename_shape(text, found):
    m = CITE_RE.search(text)
    assert (m and m.group(1)) == found


# --- resolving a citation inside one file ------------------------------------

_SOURCES = {
    "cpp": """\
namespace helix {
class PanelRequest {
  public:
    lv_obj_t* overlay_root;
    void reset();
    [[nodiscard]] AmsBackend* get_backend() const;
    [[nodiscard]] [[maybe_unused]] int count() const noexcept;
    [[noreturn]] void die();
    int size() const noexcept override;
    auto span() const -> std::string_view;
};
void PanelRequest::reset() {
    overlay_root = nullptr;
}
void instance() {
    bool shutdown_requested = false;
    if (shutdown_requested) {
        return;
    }
}
Klass::Klass() {
}
Klass::~Klass() {
}
Other::~Other() {
}
#define HELIX_MAX 4
}
""",
    "twice": "void f() {\n}\nvoid f() {\n}\n",
    "overloads": """\
std::unique_ptr<AmsBackend> AmsBackend::create(AmsType detected_type) {
}

std::unique_ptr<AmsBackend> AmsBackend::create(AmsType detected_type, IMoonrakerAPI* api,
                                               IMoonrakerClient* client) {
}
""",
    "xml": """\
<view>
  <lv_obj name="outer">
    <lv_label name="inner"/>
    <lv_obj name="paired">
    </lv_obj>
  </lv_obj>
  <lv_label name="inner"/>
</view>
""",
    "mk": "TIER_FONT_SRCS := $(FONTS_ALL)\ndocs-pinned: check-doc-anchors\n\techo hi\n",
    "py": "class A:\n    def run(self):\n        pass\n\ndef run():\n    pass\n",
    "sh": "qc_doc_refs() {\n  echo hi\n}\n",
    "bats": '@test "temp files use unit helpers" {\n  true\n}\n',
    "md": "# Top\n\n## Console sink\n\n## sound\n\n## Foo Bar\n\n## foo-bar\n",
    "json": '{\n  "printers": {\n    "ad5m": 1\n  }\n}\n',
    "inc": "void f() {\n}\n",
}

# Expected: the line a citation lands on, a list of candidate lines when it is
# ambiguous, None when nothing matches, or a whole (start, end) region.
_RESOLUTIONS = [
    ("cpp", "instance", "void instance() {"),
    ("cpp", "PanelRequest/overlay_root", "lv_obj_t* overlay_root;"),
    ("cpp", "PanelRequest/reset", "void reset();"),
    ("cpp", "helix/instance", "void instance() {"),
    ("cpp", 'instance/"shutdown_requested = false"', "bool shutdown_requested = false;"),
    ("cpp", 'instance/"shutdown_requested"', [15, 16]),
    ("cpp", "HELIX_MAX", "#define HELIX_MAX 4"),
    ("cpp", "get_backend", "[[nodiscard]] AmsBackend* get_backend() const;"),
    ("cpp", "count", "[[nodiscard]] [[maybe_unused]] int count() const noexcept;"),
    ("cpp", "die", "[[noreturn]] void die();"),
    ("cpp", "size", "int size() const noexcept override;"),
    ("cpp", "span", "auto span() const -> std::string_view;"),
    ("cpp", "Klass", "Klass::Klass() {"),
    ("cpp", "~Klass", "Klass::~Klass() {"),
    ("cpp", "Other", None),  # only a destructor: the class name must not answer
    ("cpp", "no_such_thing", None),
    ("cpp", "", (0, 29)),
    ("twice", "f", [0, 2]),
    ("overloads", "create", [0, 3]),
    ("xml", "outer/inner", (2, 3)),
    ("xml", "outer/paired", (3, 5)),
    ("xml", "outer", (1, 6)),
    ("mk", "TIER_FONT_SRCS", "TIER_FONT_SRCS := $(FONTS_ALL)"),
    ("mk", "docs-pinned", "docs-pinned: check-doc-anchors"),
    ("py", "A/run", "def run(self):"),
    ("sh", "qc_doc_refs", "qc_doc_refs() {"),
    ("bats", '"temp files use unit helpers"', '@test "temp files use unit helpers" {'),
    ("md", '"Console sink"', "## Console sink"),
    ("md", "console-sink", "## Console sink"),
    ("md", "sound", "## sound"),  # the text equals its own slug
    ("md", "foo-bar", [6, 8]),
    ("md", '"Foo Bar"', "## Foo Bar"),
    ("json", "printers", '"printers": {'),
    ("inc", "f", "void f() {"),  # unknown extension: the C++ scanner
]


@pytest.mark.parametrize("source, cite, expected", _RESOLUTIONS,
                         ids=[f"{s}#{c}" for s, c, _ in _RESOLUTIONS])
def test_a_citation_resolves_or_refuses(source, cite, expected):
    lines = _SOURCES[source].split("\n")
    ext = "." + {"twice": "cpp", "overloads": "cpp"}.get(source, source)
    segments = parse_citation(f"a{ext}#{cite}").segments if cite else ()
    try:
        region = resolve_segments(lines, segments, ext)
    except NotFound:
        assert expected is None
    except Ambiguous as e:
        assert sorted(r.start for r in e.candidates) == expected
    else:
        if isinstance(expected, tuple):
            assert (region.start, region.end) == expected
        else:
            assert lines[region.start].strip() == expected


# --- which C++ lines define a name -------------------------------------------


def _defined(lines):
    return definitions(lines, Region(0, len(lines)), ".cpp")


def _signature_spanning(gap):
    return ["void f(", *["    int a,"] * gap, "    int z) {", "}"]


_DEFINES = [
    (["void PanelRequest::reset() {", "}"], "reset"),
    (["void f() {", "}"], "f"),
    (["static int g(int a) const {", "}"], "g"),
    (["auto f() -> int {", "}"], "f"),
    (["UsbManager::UsbManager(bool force_mock) : force_mock_(force_mock) {", "}"], "UsbManager"),
    (["WiFiManager::WiFiManager() : timer_(nullptr), pending_(false) {", "}"], "WiFiManager"),
    (["Foo::Foo() : a_(1) {", "}"], "Foo"),
    (["Foo::Foo() noexcept : a_(1) {", "}"], "Foo"),
    (["Foo::Foo() : base::Thing(1) {", "}"], "Foo"),
    (["using Callback = std::function<void(bool)>;"], "Callback"),
    (["typedef int MyInt;"], "MyInt"),
    (["lv_obj_t* overlay_root;"], "overlay_root"),
    (["void f(int a, int b)", "{", "}"], "f"),
    (["WiFiManager::WiFiManager(bool force_mock)", "    : force_mock_(force_mock), pending_(false) {", "}"],
     "WiFiManager"),
    (["void PrinterState::update_from_status(const json& state, double eventtime,",
      "                                      bool from_cached_snapshot) {", "}"],
     "update_from_status"),
    (_signature_spanning(_CPP_FUNC_JOIN_LIMIT - 2), "f"),
]


@pytest.mark.parametrize("lines, name", _DEFINES)
def test_a_line_that_defines_a_name(lines, name):
    assert [n for n, _ in _defined(lines)] == [name]
    if len(lines) <= 2:  # a signature below, in joining range, keeps both names
        more = [lines[0], "}", "", "void real_one() {", "}"]
        assert [n for n, _ in _defined(more)] == [name, "real_one"]


_NOT_DEFINITIONS = [
    ['helix::MemoryMonitor::instance().set_hang_callback([](uint32_t stalled_ms) {'],
    ["lv_obj_add_event_cb(btn, [](lv_event_t* e) {"],
    ["std::sort(v.begin(), v.end(), [](int a, int b) {"],
    ["foo(bar) baz() {"],
    ["case foo(): {"],
    ["case kMax: {"],
    ["default: bar();"],
    ["return foo(bar);"],
    ["co_return foo(bar);"],
    ["counter_ = 0;"],
    ["counter_ = compute();"],
    ['spdlog::info("temp: {}", t);'],
    ["friend class ApplicationTestAccess;"],
    ["friend struct ApplicationTestAccess;"],
    ["lv_obj_add_event_cb(btn,", "    [](lv_event_t* e) {", "    }, LV_EVENT_CLICKED, nullptr);"],
    ["helix::MemoryMonitor::instance().set_hang_callback(", "    [](uint32_t ms) {", "    });"],
    ["std::sort(v.begin(), v.end(),", "          [](int a, int b) {", "          });"],
    # Parens that never balance inside the join limit end the candidate.
    _signature_spanning(_CPP_FUNC_JOIN_LIMIT + 5),
]


@pytest.mark.parametrize("lines", _NOT_DEFINITIONS)
def test_a_line_that_defines_nothing(lines):
    assert _defined(lines) == []
    if len(lines) == 1:  # and does not borrow the name of the signature below
        assert [n for n, _ in _defined([*lines, "", "void real_one() {", "}"])] == ["real_one"]


@pytest.mark.parametrize("lines, expected", [
    (["void f(int a,", "       int b) {", "    return;", "}"], [("f", 0, 4)]),
    (["void foo() {", "}", "", "void bar() {", "}"], [("foo", 0, 2), ("bar", 3, 5)]),
    (["// Refreshes the cached snapshot.", "void bar() {", "}"], [("bar", 1, 3)]),
    (["void g() {", '    return "opening only {";', "}"], [("g", 0, 3)]),
])
def test_a_definition_owns_exactly_its_own_lines(lines, expected):
    assert _defined(lines) == [(n, Region(a, b)) for n, a, b in expected]


# --- resolving a path --------------------------------------------------------

_ONE_F = "// header\nvoid f() {\n}\n"


@pytest.mark.parametrize("files, cite, relative_to, expected", [
    ({"a.cpp": _ONE_F}, "a.cpp#f", None, 2),
    ({"a.cpp": _ONE_F}, "a.cpp", None, 1),
    ({}, "nope.cpp#f", None, FileNotFoundError),
    # The repo root wins over a same-named file beside the doc.
    ({"a.cpp": _ONE_F, "docs/a.cpp": "void f() {\n}\n"}, "a.cpp#f", "docs", 2),
    ({"docs/s.cpp": _ONE_F}, "s.cpp#f", None, FileNotFoundError),
    ({"Makefile": "DIR := x\nall:\n\techo hi\n"}, "Makefile#all", None, 2),
])
def test_resolve_finds_the_file_and_line(tmp_path, files, cite, relative_to, expected):
    _write(tmp_path, files)
    beside = relative_to and tmp_path / relative_to
    if isinstance(expected, int):
        assert resolve(cite, repo_root=tmp_path, relative_to=beside) == expected
    else:
        with pytest.raises(expected):
            resolve(cite, repo_root=tmp_path, relative_to=beside)


@pytest.mark.parametrize("doc", ["docs/d.md", "docs/devel/d.md"])
def test_check_resolves_beside_the_citing_doc_or_its_parent(tmp_path, doc):
    _write(tmp_path, {"docs/sibling.cpp": _ONE_F, doc: "see `sibling.cpp#f`\n"})
    assert check([tmp_path / doc], repo_root=tmp_path) == []


@pytest.mark.parametrize("cite, rc, said", [
    ("a.cpp#f", 0, "a.cpp:2"),
    ("twice.cpp#f", 1, "matches lines"),
    ("nope.cpp", 1, "nope.cpp"),
    ("a.cpp#!!bad", 1, "malformed citation"),
])
def test_the_resolve_command(tmp_path, monkeypatch, capsys, cite, rc, said):
    _write(tmp_path, {"a.cpp": _ONE_F, "twice.cpp": "void f() {\n}\nvoid f() {\n}\n"})
    monkeypatch.chdir(tmp_path)
    assert main(["--resolve", cite]) == rc
    out = "".join(capsys.readouterr())
    assert out.count(said) == 1, out


# --- check -------------------------------------------------------------------

_BAD_DOC = """\
fine: `a.cpp#f` and `src/foo.cpp:691`
missing: `a.cpp#nope`
two of them: `twice.cpp#f`
bad grammar: `a.cpp#1bad`
joined at `:691`
```
~~~
`a.cpp#in_a_fence` and `:12`
````
after the fence: `a.cpp#gone`
```
never closed
"""


def test_check_reports_each_broken_citation_and_only_those(tmp_path, monkeypatch):
    _write(tmp_path, {
        "a.cpp": _ONE_F,
        "twice.cpp": "void f() {\n}\nvoid f() {\n}\n",
        "d.md": _BAD_DOC,
        "unreadable.md": "x\n",
        "clean.md": "see `a.cpp#f`\n",
        # Docs deleted when their work ships may carry a bare line number.
        "docs/devel/plans/p.md": "at `:691`\n",
        "docs/superpowers/specs/s.md": "at `:691`\n",
        "docs/devel/plans-and-notes.md": "at `:691`\n",
    })
    monkeypatch.chdir(tmp_path)
    findings = check(["d.md"])
    expected = ["nope", "matches lines", "malformed", "bare `:691`", "gone", "fence"]
    assert len(findings) == len(expected), findings
    for part in expected:
        assert sum(part in f.lower() for f in findings) == 1, (part, findings)
    assert any("d.md:5:" in f for f in findings)
    assert check(["docs/devel/plans/p.md", "docs/superpowers/specs/s.md"]) == []
    assert len(check(["docs/devel/plans-and-notes.md"])) == 1

    assert main(["--check", "clean.md", "--strict"]) == 0
    assert main(["--check", "d.md", "--strict"]) == 1
    # Without --strict it reports and exits 0, whatever it is handed.
    (tmp_path / "unreadable.md").chmod(0)
    p = subprocess.run([sys.executable, str(SCRIPT), "--check", "d.md", "ghost.md",
                        "unreadable.md"], capture_output=True, text=True)
    assert p.returncode == 0, p.stderr
    assert "nope" in p.stdout and "ghost.md" in p.stdout
    if os.getuid() != 0:
        assert "unreadable.md" in p.stdout


def test_only_files_judges_only_citations_into_those_files(tmp_path, monkeypatch):
    monkeypatch.chdir(tmp_path)
    _write(tmp_path, {"src/a.cpp": "int one() { return 1; }\n",
                      "d.md": "`src/a.cpp#one` and `src/b.cpp#missing`.\n"})
    assert check(["d.md"], only_files=["src/a.cpp"]) == []
    assert len(check(["d.md"], only_files=["src/b.cpp"])) == 1


# --- render ------------------------------------------------------------------

_LINKS = """\
root: `src/a.cpp#f`
beside: `sibling.cpp#f`
unresolvable: `src/a.cpp#nope`
[other](../../OTHER.md) [part](../../OTHER.md#section) ![diagram](../../diagram.png)
[ext](https://example.com/p) [me](mailto:p@example.com) [here](#section)
```
`src/a.cpp#f` [other](../../OTHER.md)
```
"""

_RENDERED = """\
root: [`src/a.cpp:2`](../../../src/a.cpp#L2)
beside: [`sibling.cpp:1`](../../../docs/devel/sibling.cpp#L1)
unresolvable: `src/a.cpp#nope`
[other](../../../OTHER.md) [part](../../../OTHER.md#section) ![diagram](../../../diagram.png)
[ext](https://example.com/p) [me](mailto:p@example.com) [here](#section)
```
`src/a.cpp#f` [other](../../OTHER.md)
```
"""


def test_render_pins_citations_and_rebases_links(tmp_path):
    repo = tmp_path / "repo"
    _write(repo, {"src/a.cpp": _ONE_F, "docs/devel/sibling.cpp": "void f() {\n}\n",
                  "OTHER.md": "# Other\n", "diagram.png": "png", "docs/devel/d.md": _LINKS})
    out = repo / "pinned"
    assert render([repo / "docs/devel/d.md"], out, repo_root=repo) == 1
    assert (out / "docs/devel/d.md").read_text(encoding="utf-8") == _RENDERED

    # A doc whose pinned path would leave the output directory is skipped.
    _write(tmp_path, {"outside/d.md": "no citations\n"})
    problems = []
    assert render([tmp_path / "outside/d.md"], out, repo_root=repo, problems=problems) == 0
    assert problems and not (repo / "outside").exists()


# --- which docs cite a changed file ------------------------------------------


@pytest.mark.parametrize("body, changed, selected", [
    ("See `src/widget.cpp#open`.", ["src/widget.cpp"], True),
    ("See `src/gadget.cpp#close`.", ["src/widget.cpp"], False),
    ("See `src/gone.cpp#open`.", ["src/gone.cpp"], True),  # deleted files count
    ("Lives in `src/widget.cpp`.", ["src/widget.cpp"], False),  # a bare path does not
    ("```\n`src/widget.cpp#open`\n```", ["src/widget.cpp"], False),
    ("See `widget.cpp#open`.", ["docs/x/widget.cpp"], True),  # beside the doc
    ("See `widget.cpp#open`.", ["docs/widget.cpp"], True),  # the doc's parent
    ("`src/w.cpp#x`", [], False),
    ("See `lib/sub/src/x.cpp#f`.", ["lib/sub"], True),  # a touched submodule
    ("See `lib/sub/src/x.cpp#f`.", ["lib/subtle"], False),
])
def test_docs_citing_a_changed_file(tmp_path, monkeypatch, body, changed, selected):
    monkeypatch.chdir(tmp_path)
    _write(tmp_path, {"docs/x/a.md": body + "\n"})
    assert docs_citing(changed, ["docs/x/a.md"]) == (["docs/x/a.md"] if selected else [])


def test_all_doc_targets_is_every_tracked_doc_but_submodules_and_plans(tmp_path, monkeypatch):
    import subprocess
    from doc_anchors import all_doc_targets
    monkeypatch.chdir(tmp_path)
    paths = ["README.md", "assets/ams/README.md", "lib/sub/README.md",
             "docs/devel/plans/P.md", "docs/devel/printer-research/R.md",
             "docs/devel/GUIDE.md", "src/a.cpp"]
    for p in paths:
        (tmp_path / p).parent.mkdir(parents=True, exist_ok=True)
        (tmp_path / p).write_text("x\n")
    subprocess.run(["git", "init", "-q"], check=True)
    subprocess.run(["git", "add", "-A"], check=True)
    assert all_doc_targets() == ["README.md", "assets/ams/README.md", "docs/devel/GUIDE.md"]


@pytest.mark.parametrize("same_mtime", [False, True])
def test_a_same_size_rewrite_is_rescanned(tmp_path, monkeypatch, same_mtime):
    monkeypatch.chdir(tmp_path)
    (tmp_path / "src").mkdir()
    src = tmp_path / "src" / "a.cpp"
    src.write_text("int one() { return 1; }\n")
    (tmp_path / "d.md").write_text("`src/a.cpp#one`.\n")
    doc = "d.md"
    before = os.stat(src).st_mtime_ns
    assert check([doc]) == []
    # New content, new mtime, same size: only the mtime can tell. With the
    # mtime restored and the size changed, only the size can.
    if same_mtime:
        src.write_text("int two() { return 1; }\nint pad;\n")
        os.utime(src, ns=(before, before))
    else:
        src.write_text("int two() { return 1; }\n")
        os.utime(src, ns=(before + 10_000_000, before + 10_000_000))
    assert len(check([doc])) == 1
