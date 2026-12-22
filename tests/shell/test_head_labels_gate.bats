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

# --- shapes that must fail ---------------------------------------------------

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
}'
    [ "$status" -eq 1 ]
    local want
    for want in '2: [display-label]' '4: [extruder-name]' '7: [extruder-name]' '8: [extruder-name]' \
        '9: [tool-label]' '10: [tool-label]' '11: [tool-label]' '12: [tool-label]' \
        '14: [head-command]' '16: [head-command]'; do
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

@test "flags a T<n>, SELECT_TOOL or ACTIVATE_EXTRUDER command built from a head choice" {
    run_gate cmd 'void f(int tool) {
    api->execute_gcode("T" + std::to_string(tool));
    const std::string cmd = fmt::format("T{}", tool);
    gcode_line = "SELECT_TOOL T=" + std::to_string(tool);
    run("ACTIVATE_EXTRUDER EXTRUDER=" + name);
    std::string gcode = helix::ui::tool_label(tool);
}'
    [ "$status" -eq 1 ]
    contains ":2: [head-command]" "$output"
    contains ":3: [head-command]" "$output"
    contains ":4: [head-command]" "$output"
    contains ":5: [head-command]" "$output"
    contains ":6: [head-command]" "$output"
}

# --- idioms that must stay quiet ----------------------------------------------

@test "annotations, lane labels, diagnostics, status keys and comments pass" {
    run_gate quiet 'void f(const ToolInfo& t, const LaneInfo& lane, int slot, int tool) {
    auto a = t.display_label; // HEAD_LABEL_OK: a lane badge
    // HEAD_LABEL_OK: the toolchanger mounts head n
    api->execute_gcode("SELECT_TOOL T=" + std::to_string(tool));
    auto b = helix::ui::tool_label(lane.tool);
    auto c = active_tool_lane_label(noun, slot);
    auto d = active_tool_label(tool_label(slot), slot, form);
    auto e = active_head_name_label(tools.head_identity_for_tool(tools.active_tool_index()));
    title = nozzle_display_name(name, info.display_name);
    spdlog::info("[X] sending T{} via gcode, SELECT_TOOL T={}", tool,
                 tool_label(head.tool));
    auto key = "T" + std::to_string(tool);
    auto msg = fmt::format(lv_tr("Sliced for T{}"), tool);
    auto name = tool_label(tool);
}
// returns t.display_label, never "T" + std::to_string(n) for SELECT_TOOL
/* api->execute_gcode("T{}", head.tool); tool_label(head) */
const char* kHelp = "use display_label, not SELECT_TOOL";'
    [ "$status" -eq 0 ] || fail "$output"
}

@test "a head_select_gcode implementation may build the command, in a header or a source" {
    run_gate impl 'std::string AmsBackendAfc::head_select_gcode(int tool) const {
    if (toolchanger_) {
        return "AFC_SELECT_TOOL TOOL=" + extruder_for(tool);
    }
    return "T" + std::to_string(tool);
}
class X {
    std::string head_select_gcode(int tool) const override { return "SELECT_TOOL T=" + std::to_string(tool); }
};'
    [ "$status" -eq 0 ] || fail "$output"
}
