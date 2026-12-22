// SPDX-License-Identifier: GPL-3.0-or-later
//
// The z_offset_save_available subject: the single published answer to "is there
// an offset worth saving". Every save surface binds it, and the Controls panel's
// click handler asks the same question through save_available(), so a surface
// cannot offer a save the save path calls unnecessary.
//
// What these pin is that the subject tracks all three inputs. A publisher wired
// to only the machine-wide offset passes a global-dirty test and still leaves a
// tool-only adjustment with no save affordance anywhere.

#include "../lvgl_test_fixture.h"
#include "app_globals.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "printer_discovery.h"
#include "printer_profile_state.h"
#include "printer_state.h"
#include "settings_manager.h"
#include "tool_state.h"
#include "z_offset_utils.h"

#include <optional>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::PrinterState;
using helix::ToolState;
using nlohmann::json;

namespace {

class SaveAvailableFixture : public LVGLTestFixture {
  public:
    SaveAvailableFixture() {
        // Order mirrors SubjectInitializer: PrinterState, then ToolState, then
        // the derived subject that observes both.
        get_printer_state().deinit_subjects();
        get_printer_state().init_subjects(true);

        ToolState::instance().deinit_subjects();
        ToolState::instance().init_subjects(true);

        // One tool, so set_tool_offset_local() has somewhere to land.
        helix::PrinterDiscovery hw;
        json objects = json::array({"gcode_move"});
        hw.parse_objects(objects);
        ToolState::instance().init_tools(hw);

        helix::SettingsManager::instance().init_subjects();
        helix::SettingsManager::instance().set_z_offset_save_mode(0);

        helix::zoffset::deinit_save_available_subject();
        helix::zoffset::init_save_available_subject(true);
    }

    ~SaveAvailableFixture() override {
        helix::zoffset::deinit_save_available_subject();
        helix::SettingsManager::instance().set_z_offset_save_mode(0);
        ToolState::instance().deinit_subjects();
        get_printer_state().deinit_subjects();
    }

    /// The published subject's value. Fails loudly rather than defaulting, so a
    /// publisher that never registered cannot read as "not available".
    int published() {
        lv_subject_t* subj = helix::zoffset::get_save_available_subject();
        REQUIRE(subj != nullptr);
        return lv_subject_get_int(subj);
    }

    /// The name XML binds. Separate from published() because a subject that
    /// exists but was never registered leaves every binding inert.
    int published_via_xml_name() {
        lv_subject_t* subj = lv_xml_get_subject(nullptr, "z_offset_save_available");
        REQUIRE(subj != nullptr);
        return lv_subject_get_int(subj);
    }

    void set_global_offset_mm(double mm) {
        get_printer_state().update_from_status(
            json{{"gcode_move", json{{"homing_origin", {0.0, 0.0, mm, 0.0}}}}});
    }

    void set_tool_dirty(bool dirty) {
        if (dirty) {
            // A new value each time: writing the saved value again is no change.
            tool_z_um_ += 10;
            ToolState::instance().set_tool_offset_local(0, helix::Axis::Z, tool_z_um_);
        } else {
            ToolState::instance().mark_tool_offsets_saved(0);
        }
    }

    /// Whether each tool keeps its own Z offset, as init_tools() publishes it
    /// for a toolchanger.
    void set_per_tool_z(bool per_tool) {
        lv_subject_set_int(
            ToolState::instance().get_per_tool_axis_supported_subject(helix::Axis::Z),
            per_tool ? 1 : 0);
    }

    int enabled_via_xml_name() {
        lv_subject_t* subj = lv_xml_get_subject(nullptr, "z_offset_save_enabled");
        REQUIRE(subj != nullptr);
        return lv_subject_get_int(subj);
    }

    void set_firmware_auto_saves(bool auto_saves) {
        lv_subject_set_int(get_printer_state().profile_state().get_z_offset_can_save_subject(),
                           auto_saves ? 0 : 1);
    }

    int tool_z_um_ = 50;
};

} // namespace

TEST_CASE_METHOD(SaveAvailableFixture,
                 "z_offset_save_available follows the global offset, the tools and the firmware",
                 "[zoffset][save-rule][subject]") {
    // The subject and the click handler's save_available() answer alike.
    auto offered = [&] {
        const int value = published();
        CHECK(helix::zoffset::save_available() == (value == 1));
        CHECK(published_via_xml_name() == value);
        return value;
    };
    CHECK(offered() == 0);

    set_global_offset_mm(-0.15);
    CHECK(offered() == 1);
    set_global_offset_mm(0.0);
    CHECK(offered() == 0);

    // SET_TOOL_PARAMETER is runtime-only: unsaved, it dies at the next Klipper restart.
    set_tool_dirty(true);
    CHECK(offered() == 1);
    set_tool_dirty(false);
    CHECK(offered() == 0);

    set_global_offset_mm(-0.15);
    set_tool_dirty(true);
    set_global_offset_mm(0.0);
    CHECK(offered() == 1); // the tool is still unsaved

    set_global_offset_mm(-0.15);
    set_firmware_auto_saves(true);
    CHECK(offered() == 0);
    set_firmware_auto_saves(false);
    CHECK(offered() == 1);
}

TEST_CASE_METHOD(SaveAvailableFixture,
                 "z_offset_save_available: published for state that was already dirty at init",
                 "[zoffset][save-rule][subject]") {
    // The publisher owns no seeding of its own: it relies on LVGL notifying an
    // observer once at attach. A reconnect lands the offset before the UI
    // exists, so a publisher that waited for the next write would leave the
    // button hidden over an unsaved offset. This pins that contract.
    set_global_offset_mm(-0.15);
    helix::zoffset::deinit_save_available_subject();
    helix::zoffset::init_save_available_subject(true);

    CHECK(published() == 1);
}

TEST_CASE_METHOD(SaveAvailableFixture, "save_available(): the click handler and the subject agree",
                 "[zoffset][save-rule][subject]") {
    CHECK_FALSE(helix::zoffset::save_available());

    set_tool_dirty(true);
    CHECK(helix::zoffset::save_available());
    CHECK(published() == 1);

    set_firmware_auto_saves(true);
    CHECK_FALSE(helix::zoffset::save_available());
    CHECK(published() == 0);
}

// The per-printer "offer Z-offset saves" setting (#1766)
TEST_CASE_METHOD(SaveAvailableFixture,
                 "z_offset_save_enabled: the user's choice, else off for a tool changer",
                 "[zoffset][save-rule][subject][save-toggle]") {
    using helix::ZOffsetTuneHint;
    struct Row {
        const char* name;
        std::optional<bool> choice;
        bool chosen_first; // before the tool changer is detected
        bool per_tool;
        bool enabled;
    };
    const Row rows[] = {
        {"one offset, no choice", std::nullopt, true, false, true},
        {"tool changer, no choice", std::nullopt, true, true, false},
        {"turned on over the tool changer default", true, false, true, true},
        {"turned on before detection", true, true, true, true},
        {"turned off on a one-offset printer", false, true, false, false},
    };
    lv_subject_t* hint = get_printer_state().profile_state().get_z_offset_tune_hint_subject();
    set_global_offset_mm(-0.15);
    for (const auto& row : rows) {
        INFO(row.name);
        set_per_tool_z(false);
        helix::SettingsManager::instance().set_z_offset_save_mode(0);
        if (row.choice && row.chosen_first) {
            helix::zoffset::set_save_enabled(*row.choice);
        }
        set_per_tool_z(row.per_tool);
        if (row.choice && !row.chosen_first) {
            helix::zoffset::set_save_enabled(*row.choice);
        }

        CHECK(enabled_via_xml_name() == (row.enabled ? 1 : 0));
        CHECK(helix::zoffset::save_enabled() == row.enabled);
        CHECK(published() == (row.enabled ? 1 : 0));
        CHECK(helix::zoffset::save_available() == row.enabled);
        // Print Tune calls the offset temporary while saving is off.
        CHECK(lv_subject_get_int(hint) == static_cast<int>(row.enabled
                                                               ? ZOffsetTuneHint::SAVE_ON_CONTROLS
                                                               : ZOffsetTuneHint::TEMPORARY));
    }

    // A printer switch reloads the per-printer row without the setter being called.
    set_per_tool_z(false);
    for (const auto mode : {helix::zoffset::SaveMode::Hide, helix::zoffset::SaveMode::Auto}) {
        helix::SettingsManager::instance().set_z_offset_save_mode(static_cast<int>(mode));
        CHECK(published() == (mode == helix::zoffset::SaveMode::Auto ? 1 : 0));
    }
}
