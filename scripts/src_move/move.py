#!/usr/bin/env python3
# Copyright (C) 2025-2026 356C LLC
# SPDX-License-Identifier: GPL-3.0-or-later
"""Apply mapping.tsv to a HelixScreen checkout: move the files, then fix every place
that spells a moved path.

  move.py --root REPO [--mapping mapping.tsv] [--check] [--log FILE] [--skip-missing]

A row whose new path is `-` deletes the file (plain rm; stage it by path).

Per mapping row the state is one of
  todo     old exists, new does not          -> git mv
  done     old gone, new exists              -> nothing to move (idempotent rerun, or
                                                a branch that already merged the move);
                                                references to the old path are still
                                                rewritten, so a branch's new lines move too
  missing  neither exists                    -> error (deleted or renamed elsewhere)
  both     old and new both exist            -> error (someone re-added the old file,
                                                or created the destination)
A tracked file left in a dissolved directory (one the mapping empties) that has no
row is an error too: a branch added it, and it needs a row before the move.
Errors stop the run before anything is written; --skip-missing downgrades `missing`.

What it rewrites, in order:
  1. #include lines whose spelling no longer resolves to the same file after the move
     (same-directory and ../ relative includes, src/... root-relative includes).
  2. Every tracked text file: the old path spelled as `src/D/F.ext`, `$(SRC_DIR)/D/F.ext`,
     an object `$(OBJ_DIR)/D/F.o` / `obj/D/F.o`, a regex-escaped `/D/F\\.ext`, and a
     quoted segment join `"src", "D", "F.ext"` / `"src" / "D" / "F.ext"`.
  3. scripts/check_layering.py: LAYERS, CLEARED_PAIRS and HEADER_ONLY_OWNERS.
  4. scripts/check_l081_anti_pattern.py: the 'src/system' directory list.
  5. The ESP32 exclusion list: dissolved `dir/` lines become per-file lines, and a
     directory the move creates whose every file is excluded collapses to one line.
Then it reports what it could not classify: remaining references to a dissolved
directory, and lines in code that name a moved basename next to an old directory word.
"""
from __future__ import annotations

import argparse
import collections
import os
import posixpath
import re
import subprocess
import sys

ESP = "firmware/helixscreen-esp32/components/helixapp/"
EXCLUSIONS = ESP + "app_srcs_excluded.txt"
CODE_EXT = (".c", ".cpp", ".cc", ".h", ".hpp", ".mm", ".inc")
INCLUDE_RE = re.compile(r'^([ \t]*#[ \t]*include[ \t]*")([^"]+)(")', re.M)
# -I roots, in the order the builds search them after the includer's own directory
# (Makefile INCLUDES: -I. -Iinclude -Isrc/generated; tests.mk adds -Itests, the
# application test dir and tests/mocks).
INCLUDE_ROOTS = ("include/", "", "src/generated/", "tests/", "tests/unit/application/",
                 "tests/mocks/")
MAX_TEXT = 8 << 20

# Spellings the pattern pass cannot rewrite: regex alternations, loops over basenames,
# and test fixtures that build a src/system tree by hand. (file, before, after); a fix
# whose `after` is already there is done, one whose `before` is gone is reported.
HAND_FIXES = (
    ("scripts/check_vendor_branches.py",
     r'r"^(?:src/system|include)/board_identity\.(?:cpp|h)$",',
     r'r"^(?:src/platform|include)/board_identity\.(?:cpp|h)$",'),
    ("scripts/check_vendor_branches.py",
     r'r"^(?:src/system|include)/platform_(?:info|table)\.(?:cpp|h)$",',
     r'r"^(?:src/platform|include)/platform_(?:info|table)\.(?:cpp|h)$",'),
    ("scripts/check_vendor_branches.py",
     r'r"^(?:src/system|include)/firmware_update(?:_check)?\.(?:cpp|h)$",',
     r'r"^(?:src/update|include)/firmware_update(?:_check)?\.(?:cpp|h)$",'),
    ("scripts/check_vendor_branches.py",
     r'r"^src/system/(?:log_collector|diagnostics)\.cpp$",',
     r'r"^src/diagnostics/(?:log_collector|diagnostics)\.cpp$",'),
    ("scripts/check_vendor_branches.py",
     r'r"^(?:src|include)/(?:system/)?platform_info\.(?:cpp|h)$",',
     r'r"^(?:src|include)/(?:platform/)?platform_info\.(?:cpp|h)$",'),
    ("scripts/code_lint.sh",
     "    for f in update_checker telemetry_manager crash_reporter ingest_client; do\n"
     "        grep -nE '^[^/]*(requests::|HttpClient)' \"$root/src/system/$f.cpp\" | sed \"s|^|$f.cpp:|\"",
     "    for f in update/update_checker diagnostics/telemetry_manager diagnostics/crash_reporter \\\n"
     "             diagnostics/ingest_client; do\n"
     "        grep -nE '^[^/]*(requests::|HttpClient)' \"$root/src/$f.cpp\" | sed \"s|^|${f##*/}.cpp:|\""),
    ("tests/shell/test_code_lint.bats",
     '    local d="${BATS_TEST_TMPDIR}/offender/src/system"\n'
     '    mkdir -p "$d"\n'
     "    printf '    // requests::request is fine in a comment\\n' > \"$d/update_checker.cpp\"",
     '    local d="${BATS_TEST_TMPDIR}/offender/src/diagnostics"\n'
     '    mkdir -p "$d" "$d/../update"\n'
     "    printf '    // requests::request is fine in a comment\\n' > \"$d/../update/update_checker.cpp\""),
    ("tests/shell/test_font_tier_coverage_gate.bats",
     '"$FAKE/src/application" "$FAKE/src/system" "$FAKE/scripts"',
     '"$FAKE/src/application" "$FAKE/src/content" "$FAKE/scripts"'),
    ("tests/shell/test_platform_manifest_gate.bats",
     '"$TREE/src/system" "$TREE/include"',
     '"$TREE/src/system" "$TREE/src/diagnostics" "$TREE/src/update" "$TREE/src/settings" '
     '"$TREE/include"'),
    ("tests/shell/test_platform_manifest_gate.bats",
     "    cp src/diagnostics/log_collector.cpp src/update/update_checker.cpp \\\n"
     '       src/diagnostics/debug_bundle_collector.cpp src/settings/helix_cache_dir.cpp "$TREE/src/system/"',
     '    cp src/diagnostics/log_collector.cpp src/diagnostics/debug_bundle_collector.cpp '
     '"$TREE/src/diagnostics/"\n'
     '    cp src/update/update_checker.cpp "$TREE/src/update/"\n'
     '    cp src/settings/helix_cache_dir.cpp "$TREE/src/settings/"'),
    ("tests/shell/test_required_names_gate.bats",
     '    mkdir -p "$ROOT/src" "$ROOT/include" "$ROOT/ui_xml/components"',
     '    mkdir -p "$ROOT/src/layout" "$ROOT/include" "$ROOT/ui_xml/components"'),
    ("tests/shell/test_spdlog_only_gate.bats",
     '    mkdir -p "$ROOT/src/system"\n'
     "    printf 'void g() { printf(\"usage\\\\n\"); }\\n' > \"$ROOT/src/application/cli_args.cpp\"",
     '    mkdir -p "$ROOT/src/application"\n'
     "    printf 'void g() { printf(\"usage\\\\n\"); }\\n' > \"$ROOT/src/application/cli_args.cpp\""),
    ("docs/devel/LABEL_PRINTER_SYSTEM.md", "Create `src/system/<brand>_protocol.cpp`",
     "Create `src/label_printer/<brand>_protocol.cpp`"),
    ("docs/devel/LABEL_PRINTER_SYSTEM.md", "Create `src/system/<brand>_bt_printer.cpp`",
     "Create `src/label_printer/<brand>_bt_printer.cpp`"),
    ("docs/devel/SOUND_SYSTEM.md", "source src/system/my_backend.cpp",
     "source src/sound/my_backend.cpp"),
    ("include/display_format.h", "beside DisplaySettingsManager in src/system",
     "beside DisplaySettingsManager in src/settings"),
    ("docs/devel/plans/2026-11-03-1.2-architecture-plan.md", "new `src/input/touch_pipeline.cpp`",
     "new `src/platform/input/touch_pipeline.cpp`"),
    ("scripts/qc/l081.sh",
     "# src/led, src/print, src/system, src/sensors,",
     "# src/led, src/print, src/diagnostics, src/settings, src/sound, src/update, src/klipper,\n"
     "# src/label_printer, src/camera, src/content, src/layout, src/sensors,"),
    # src/lvgl-demo is deleted: its demo target, compile-command mapping and exclusions go
    ("mk/rules.mk",
     '# Demo widgets target\ndemo: $(LVGL_OBJS) $(THORVG_OBJS) $(LVGL_DEMO_OBJS)\n\t$(ECHO) "$(MAGENTA)[LD]$(RESET) lvgl-demo"\n\t$(Q)$(CXX) -o $(BIN_DIR)/lvgl-demo $(SRC_DIR)/lvgl-demo/main.cpp $(LVGL_OBJS) $(THORVG_OBJS) $(LVGL_DEMO_OBJS) \\\n\t  $(INCLUDES) $(CXXFLAGS) $(SDL2_LIBS)\n\t$(ECHO) "$(GREEN)✓ Demo ready:$(RESET) ./build/bin/lvgl-demo"\n\t$(ECHO) ""\n\t$(ECHO) "$(CYAN)Run with:$(RESET) $(YELLOW)./build/bin/lvgl-demo$(RESET)"\n\n$(OBJ_DIR)/lvgl/demos/%.o: $(LVGL_DIR)/demos/%.c\n\t$(Q)mkdir -p $(dir $@)\n\t$(ECHO) "$(CYAN)[DEMO]$(RESET) $<"\n\t$(Q)$(call LVGL_DEMO_COMPILE) -c $< -o $@\n\n',
     ''),
    ("mk/rules.mk", 'LVGL_DEMO_COMPILE = $(CC) $(1) $(LVGL_INC) $(SUBMODULE_CFLAGS)\n', ''),
    ("Makefile",
     '\n# LVGL Demos (separate target)\nLVGL_DEMO_SRCS := $(shell find $(LVGL_DIR)/demos -name "*.c" 2>/dev/null)\nLVGL_DEMO_OBJS := $(patsubst $(LVGL_DIR)/%.c,$(OBJ_DIR)/lvgl/%.o,$(LVGL_DEMO_SRCS))\n',
     ''),
    ("Makefile", '\t$(LVGL_DIR)/demos/%.c=LVGL_DEMO_COMPILE \\\n', ''),
    ("Makefile", ' $(SRC_DIR)/helix_watchdog.cpp $(SRC_DIR)/lvgl-demo/main.cpp,',
     ' $(SRC_DIR)/helix_watchdog.cpp,'),
    ("Makefile", '(exclude test binaries, splash binary, and lvgl-demo)',
     '(exclude test binaries, splash and watchdog binaries)'),
    ("Makefile", '.PHONY: all build clean run test tests demo compile_commands',
     '.PHONY: all build clean run test tests compile_commands'),
    ("android/app/jni/CMakeLists.txt",
     'list(FILTER HELIX_SOURCES EXCLUDE REGEX ".*/lvgl-demo/.*")\n', ''),
    ("firmware/helixscreen-esp32/components/helixapp/app_srcs_excluded.txt",
     'src/lvgl-demo/  # all 1 src/ files beneath\n', ''),
    ("scripts/check_namespace_compliance.py",
     "STRUCTURAL_DIRS = (\n    'src/lvgl-demo/',\n)", "STRUCTURAL_DIRS: tuple[str, ...] = ()"),
    ("scripts/qc/spdlog_only.sh", '|src/lvgl-demo/|', '|'),
    ("docs/devel/ARCHITECTURE.md", "`tools`, `lvgl-demo` |", "`tools` |"),
    ("docs/devel/BUILD_SYSTEM.md",
     "`src/helix_watchdog.cpp` (separate binaries), and `src/lvgl-demo/main.cpp`.",
     "`src/helix_watchdog.cpp` (separate binaries)."),
    ("docs/devel/BUILD_SYSTEM.md",
     "| `make demo` | Build LVGL demo widgets (LVGL API testing) |\n", ""),
    ("firmware/helixscreen-esp32/components/helixapp/app_srcs.txt",
     "tools/xml_attribute_validator, lvgl-demo/) \u2014", "tools/xml_attribute_validator) \u2014"),
)

# Directories in LAYERS order that the move adds (state layer) and removes.
NEW_STATE_DIRS = ("camera", "content", "diagnostics", "klipper", "label_printer", "layout",
                  "settings", "sound", "update")
DISSOLVED_LAYER_DIRS = ("system", "util", "utils", "config", "input")
DELETED_LAYER_DIRS = ("lvgl-demo",)
# Owners for the header-only headers in include/system/ (no same-stem .cpp).
HEADER_ONLY_SYSTEM = {
    "android_jni.h": "platform",
    "crash_version_lines.h": "diagnostics",
    "device_identity.h": "core",
    "helix_cache_dir_internal.h": "platform",
    "monotonic_ring_sink.h": "diagnostics",
    "notify_tr.h": "printer",
    "platform_tls.h": "platform",
    "process_runner.h": "core",
    "subject_registry.h": "diagnostics",
}
# Bg-thread directories check_l081_anti_pattern.py scans in place of src/system.
L081_DIRS = ("src/camera", "src/diagnostics", "src/klipper", "src/label_printer", "src/settings",
             "src/sound", "src/update", "src/content", "src/layout")


def git(root, *args, check=True):
    return subprocess.run(["git", "-C", root, *args], check=check, capture_output=True,
                          text=True).stdout


def load_mapping(path):
    rows = []
    for n, line in enumerate(open(path), 1):
        if not line.strip() or line.startswith("#"):
            continue
        parts = line.rstrip("\n").split("\t")
        if len(parts) < 2:
            sys.exit(f"{path}:{n}: needs old<TAB>new")
        rows.append((parts[0], parts[1]))
    olds = [o for o, _ in rows]
    news = [n for _, n in rows]
    for name, seq in (("old", olds), ("new", [n for n in news if n != "-"])):
        dup = [p for p, c in collections.Counter(seq).items() if c > 1]
        if dup:
            sys.exit(f"mapping: duplicate {name} paths: {dup}")
    return rows


def src_rel_dir(path):
    """'src/system/x.cpp' -> 'system'; 'src/x.cpp' -> ''; 'src/platform/terminal/x' -> 'platform/terminal'."""
    d = posixpath.dirname(path)
    return d[len("src/"):] if d.startswith("src/") else ("" if d == "src" else None)


def build_patterns(old, new):
    """(regex, replacement-fn) pairs that rewrite every spelling of old as new."""
    pats = []
    od, nd = src_rel_dir(old), src_rel_dir(new)
    ob, nb = posixpath.basename(old), posixpath.basename(new)
    ostem, ext = posixpath.splitext(ob)
    nstem, _ = posixpath.splitext(nb)
    B = r"(?![A-Za-z0-9_])"
    A = r"(?<![A-Za-z0-9_])"
    ores, nres = (od + "/" if od else ""), (nd + "/" if nd else "")
    # 1. repo path, with or without a $(SRC_DIR)/${SRC_DIR} prefix; a path right after
    # a \t or \n escape inside a string literal counts too
    pats.append((re.compile(r"(?:" + A + r"|(?<=\\t)|(?<=\\n))" + re.escape(old) + B),
                 lambda m: new))
    pats.append((re.compile(r"(\$\(SRC_DIR\)|\$\{SRC_DIR\})/" + re.escape(ores + ob) + B),
                 lambda m: m.group(1) + "/" + nres + nb))
    # 2. objects and depfiles
    pats.append((re.compile(r"(\$\(OBJ_DIR\)|\$\{OBJ_DIR\}|" + A + r"obj)/" +
                            re.escape(ores + ostem) + r"\.(o|d)" + B),
                 lambda m: m.group(1) + "/" + nres + nstem + "." + m.group(2)))
    if od:
        # 2b. the src-relative path alone ('system/pwm_sound_backend.cpp' in a grep)
        pats.append((re.compile(r"(?<![A-Za-z0-9_./-])" + re.escape(od + "/" + ob) + B),
                     lambda m: nres + nb))
        # 3. regex-escaped dot (CMake list(FILTER ... REGEX), python/shell regexes)
        pats.append((re.compile(r"(?<=/)" + re.escape(od + "/" + ostem) + r"(\\\\\.|\\\.)" +
                                re.escape(ext[1:]) + B),
                     lambda m: nd + "/" + nstem + m.group(1) + ext[1:]))
    # 4. quoted segment joins: "src", "system", "x.cpp"  /  "src" / "system" / "x.cpp"
    segs = ["src"] + (od.split("/") if od else []) + [ob]
    q = r"([\"'])"
    # the first quote is group 1 and the separator group 2; both repeat
    rx = q + re.escape(segs[0]) + r"\1" + "".join(
        (r"\s*(,|/)\s*" if i == 1 else r"\s*\2\s*") + r"\1" + re.escape(s) + r"\1"
        for i, s in enumerate(segs[1:], 1))
    nsegs = ["src"] + (nd.split("/") if nd else []) + [nb]

    def seg_repl(m, nsegs=nsegs):
        qch, sep = m.group(1), m.group(2)
        joiner = ", " if sep == "," else " / "
        return joiner.join(qch + s + qch for s in nsegs)
    pats.append((re.compile(rx), seg_repl))
    return pats


def resolve(inc, includer, files):
    """(target, how) for an include spelling from includer, or (None, None)."""
    here = posixpath.dirname(includer)
    cand = posixpath.normpath(posixpath.join(here, inc))
    if cand in files:
        return cand, "local"
    for r in INCLUDE_ROOTS:
        cand = posixpath.normpath(r + inc)
        if cand in files:
            return cand, r
    return None, None


def respell(target, includer, how, orig, files_new):
    """A spelling of target from includer that resolves to it in the new tree."""
    here = posixpath.dirname(includer)
    options = []
    if how == "local" and not orig.startswith("."):
        if posixpath.dirname(target) == here:
            options.append(posixpath.basename(target))
    if orig.startswith("src/"):
        options.append(target)
    if target.startswith("include/"):
        options.append(target[len("include/"):])
    options.append(posixpath.relpath(target, here))
    options.append(target)
    for o in options:
        t, _ = resolve(o, includer, files_new)
        if t == target:
            return o
    return None


def is_text(path):
    try:
        if os.path.getsize(path) > MAX_TEXT:
            return False
        with open(path, "rb") as f:
            return b"\0" not in f.read(8192)
    except OSError:
        return False


def rewrite_layering(text, log):
    out = text
    # LAYERS: drop dissolved dirs, add the new state dirs
    def fix_tuple(m):
        # Dissolved directories keep their rows: the gate measures a branch's fork point
        # with HEAD's map, and an unlayered old path counts zero edges, so every moved
        # file would read as having grown.
        kept = [n for n in re.findall(r'"([^"]+)"', m.group(2)) if n not in DELETED_LAYER_DIRS]
        if m.group(1) == "state":
            kept += [d for d in NEW_STATE_DIRS if d not in kept]
        body = ", ".join(f'"{n}"' for n in kept)
        return f'("{m.group(1)}", ({body}{"," if len(kept) == 1 else ""}))'
    layers = re.search(r"LAYERS = \((.*?)\n\)", out, re.S)
    if layers:
        block = layers.group(0)
        nb = re.sub(r'\("(\w+)", \(([^()]*)\)\)', fix_tuple, block, flags=re.S)
        # re-wrap the long state row
        nb = re.sub(r'(\("state", \()([^)]*)(\)\))', lambda m: m.group(1) + wrap(m.group(2)) +
                    m.group(3), nb)
        note = ("# util, utils, config, input and system hold no files; their rows let the gate\n"
                "# measure a branch whose fork point still has them in the layer it started in.\n")
        if nb != block:
            out = out.replace(block, note + nb if note not in out else nb)
            log.append("check_layering.py: LAYERS")
    # CLEARED_PAIRS: every ("system", h) row becomes one row per new state dir
    def fix_pair(m):
        ind, h = m.group(1), m.group(2)
        return "".join(f'{ind}("{d}", "{h}"),\n' for d in NEW_STATE_DIRS)
    nout = re.sub(r'^([ \t]*)\("system", "([^"]+)"\),\n', fix_pair, out, flags=re.M)
    if nout != out:
        out = nout
        log.append("check_layering.py: CLEARED_PAIRS")
    # HEADER_ONLY_OWNERS: include/system/ -> one row per header-only header
    row = re.search(r'^([ \t]*)\("include/system/", "system"\),\n', out, re.M)
    if row:
        ind = row.group(1)
        rows = "".join(f'{ind}("include/system/{h}", "{o}"),\n'
                       for h, o in sorted(HEADER_ONLY_SYSTEM.items()))
        out = out.replace(row.group(0), rows)
        log.append("check_layering.py: HEADER_ONLY_OWNERS")
    # The docstring's sentence about include/system/
    out = out.replace("`include/system/` src/system's, ",
                      "`include/system/` ones by the per-header rows below, ")
    return out


def wrap(body, width=74, indent=" " * 15):
    words = [w.strip() for w in body.split(",") if w.strip()]
    lines, cur = [], ""
    for i, w in enumerate(words):
        piece = w + ("," if i < len(words) - 1 else "")
        if cur and len(cur) + 1 + len(piece) > width:
            lines.append(cur)
            cur = piece
        else:
            cur = (cur + " " + piece) if cur else piece
    lines.append(cur)
    text = ("\n" + indent).join(lines)
    return text


def rewrite_l081(text, log):
    m = re.search(r"^([ \t]*)'src/system',\n", text, re.M)
    if not m:
        return text
    ind = m.group(1)
    present = set(re.findall(r"'(src/[^']+)'", text))
    add = "".join(f"{ind}'{d}',\n" for d in L081_DIRS if d not in present)
    log.append("check_l081_anti_pattern.py: src/system dir list")
    return text.replace(m.group(0), add)


def rewrite_exclusions(text, path_map, new_dirs, files_new, manifest_new, log):
    """Dissolved dir/ lines -> per-file lines; new all-excluded dirs -> one line."""
    lines = text.split("\n")
    out = []
    by_old_dir = collections.defaultdict(list)
    for o, n in path_map.items():
        by_old_dir[posixpath.dirname(o) + "/"].append(n)
    for line in lines:
        entry = line.split("#", 1)[0].strip()
        if entry.endswith("/") and entry in by_old_dir and not any(
                f.startswith(entry) for f in files_new):
            for n in sorted(by_old_dir[entry]):
                out.append(f"{n}  # not in the v1 Core+AMS cut")
            log.append(f"exclusions: {entry} expanded to {len(by_old_dir[entry])} file line(s)")
            continue
        out.append(line)
    # collapse directories the move created when every source beneath is excluded
    excluded = {}
    for i, line in enumerate(out):
        entry = line.split("#", 1)[0].strip()
        if entry and not entry.endswith("/"):
            excluded[entry] = i
    drop, add = set(), []
    for d in sorted(new_dirs):
        srcs = [f for f in files_new if f.startswith(d + "/") and f.endswith((".cpp", ".c"))]
        if len(srcs) < 2 or any(f in manifest_new for f in srcs):
            continue
        if all(f in excluded for f in srcs):
            notes = []
            for f in srcs:
                line = out[excluded[f]]
                reason = line.split("#", 1)[1].strip() if "#" in line else ""
                if reason and reason != "not in the v1 Core+AMS cut":
                    notes.append(f"#   {posixpath.basename(f)}: {reason}")
                drop.add(excluded[f])
            add.append((d + "/", notes, len(srcs)))
            log.append(f"exclusions: {len(srcs)} lines -> {d}/")
    if not add:
        return "\n".join(out)
    res = [l for i, l in enumerate(out) if i not in drop]
    try:
        at = next(i for i, l in enumerate(res) if l.startswith("# --- whole directories")) + 1
    except StopIteration:
        at = len(res)
    block = []
    for d, notes, n in add:
        block += notes
        block.append(f"{d}  # all {n} src/ files beneath")
    res[at:at] = block
    return "\n".join(res)


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--root", default=".")
    ap.add_argument("--mapping", default=os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                                      "mapping.tsv"))
    ap.add_argument("--check", action="store_true", help="report only, change nothing")
    ap.add_argument("--skip-missing", action="store_true",
                    help="treat rows whose old and new paths are both gone as done")
    ap.add_argument("--log", help="write every rewrite (file: before -> after) here")
    a = ap.parse_args()
    root = os.path.abspath(a.root)
    os.chdir(root)
    if git(root, "rev-parse", "--show-toplevel").strip() != root:
        sys.exit(f"{root} is not the top of a git checkout")

    rows = load_mapping(a.mapping)
    deletes = [o for o, n in rows if n == "-"]
    rows = [(o, n) for o, n in rows if n != "-"]
    tracked = set(git(root, "ls-files", "-z").split("\0")) - {""}
    # gitlinks (submodules) are not files
    gitlinks = {l.split("\t")[1] for l in git(root, "ls-files", "-s").splitlines()
                if l.startswith("160000")}
    files = {f for f in tracked if f not in gitlinks and os.path.isfile(f)}
    # this script and its mapping, when committed in the tree, are never rewritten
    me = {posixpath.relpath(os.path.abspath(x), root)
          for x in (__file__, a.mapping)}
    to_delete = sorted(d for d in deletes if d in files)
    skip_text = set(to_delete) | (me & files)

    todo, done, errors = [], [], []
    for old, new in rows:
        o, n = old in files, os.path.exists(new)
        if o and not n:
            todo.append((old, new))
        elif not o and n:
            done.append((old, new))
        elif o and n:
            errors.append(f"both exist: {old} and {new}")
        elif a.skip_missing:
            done.append((old, new))
        else:
            errors.append(f"missing: {old} (and {new} does not exist)")
    mapped_old = {o for o, _ in rows} | set(deletes)
    old_dirs = {posixpath.dirname(o) for o in mapped_old} - {"src"}
    remaining_dirs = {posixpath.dirname(n) for _, n in rows}
    dissolved = sorted(old_dirs - remaining_dirs)
    for d in dissolved:
        strays = sorted(f for f in files if posixpath.dirname(f) == d and f not in mapped_old)
        for f in strays:
            errors.append(f"unmapped file in dissolved {d}/: {f} (add a mapping row)")
    if errors:
        print("move.py: refusing to run:", file=sys.stderr)
        for e in errors:
            print("  " + e, file=sys.stderr)
        return 2

    path_map = dict(rows)                 # every row: references are rewritten for all
    move_map = dict(todo)                 # only these are git mv'd
    files_new = {move_map.get(f, f) for f in files if f not in to_delete}
    # directories that hold only moved files: the ones this move creates
    moved_new = set(path_map.values())
    unmoved_dirs = {posixpath.dirname(f) for f in files
                    if f not in mapped_old and f not in moved_new}
    new_dirs = {posixpath.dirname(n) for _, n in rows} - unmoved_dirs

    log = []
    changed = {}                          # new path -> new text
    counts = collections.Counter()
    unresolved = []

    # 1. includes
    for f in sorted(files - skip_text):
        if not f.endswith(CODE_EXT) or f.startswith("lib/"):
            continue
        try:
            text = open(f, encoding="utf-8").read()
        except UnicodeDecodeError:
            continue
        fn = move_map.get(f, f)

        def fix(m, f=f, fn=fn):
            inc = m.group(2)
            tgt, how = resolve(inc, f, files)
            if tgt is None:
                return m.group(0)
            tn = move_map.get(tgt, tgt)
            now, _ = resolve(inc, fn, files_new)
            if now == tn:
                return m.group(0)
            sp = respell(tn, fn, how, inc, files_new)
            if sp is None:
                unresolved.append(f"{fn}: #include \"{inc}\" ({tgt} -> {tn})")
                return m.group(0)
            counts["include lines"] += 1
            log.append(f"{fn}: #include \"{inc}\" -> \"{sp}\"")
            return m.group(1) + sp + m.group(3)
        nt = INCLUDE_RE.sub(fix, text)
        if nt != text:
            changed[fn] = nt

    # 2. path spellings in every text file
    # one cheap prefilter regex: a line must name some moved basename stem
    stems = sorted({posixpath.splitext(posixpath.basename(o))[0] for o, _ in rows}, key=len,
                   reverse=True)
    pre = re.compile("|".join(re.escape(s) for s in stems))
    by_stem = collections.defaultdict(list)
    for (old, new) in rows:
        by_stem[posixpath.splitext(posixpath.basename(old))[0]].extend(build_patterns(old, new))
    for f in sorted(files - skip_text):
        if f.startswith("lib/") and f.count("/") >= 1 and any(f.startswith(g + "/") for g in gitlinks):
            continue
        fn = move_map.get(f, f)
        text = changed.get(fn)
        if text is None:
            if not is_text(f):
                continue
            try:
                text = open(f, encoding="utf-8").read()
            except UnicodeDecodeError:
                continue
        if not pre.search(text):
            continue
        nt = text
        hit = set(pre.findall(text))
        for s in hit:
            for rx, rep in by_stem[s]:
                nt2, k = rx.subn(rep, nt)
                if k:
                    counts["path references"] += k
                    log.append(f"{fn}: {k}x {rx.pattern[:80]}")
                    nt = nt2
        if nt != text:
            changed[fn] = nt
            counts["files with path references"] += 1

    # 2b. globs over a dissolved directory (`src/system/sound_*`): rewritten when every
    # mapped file the glob matches goes to one directory
    glob_rx = re.compile(r"(?<![A-Za-z0-9_.-])src/(" + "|".join(
        re.escape(posixpath.relpath(d, "src")) for d in dissolved) + r")/([A-Za-z0-9_]*)\*")

    def glob_fix(m):
        d, prefix = m.group(1), m.group(2)
        dests = {posixpath.dirname(n) for o, n in rows
                 if posixpath.dirname(o) == "src/" + d and
                 posixpath.basename(o).startswith(prefix)}
        if len(dests) != 1:
            return m.group(0)
        counts["glob references"] += 1
        return dests.pop() + "/" + prefix + "*"
    for f in sorted(files - skip_text):
        fn = move_map.get(f, f)
        if fn.startswith("lib/"):
            continue
        text = changed.get(fn)
        if text is None:
            if not is_text(f):
                continue
            try:
                text = open(f, encoding="utf-8").read()
            except UnicodeDecodeError:
                continue
        nt = glob_rx.sub(glob_fix, text)
        if nt != text:
            changed[fn] = nt
            log.append(f"{fn}: glob rewritten")

    # 3-5. tables that name directories
    for special, fnc in (("scripts/check_layering.py", rewrite_layering),
                         ("scripts/check_l081_anti_pattern.py", rewrite_l081)):
        if special in files:
            text = changed.get(special) or open(special).read()
            nt = fnc(text, log)
            if nt != text:
                changed[special] = nt
                counts["directory tables"] += 1
    if EXCLUSIONS in files:
        manifest_new = set()
        mpath = ESP + "app_srcs.txt"
        mtext = changed.get(mpath) or open(mpath).read()
        for line in mtext.splitlines():
            e = line.split("#", 1)[0].strip()
            if e:
                manifest_new.add(e)
        text = changed.get(EXCLUSIONS) or open(EXCLUSIONS).read()
        nt = rewrite_exclusions(text, path_map, new_dirs, files_new, manifest_new, log)
        if nt != text:
            changed[EXCLUSIONS] = nt
            counts["directory tables"] += 1

    # 6. hand fixes, against the post-rewrite text
    hand_missed = []
    for path, before, after in HAND_FIXES:
        src = next((o for o, n in move_map.items() if n == path), path)
        if path not in changed and src not in files:
            hand_missed.append(f"{path}: file not found")
            continue
        text = changed.get(path) or open(src, encoding="utf-8").read()
        if before in text:
            changed[path] = text.replace(before, after)
            counts["hand fixes"] += 1
            log.append(f"{path}: hand fix")
        elif after not in text:
            hand_missed.append(f"{path}: neither form found: {before.splitlines()[0][:90]}")

    # unclassified: references to dissolved directories, after the rewrite
    leftovers = []
    dir_rx = re.compile(r"(?<![A-Za-z0-9_.-])(?:\$\(SRC_DIR\)|\$\{SRC_DIR\}|src)/(" +
                        "|".join(re.escape(posixpath.relpath(d, "src")) for d in dissolved) +
                        r")(?![A-Za-z0-9_-])")

    def ours(line, m):
        """False for another project's src/ (lib/wpa_supplicant/src/utils and the like)."""
        s = m.start()
        if s == 0 or line[s - 1] != "/":
            return True
        comp = re.split(r"[/\s\"'=:,(]", line[:s - 1])[-1]
        # $TREE/src/system, ${REPO_ROOT}/src/system, ../src/system are ours;
        # lib/wpa_supplicant/src/utils is not
        return comp.startswith("$") or comp.endswith("..") or comp.endswith("}") or comp == ""
    # A code line naming a moved file (with its extension) next to a quoted or slashed
    # old directory word may build the path from pieces this script cannot see.
    near_words = [posixpath.basename(d) for d in dissolved if posixpath.basename(d) in
                  ("system", "util", "utils")]
    word_rx = re.compile(r"[\"'/:(|](" + "|".join(near_words) + r")[\"'/)|]")
    names_rx = re.compile(r"(?<![A-Za-z0-9_])(" + "|".join(stems) + r")(?![A-Za-z0-9_])")
    for f in sorted(files - skip_text):
        fn = move_map.get(f, f)
        if fn.startswith("lib/") or not (fn in changed or is_text(f)):
            continue
        try:
            text = changed.get(fn) or open(f, encoding="utf-8").read()
        except UnicodeDecodeError:
            continue
        for n, line in enumerate(text.splitlines(), 1):
            if any(ours(line, m) for m in dir_rx.finditer(line)):
                leftovers.append(f"{fn}:{n}: dir   {line.strip()[:160]}")
            elif (not fn.endswith(".md") and not INCLUDE_RE.match(line)
                  and word_rx.search(line) and names_rx.search(line)
                  and not any(p in line for p in path_map.values())):
                leftovers.append(f"{fn}:{n}: near  {line.strip()[:160]}")

    # report
    print(f"mapping rows: {len(rows)}  to move: {len(todo)}  already moved: {len(done)}")
    print(f"dissolved directories: {', '.join(d + '/' for d in dissolved)}")
    print(f"new directories: {', '.join(sorted(d + '/' for d in new_dirs))}")
    print(f"to delete: {len(to_delete)} {' '.join(to_delete)}  (already gone: "
          f"{len(deletes) - len(to_delete)})")
    print(f"include lines rewritten: {counts['include lines']}")
    print(f"path references rewritten: {counts['path references']} in "
          f"{counts['files with path references']} files")
    print(f"glob references rewritten: {counts['glob references']}")
    print(f"directory tables rewritten: {counts['directory tables']}")
    print(f"files whose text changes: {len(changed)}")
    print(f"unresolved includes: {len(unresolved)}")
    for u in unresolved:
        print("  " + u)
    print(f"hand fixes applied: {counts['hand fixes']}  not applicable: {len(hand_missed)}")
    for h in hand_missed:
        print("  " + h)
    leftovers = list(dict.fromkeys(leftovers))
    print(f"unclassified references (fix by hand): {len(leftovers)}")
    for l in leftovers:
        print("  " + l)
    if a.log:
        with open(a.log, "w") as fh:
            fh.write("\n".join(log) + "\n")
    if a.check:
        return 1 if unresolved else 0

    # apply: move, then write the rewritten text at the new paths
    for old, new in todo:
        os.makedirs(posixpath.dirname(new), exist_ok=True)
        git(root, "mv", old, new)
    for d in to_delete:
        os.remove(d)
    for fn, text in changed.items():
        with open(fn, "w", encoding="utf-8") as fh:
            fh.write(text)
    for d in dissolved:
        try:
            os.removedirs(d)
        except OSError:
            pass
    print(f"applied: {len(todo)} git mv, {len(to_delete)} deleted, {len(changed)} files "
          f"written (unstaged; stage edits and deletions with explicit paths)")
    return 1 if unresolved else 0


if __name__ == "__main__":
    sys.exit(main())
