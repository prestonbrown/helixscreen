#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_ams_xml_mirror.py: AmsState's re-entry mirror
# register_xml_subject_names() must publish exactly what init_subjects() does
# (prestonbrown/helixscreen#1439).
#
# The case edits a copy of the real src/printer/ams_state_subjects.cpp and expects
# each edit to be named.

load helpers

SCRIPT="scripts/check_ams_xml_mirror.py"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    SRC="$BATS_TEST_TMPDIR/ams_state_subjects.cpp"
    cp src/printer/ams_state_subjects.cpp "$SRC"
}

# Insert $2 after the first line of $SRC matching the fixed string $1.
insert_after() {
    python3 - "$SRC" "$1" "$2" <<'EOF'
import sys
path, anchor, line = sys.argv[1:]
lines = open(path).read().split("\n")
idx = next(i for i, l in enumerate(lines) if anchor in l)
lines.insert(idx + 1, line)
open(path, "w").write("\n".join(lines))
EOF
}

# A false register_xml argument publishes nothing, so ams_gate_quiet needs no mirror.
@test "names that differ between the two publishers, or cannot be read, fail the gate" {
    insert_after 'INIT_SUBJECT_INT(backend_count, 0, subjects_, register_xml);' \
        '    INIT_SUBJECT_INT(ams_gate_probe, 0, subjects_, register_xml);
    INIT_SUBJECT_INT(ams_gate_quiet, 0, subjects_, false);'
    # 8-space indent is the mirror's loop; init_subjects() nests it one deeper.
    sed -i '/^        helix::xml::register_subject_in_current_scope(name_buf, &slot_error_severity_\[i\]);$/d' "$SRC"
    insert_after 'register_subject_in_current_scope("backend_count", &backend_count_);' \
        '    lv_xml_register_subject(nullptr, probe_name.c_str(), &gate_probe_);'
    run python3 "$SCRIPT" --file "$SRC"
    [ "$status" -eq 1 ]
    contains "ams_gate_probe (&ams_gate_probe_) is published by AmsState::init_subjects() but not" "$output"
    contains "ams_slot_%d_error_severity[kMaxSlots]" "$output"
    contains "cannot reduce registration" "$output"
    lacks "ams_gate_quiet" "$output"
}
