#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_namespace_compliance.py - the ratchet that keeps
# HelixScreen declarations under helix::.
#
# The failure mode it exists for: docs/devel/DEVELOPMENT.md has said "all
# HelixScreen code lives under helix::" since before 1.0, nothing ever checked,
# and a third of the tree drifted out from under it (#1370). The drift runs along
# subsystem lines rather than by age - ams_backend_afc.h is six weeks NEWER than
# printer_state.h and still global - so the global areas keep taking new
# global-scope declarations by local precedent. A documented rule with no gate is
# how that happens quietly.
#
# Both halves are pinned here. The catch half proves a new global declaration
# fails. The quiet half matters just as much: a checker that flagged extern "C",
# file-local statics or LVGL's own types would be noise nobody could ratchet down,
# and the baseline would stall above zero forever.

GATE="scripts/check_namespace_compliance.py"

setup() {
    load helpers
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    FIX="$BATS_TEST_TMPDIR/fix"
    mkdir -p "$FIX"
}

# row STATUS FILE SOURCE [TAG]: run the checker over one file.
row() {
    printf '%b\n' "$3" > "$FIX/$2"
    run python3 "$GATE" --list "$FIX/$2"
    [ "$status" -eq "$1" ] && [[ "$output" == *"${4-}"* ]] \
        || { echo "row '$3': status $status, want $1 ${4-}: $output"; return 1; }
    rm "$FIX/$2"
}

@test "flags declarations outside helix:: and nothing else" {
    local cls='class Widget {\n    int x;\n};'
    row 1 a.h "$cls" "[type]"
    row 1 a.h 'int compute_thing(int a, int b);' "[function]"
    row 1 a.h 'namespace gcode {\nclass Parser {\n};\n}' "[foreign-ns]"
    row 1 a.h 'enum class Mode { A, B };' "[type]"
    row 1 a.h 'static int helper(int x) {\n    return x;\n}'
    # Our own names that only look like a library's.
    row 1 a.h 'bool drm_rotation_needs_full_render(int deg);'
    row 1 a.h 'class DisplayManager;'
    row 1 a.h 'struct GcodeStoreEntry;'
    row 1 a.h 'class WindowPlacement;'
    row 1 a.h 'void z_probe_reset(void);'

    row 0 a.h "namespace helix {\n$cls\n}"
    row 0 a.h "namespace helix::ui {\n$cls\n}"
    row 0 a.h "namespace helix {\nnamespace ui {\n$cls\n}\n}"
    row 0 a.h 'extern "C" {\nvoid helix_c_entry(void);\n}'
    row 0 a.cpp 'static int helper(int x) {\n    return x;\n}'
    row 0 a.cpp "namespace {\n$cls\n}"
    row 0 a.h 'struct lv_obj_t;\nstruct hv_loop_t;'
    row 0 a.h 'struct drmModeRes;\nint drmModeAtomicCommit(void);'
    row 0 a.h "// NAMESPACE_OK: C ABI callback signature\n$cls"
    row 0 a.h 'namespace helix {\nint compute(int a,\n            const char* name = "x",\n            const int& p = 0);\n}'
    # Braces in comments and raw strings do not move the scope depth.
    row 0 a.cpp 'namespace helix {\n/* { { { */\nconst char* SQL = R"sql(SELECT { FROM t)sql";\nvoid f() {\n    int local_one = 1;\n}\n}'

    # A // inside a string literal keeps the brace after it, so locals stay local.
    row 1 a.cpp 'void parse(const char* d) {\n    if (strncmp(d, "// ", 3) == 0) {\n        int inner_local = 1;\n    }\n    const bool another_local = true;\n}' "[function]"
    lacks "another_local" "$output"
    lacks "inner_local" "$output"
}

@test "--max-allowed fails only above the baseline, and the design ratchets run the rule" {
    printf 'class Widget {\n    int x;\n};\n' > "$FIX/a.h"
    run python3 "$GATE" --max-allowed 0 "$FIX/a.h"
    [ "$status" -eq 1 ]
    run python3 "$GATE" --max-allowed 5 "$FIX/a.h"
    [ "$status" -eq 0 ]
    contains "ratchet the baseline down" "$output"
    grep -q '"check_namespace_compliance.py", "--list"' scripts/design_ratchets.py
}
