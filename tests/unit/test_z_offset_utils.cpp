// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "printer_profile_state.h"
#include "z_offset_utils.h"

#include <cstring>
#include <optional>

#include "../catch_amalgamated.hpp"

using namespace helix::zoffset;
using helix::ZOffsetCalibrationStrategy;

TEST_CASE("format_delta and format_offset sign their millimeters", "[zoffset][format]") {
    struct Row {
        void (*format)(int, char*, size_t);
        int microns;
        const char* text;
    };
    const Row rows[] = {
        {format_delta, 0, ""}, // nothing to report
        {format_delta, 50, "+0.050mm"},
        {format_delta, -25, "-0.025mm"},
        {format_delta, 1500, "+1.500mm"},
        {format_offset, 0, "+0.000mm"},
        {format_offset, 100, "+0.100mm"},
        {format_offset, -250, "-0.250mm"},
    };
    for (const auto& row : rows) {
        CAPTURE(row.microns, row.text);
        char buf[32] = "garbage";
        row.format(row.microns, buf, sizeof(buf));
        CHECK(std::string(buf) == row.text);
    }
}

// Firmware that persists the z-offset itself (ZMOD) zeroes Klipper's live gcode_move offset
// outside a print and re-applies the stored value at START_PRINT, so at idle the stored value
// is what the next print uses.
TEST_CASE("displayed z-offset: live mid-print or per head, else the stored value",
          "[zoffset][display][per_head]") {
    struct Row {
        int live;
        std::optional<int> stored;
        bool print_active, per_head;
        int shown;
    };
    const Row rows[] = {
        {-160, -150, true, false, -160}, // baby steps land in gcode_move first
        {0, -150, false, false, -150},
        {-160, 0, false, false, 0}, // a stored zero is a value
        {-160, std::nullopt, false, false, -160},
        {-160, std::nullopt, true, false, -160},
        // A head changer applies each head's own offset at pickup, so the stored
        // machine-wide value belongs to no head in particular.
        {3413, -150, false, true, 3413},
    };
    for (const auto& row : rows) {
        CAPTURE(row.live, row.stored.value_or(-999), row.print_active, row.per_head);
        CHECK(displayed_z_offset_microns(row.live, row.stored, row.print_active, row.per_head) ==
              row.shown);
    }
}

// A relative Z_ADJUST is only safe when the base shown to the user is Klipper's live offset.
// ZMOD at idle has zeroed it, and persists the result of a SET_GCODE_OFFSET, so a relative
// nudge would discard the stored offset. A per-head changer is the reverse: an absolute Z=
// would set the mounted head to a number that belongs to no head.
TEST_CASE("z-adjust gcode: relative from the live offset or per head, else absolute",
          "[zoffset][adjust][per_head]") {
    struct Row {
        int shown, live, step;
        bool all_homed, per_head;
        const char* gcode;
    };
    const Row rows[] = {
        {-150, -150, -10, true, false, "SET_GCODE_OFFSET Z_ADJUST=-0.010 MOVE=1"},
        // MOVE=1 against an unhomed axis is a Klipper error.
        {-150, -150, -10, false, false, "SET_GCODE_OFFSET Z_ADJUST=-0.010"},
        {-150, 0, -10, false, false, "SET_GCODE_OFFSET Z=-0.160"},
        {-150, 0, -10, true, false, "SET_GCODE_OFFSET Z=-0.160 MOVE=1"},
        {-150, 0, 50, true, false, "SET_GCODE_OFFSET Z=-0.100 MOVE=1"},
        {-10, 0, 10, true, false, "SET_GCODE_OFFSET Z=0.000 MOVE=1"}, // never "-0.000"
        {-10, 0, 60, true, false, "SET_GCODE_OFFSET Z=0.050 MOVE=1"},
        {-150, 3413, -10, true, true, "SET_GCODE_OFFSET Z_ADJUST=-0.010 MOVE=1"},
        {-150, 3413, 50, false, true, "SET_GCODE_OFFSET Z_ADJUST=0.050"},
    };
    for (const auto& row : rows) {
        CAPTURE(row.shown, row.live, row.step, row.all_homed, row.per_head);
        CHECK(build_z_adjust_gcode(row.shown, row.live, row.step, row.all_homed, row.per_head) ==
              row.gcode);
    }
}

TEST_CASE("save_available: something dirty, on firmware that needs a save, with saving on",
          "[zoffset][save-rule][save-toggle]") {
    struct Row {
        bool supported, global_dirty, tools_dirty, enabled, available;
    };
    const Row rows[] = {
        {true, false, false, true, false},
        {true, true, false, true, true},
        // SET_TOOL_PARAMETER is runtime-only, so a dirty tool alone must offer a save.
        {true, false, true, true, true},
        {true, true, true, true, true},
        {false, true, false, true, false},
        {false, false, true, true, false},
        {false, true, true, true, false},
        {true, true, true, false, false},
        {true, false, true, false, false},
    };
    for (const auto& row : rows) {
        CAPTURE(row.supported, row.global_dirty, row.tools_dirty, row.enabled);
        SaveAvailability f{row.supported, row.global_dirty, row.tools_dirty};
        f.save_enabled = row.enabled;
        CHECK(save_available(f) == row.available);
    }
}

// A machine-wide save folds the live offset into the probe or endstop, under every tool's own
// offset at once, so Auto withholds it on a printer where each tool keeps its own Z (#1766).
TEST_CASE("save_enabled: the explicit choice, else off when each tool keeps its own Z",
          "[zoffset][save-toggle]") {
    struct Row {
        SaveMode mode;
        bool per_tool, enabled;
    };
    const Row rows[] = {
        {SaveMode::Auto, false, true},
        {SaveMode::Auto, true, false},
        {SaveMode::Show, true, true},
        {SaveMode::Show, false, true},
        {SaveMode::Hide, true, false},
        {SaveMode::Hide, false, false},
        // An out-of-range stored mode reads as Auto.
        {static_cast<SaveMode>(7), false, true},
        {static_cast<SaveMode>(7), true, false},
    };
    for (const auto& row : rows) {
        CAPTURE(static_cast<int>(row.mode), row.per_tool);
        CHECK(save_enabled(row.mode, row.per_tool) == row.enabled);
    }
}

TEST_CASE("saves_global: the machine-wide offset is written only while saving is on",
          "[zoffset][save-toggle]") {
    SaveAvailability f{true, true, true};
    f.save_enabled = true;
    CHECK(saves_global(f));
    f.save_enabled = false;
    CHECK_FALSE(saves_global(f));
    f.save_enabled = true;
    f.global_dirty = false;
    CHECK_FALSE(saves_global(f));
}

TEST_CASE("saved_offset_line: the saved value and what Save folds into it, or no line",
          "[zoffset][1998][material_zoffset]") {
    using helix::zoffset::folded_offset_microns;
    using helix::zoffset::saved_offset_line;
    // A start macro that owns the live offset leaves Save only the user's adjustment.
    CHECK(folded_offset_microns(true, -40, 0) == 0);
    CHECK(folded_offset_microns(true, -40, -40) == -40);
    CHECK(folded_offset_microns(false, -40, 0) == -40);

    struct Row {
        const char* name;
        bool supported, enabled, per_tool;
        std::optional<int> saved;
        int folded;
        std::optional<int> after; // nullopt: no line
    };
    // Klipper's rule: new = saved - folded.
    const Row rows[] = {
        {"positive fold", true, true, false, 1250, 20, 1230},
        {"negative fold", true, true, false, 1250, -30, 1280},
        {"nothing to fold", true, true, false, 1250, 0, 1250},
        {"firmware saves itself", false, true, false, 1250, 20, std::nullopt},
        {"saving turned off", true, false, false, 1250, 20, std::nullopt},
        {"per tool offsets", true, true, true, 1250, 20, std::nullopt},
        {"no saved value", true, true, false, std::nullopt, 20, std::nullopt},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        SaveAvailability facts;
        facts.manual_save_supported = row.supported;
        facts.save_enabled = row.enabled;
        const auto line = saved_offset_line(facts, row.per_tool, row.saved, row.folded);
        REQUIRE(line.has_value() == row.after.has_value());
        if (line) {
            CHECK(line->saved_microns == *row.saved);
            CHECK(line->after_save_microns == *row.after);
        }
    }
}

TEST_CASE("format_saved_offset_line names the projection only while it differs",
          "[zoffset][1998]") {
    using helix::zoffset::format_saved_offset_line;
    CHECK(format_saved_offset_line({1250, 1250}) == "Saved 1.250 mm");
    CHECK(format_saved_offset_line({1250, 1230}) == "Saved 1.250 mm, 1.230 mm after Save");
    CHECK(format_saved_offset_line({-50, 10}) == "Saved -0.050 mm, 0.010 mm after Save");
}

TEST_CASE("step_microns: each baby-step in microns, the default for a bad index",
          "[zoffset][z_adjuster]") {
    CHECK(helix::zoffset::step_microns(0) == 50);
    CHECK(helix::zoffset::step_microns(1) == 25);
    CHECK(helix::zoffset::step_microns(2) == 10);
    CHECK(helix::zoffset::step_microns(3) == 5);
    CHECK(helix::zoffset::step_microns(-1) == 10);
    CHECK(helix::zoffset::step_microns(4) == 10);
}
