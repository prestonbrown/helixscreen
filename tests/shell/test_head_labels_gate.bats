#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_head_labels.py: on a rig whose G-code tool
# numbers name filament lanes, a head must be named by the head identity and
# mounted by the backend's head_select_gcode(), never by a tool number.
#
# The verdict over the real tree is qc_head_labels'; these cases pin the shapes
# the gate catches, the idioms it stays quiet on, and its wiring.

GATE="scripts/check_head_labels.py"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    load helpers.bash
    FIXTURE_DIR="${BATS_TEST_TMPDIR:-$(mktemp -d)}/head_labels"
    mkdir -p "$FIXTURE_DIR"
}

# Write $2 into a fixture .cpp and run the gate over that file alone.
run_gate() {
    printf '%s\n' "$2" > "$FIXTURE_DIR/$1.cpp"
    run python3 "$GATE" "$FIXTURE_DIR/$1.cpp"
}

@test "flags head text read from the wrong source, and an annotation stays on its statement" {
    run_gate loud 'void f(const ToolInfo& t, const PrinterTemperatureState& s, int tool) {
    auto a = t.display_label;
    for (const auto& [name, info] : s.extruders()) {
        title = info.display_name;
    }
    const ExtruderInfo& e = s.extruders().at("extruder");
    other = e.display_name;
    third = s.extruders()["extruder1"].display_name;
    auto b = tool_label(head.representative_tool(active));
    auto c = active_tool_label(tool_label(i), tools.active_tool_index(), form);
    auto d = active_tool_badge_label(name, head.tool);
    auto g = active_tool_name_label(tool_label(heads[i].tool), heads[i].tool);
    api->execute_gcode(
        "T" + std::to_string(tool));
    auto q = fmt::format("T{}", tool); // HEAD_LABEL_OK: lane macro
    api->execute_gcode(fmt::format("T{}", tool));
    const std::string cmd = fmt::format("T{}", tool);
    gcode_line = "SELECT_TOOL T=" + std::to_string(tool);
    run("ACTIVATE_EXTRUDER EXTRUDER=" + name);
    std::string gcode = helix::ui::tool_label(tool);
}'
    [ "$status" -eq 1 ]
    local want
    for want in '2: [display-label]' '4: [extruder-name]' '7: [extruder-name]' '8: [extruder-name]' \
        '9: [tool-label]' '10: [tool-label]' '11: [tool-label]' '12: [tool-label]' \
        '14: [head-command]' '16: [head-command]' '17: [head-command]' '18: [head-command]' \
        '19: [head-command]' '20: [head-command]'; do
        contains ":$want" "$output" || { echo "not flagged: $want"; echo "$output"; return 1; }
    done
    lacks ":15: [head-command]" "$output"

    # A token on any line of a split statement covers it.
    run_gate split_ok 'void f(int t) {
    api->execute_gcode(
        "T" + std::to_string(t)); // HEAD_LABEL_OK: a lane macro
}'
    [ "$status" -eq 0 ] || fail "$output"
}
