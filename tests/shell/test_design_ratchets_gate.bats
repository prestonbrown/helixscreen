#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/design_ratchets.py and its qc wrapper, scripts/qc/design_ratchets.sh.
#
# The architecture ratchets warn instead of failing (prestonbrown/helixscreen#2004), and the
# warning is only worth having if it names the rule, why it exists, where it is written down
# and the exact new site, and never fires on a site the change did not add. Each rule is
# driven here through a scratch repository that carries this tree's scripts, so the checker
# each rule calls is the real one.

setup() {
    load helpers
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    unset GIT_DIR GIT_INDEX_FILE GIT_WORK_TREE GIT_PREFIX
    SRC="$PWD"
    REPO="$BATS_TEST_TMPDIR/repo"
    mkdir -p "$REPO/scripts/qc" "$REPO/src/ui" "$REPO/src/printer" "$REPO/include" "$REPO/ui_xml"
    cp scripts/*.py "$REPO/scripts/"
    cp scripts/qc/_lib.sh scripts/qc/design_ratchets.sh "$REPO/scripts/qc/"
    # lvgl96_rename.py reads the deprecated names from LVGL's own headers.
    mkdir -p "$REPO/lib" && ln -s "$SRC/lib/lvgl" "$REPO/lib/lvgl"
    git -C "$REPO" init -q -b main
    git -C "$REPO" config user.email t@example.com
    git -C "$REPO" config user.name t
    printf 'namespace helix {\nvoid nav();\n}\n' > "$REPO/include/ui_nav.h"
    printf 'namespace helix {\nvoid nav() {}\n}\n' > "$REPO/src/ui/ui_nav.cpp"
    printf 'namespace helix {\nint ready = 1;\n}\n' > "$REPO/src/printer/state.cpp"
    printf 'class OldGlobal { int x; };\n' > "$REPO/src/printer/old.cpp"
    git -C "$REPO" add -A
    git -C "$REPO" commit -qm base
    BASE_SHA=$(git -C "$REPO" rev-parse --short=9 HEAD)
    git -C "$REPO" checkout -qb feature
}

ratchets() { # <mode...>
    run bash -c 'cd "$1" && shift && python3 scripts/design_ratchets.py "$@"' _ "$REPO" "$@"
}

stage() { # <path> <text>
    printf '%s\n' "$2" >> "$REPO/$1"
    git -C "$REPO" add "$1"
}

@test "a staged global declaration warns with the rule, why, its doc and the new file:line" {
    stage src/printer/state.cpp 'class NewGlobal { int y; };'
    ratchets --staged
    [ "$status" -eq 3 ] || fail "$output"
    contains "Design ratchet: namespace grew by 1" "$output"
    contains "Why the rule exists:" "$output"
    contains "docs/devel/DEVELOPMENT.md" "$output"
    contains "src/printer/state.cpp:4:" "$output"
    contains "Ratchet: <rule>: <reason>" "$output"
}

@test "a site the change did not add stays quiet, even in a file it touched" {
    stage src/printer/old.cpp 'namespace helix { int touched = 0; }'
    ratchets --staged
    [ "$status" -eq 0 ] || fail "an old site warned: $output"
    contains "no new sites" "$output"
    lacks "OldGlobal" "$output"
}

@test "an upward include names the header, its layer and the includer's" {
    stage src/printer/state.cpp '#include "ui_nav.h"'
    ratchets --staged
    [ "$status" -eq 3 ] || fail "$output"
    contains "Design ratchet: layering grew by 1" "$output"
    contains "src/printer/state.cpp:4: include/ui_nav.h (src/ui, ui) from state" "$output"
}

@test "a vendor branch, a work marker, a deprecated LVGL call and a raw widget member each warn" {
    stage src/ui/panel.cpp 'namespace helix {
bool is_cfs(AmsType t) { return t == AmsType::CFS; }
// TODO make this generic
void hide(lv_obj_t* o) { lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN); }
class Panel {
    lv_obj_t* label_ = nullptr;
};
}'
    ratchets --staged
    [ "$status" -eq 3 ] || fail "$output"
    contains "vendor-branches grew by 1" "$output"
    contains "src/ui/panel.cpp:2: amstype-branch" "$output"
    contains "todo-markers grew by 1" "$output"
    contains "src/ui/panel.cpp:3: // TODO" "$output"
    contains "lvgl-deprecated grew by 1" "$output"
    contains "src/ui/panel.cpp:4: lv_obj_add_flag" "$output"
    contains "raw-widget-pointers grew by 1" "$output"
    contains "src/ui/panel.cpp:6: lv_obj_t* label_" "$output"
}

@test "a commit SHA cited in a new comment warns as comment-sha" {
    stage src/printer/state.cpp "// see $BASE_SHA for the reason"
    ratchets --staged
    [ "$status" -eq 3 ] || fail "$output"
    contains "comment-sha grew by 1" "$output"
    contains "src/printer/state.cpp:4: $BASE_SHA" "$output"
}

@test "a new subject nobody reads warns as orphan-subjects, at its registration" {
    stage src/printer/state.cpp 'void init() { lv_xml_register_subject(nullptr, "lonely_subject", &lonely_); }'
    ratchets --staged
    [ "$status" -eq 3 ] || fail "$output"
    contains "orphan-subjects grew by 1" "$output"
    contains 'src/printer/state.cpp:4: subject "lonely_subject"' "$output"
}

@test "a hand-rolled overlay guard and a hand-drawn XML swatch each warn" {
    stage src/ui/overlay.cpp 'void Overlay::create() { spdlog::warn("overlay already exists"); }'
    stage ui_xml/card.xml '<component><view extends="lv_obj"><lv_obj name="color_swatch" style_radius="9999"/></view></component>'
    ratchets --staged
    [ "$status" -eq 3 ] || fail "$output"
    contains "overlay-boilerplate grew by 1" "$output"
    contains "src/ui/overlay.cpp:1: already_exists" "$output"
    contains "hand-rolled-swatch grew by 1" "$output"
    contains "ui_xml/card.xml:1:" "$output"
}

@test "at a push the branch's added lines are judged, and a stated reason is shown beside them" {
    printf 'class BranchGlobal { int z; };\n' >> "$REPO/src/printer/state.cpp"
    git -C "$REPO" commit -qam "add a global" -m "Ratchet: namespace: the C API needs a global symbol"
    ratchets --base main
    [ "$status" -eq 3 ] || fail "$output"
    contains "namespace grew by 1" "$output"
    contains "src/printer/state.cpp:4: [type] class BranchGlobal" "$output"
    contains "Reason stated on this branch: the C API needs a global symbol" "$output"
}

@test "a branch that adds no site passes quietly" {
    printf 'namespace helix { int more = 2; }\n' >> "$REPO/src/printer/state.cpp"
    git -C "$REPO" commit -qam "fine"
    ratchets --base main
    [ "$status" -eq 0 ] || fail "$output"
    contains "no new sites" "$output"
}

# --- the qc wrapper and the driver -----------------------------------------------

qc_design() { # <staged-only>
    run bash -c '
        STAGED_ONLY="$2"; QC_TMP="$(mktemp -d)"; export QC_TMP
        . scripts/qc/_lib.sh; . scripts/qc/design_ratchets.sh
        cd "$1" && qc_design_ratchets; rc=$?
        echo "--- note:"; cat "$QC_TMP/design_ratchets.note" 2>/dev/null; exit $rc' _ "$REPO" "$1"
}

@test "the wrapper passes a warning and hands the blocks to the driver as a note" {
    stage src/printer/state.cpp 'class NewGlobal { int y; };'
    qc_design true
    [ "$status" -eq 0 ] || fail "a design warning failed the commit: $output"
    contains "repeated below the gate list" "$output"
    contains $'--- note:\n⚠️' "$output"
    contains "src/printer/state.cpp:4:" "$output"
}

@test "the wrapper warns loudly and passes when the change cannot be measured" {
    local bare="$BATS_TEST_TMPDIR/bare"
    mkdir -p "$bare/scripts/qc"
    cp scripts/*.py "$bare/scripts/"
    run bash -c '
        STAGED_ONLY=false; QC_TMP="$(mktemp -d)"
        . scripts/qc/_lib.sh; . scripts/qc/design_ratchets.sh
        cd "$1" && GIT_CEILING_DIRECTORIES="$(dirname "$1")" qc_design_ratchets' _ "$bare"
    [ "$status" -eq 0 ] || fail "an unmeasurable change blocked: $output"
    contains "design ratchets could not run:" "$output"
}

@test "a checker that fails and names no site warns that its rule could not be listed" {
    printf '#!/usr/bin/env python3\nimport sys\nprint("boom")\nsys.exit(1)\n' >"$REPO/scripts/check_namespace_compliance.py"
    printf '#!/usr/bin/env python3\nimport sys\nprint("broken registry")\nsys.exit(2)\n' >"$REPO/scripts/check_orphan_subjects.py"
    stage src/printer/state.cpp 'void init() { lv_xml_register_subject(nullptr, "s", &s_); }'
    ratchets --staged
    [ "$status" -eq 3 ] || fail "$output"
    contains "rule namespace could not be listed: check_namespace_compliance.py exited 1: boom" "$output"
    contains "rule orphan-subjects could not be listed: check_orphan_subjects.py exited 2: broken registry" "$output"
    lacks "no new sites" "$output"
}

@test "diff.noprefix in the user's config does not cut the paths short" {
    git -C "$REPO" config diff.noprefix true
    git -C "$REPO" config diff.mnemonicPrefix true
    stage src/printer/state.cpp 'class NewGlobal { int y; };'
    ratchets --staged
    [ "$status" -eq 3 ] || fail "$output"
    contains "src/printer/state.cpp:4:" "$output"
}

@test "at commit a file with unstaged edits is judged on its staged text" {
    stage src/printer/state.cpp 'class NewGlobal { int y; };
void hide(lv_obj_t* o) { lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN); }'
    # Unstaged lines above the staged ones move every line in the working copy.
    printf '// one\n// two\n' | cat - "$REPO/src/printer/state.cpp" >"$BATS_TEST_TMPDIR/moved"
    cp "$BATS_TEST_TMPDIR/moved" "$REPO/src/printer/state.cpp"
    ratchets --staged
    [ "$status" -eq 3 ] || fail "$output"
    contains "src/printer/state.cpp:4: [type] class NewGlobal" "$output"
    contains "src/printer/state.cpp:5: lv_obj_add_flag" "$output"
}

@test "the driver runs the gate at commit and prints its note beside the verdict" {
    eval "$(grep '^QC_ALL=' scripts/quality-checks.sh)"
    eval "$(grep '^QC_PER_FILE=' scripts/quality-checks.sh)"
    [[ " $QC_ALL " == *" qc_design_ratchets "* ]] || fail "not in QC_ALL"
    [[ " $QC_PER_FILE " == *" qc_design_ratchets "* ]] || fail "not in the per-file tier: a commit would not run it"
    run grep -c 'cat "$QC_TMP/design_ratchets.note"' scripts/quality-checks.sh
    [ "$output" = 1 ] || fail "the driver does not repeat the note"
}

@test "the gate wakes on sources, XML and the checkers it calls, not on docs" {
    local re
    re="$(qc_trigger design_ratchets)"
    for p in src/ui/x.cpp include/x.h ui_xml/x.xml scripts/install.sh scripts/check_layering.py \
        scripts/design_ratchets.py scripts/lvgl96_rename.py; do
        [[ "$p" =~ $re ]] || fail "$p does not wake the gate"
    done
    [[ ! "docs/devel/ARCHITECTURE.md" =~ $re ]] || fail "a doc wakes the gate"
}

@test "every rule names a doc that exists" {
    run python3 - <<'PY'
import re, sys
from pathlib import Path
sys.path.insert(0, "scripts")
import design_ratchets as d
for r in d.RULES:
    for path in re.findall(r"[\w./-]+\.(?:md|h)", r.doc):
        assert Path(path).is_file(), f"{r.name}: {path}"
PY
    [ "$status" -eq 0 ] || fail "$output"
}

# AmsBackend's virtual count ratchets down: the header at its ceiling takes no net new hook.
ams_header_at_ceiling() { # <extra-count>: the committed header holds ceiling+N virtuals
    local ceiling n
    ceiling=$(python3 -c 'import sys; sys.path.insert(0, "scripts"); import design_ratchets as d; print(d.AMS_BACKEND_VIRTUAL_CEILING)')
    {
        printf 'class AmsBackend {\npublic:\n    virtual ~AmsBackend() = default;\n'
        for ((n = 1; n <= ceiling + ${1:-0}; n++)); do
            printf '    [[nodiscard]] virtual int hook_%d() const { return 0; }\n' "$n"
        done
        printf '};\n'
    } >"$REPO/include/ams_backend.h"
    git -C "$REPO" add include/ams_backend.h
    git -C "$REPO" commit -qm "the AMS base at its ceiling"
}

@test "a new AmsBackend virtual past the ceiling warns at its declaration" {
    ams_header_at_ceiling
    sed -i '$d' "$REPO/include/ams_backend.h"
    printf '    virtual void vendor_only_hook() = 0;\n};\n' >>"$REPO/include/ams_backend.h"
    git -C "$REPO" add include/ams_backend.h
    ratchets --staged
    [ "$status" -eq 3 ] || fail "$output"
    contains "ams-backend-virtuals grew by 1" "$output"
    contains "virtual void vendor_only_hook() = 0;" "$output"
    lacks "hook_1()" "$output"
}

@test "a virtual that replaces another one at the ceiling stays quiet" {
    ams_header_at_ceiling
    sed -i 's/hook_1()/renamed_hook()/' "$REPO/include/ams_backend.h"
    git -C "$REPO" add include/ams_backend.h
    ratchets --staged
    [ "$status" -eq 0 ] || fail "$output"
    contains "no new sites" "$output"
}

@test "a destructor, a comment and a plain method are not AmsBackend virtuals" {
    ams_header_at_ceiling
    sed -i '$d' "$REPO/include/ams_backend.h"
    printf '    // virtual dispatch picks the backend\n    int plain() const;\n    virtual ~Other();\n};\n' >>"$REPO/include/ams_backend.h"
    git -C "$REPO" add include/ams_backend.h
    ratchets --staged
    [ "$status" -eq 0 ] || fail "$output"
    contains "no new sites" "$output"
}

@test "the whole-tree report counts every AmsBackend virtual, destructor aside" {
    ams_header_at_ceiling 2
    run bash -c 'cd "$1" && python3 -c "
import sys; sys.path.insert(0, \"scripts\")
import design_ratchets as d
from pathlib import Path
print(len(d.ams_backend_virtual_sites(Path(\".\"), None)) - d.AMS_BACKEND_VIRTUAL_CEILING)"' _ "$REPO"
    [ "$output" = 2 ] || fail "$output"
}
