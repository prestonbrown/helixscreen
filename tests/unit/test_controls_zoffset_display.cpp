// SPDX-License-Identifier: GPL-3.0-or-later
//
// The Controls panel's "Z-Offset:" row re-picks between the live and the stored
// offset and reformats on a change to either or to the print state. The
// selection rule itself is in test_z_offset_utils.cpp.

#include "controls_panel_fixture.h"
#include "printer_state.h"

#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::PrinterState;
using nlohmann::json;

namespace {

class ControlsZOffsetFixture : public ControlsPanelFixture {
  public:
    void set_live_offset(double mm) {
        state().update_from_status(
            json{{"gcode_move", json{{"homing_origin", {0.0, 0.0, mm, 0.0}}}}});
        settle();
    }
    void set_persisted_offset(double mm) {
        state().update_from_status(json{
            {"save_variables", json{{"variables", json{{"gcode_offsets", json{{"z", mm}}}}}}}});
        settle();
    }
    void set_printing(bool printing) {
        state().update_from_status(
            json{{"print_stats", json{{"state", printing ? "printing" : "standby"}}}});
        settle();
    }

    /// The string the "Z-Offset:" row renders.
    std::string row_text() {
        lv_subject_t* subj = lv_xml_get_subject(nullptr, "controls_z_offset");
        if (!subj) {
            return {};
        }
        const char* s = lv_subject_get_string(subj);
        return s ? std::string(s) : std::string();
    }
};

} // namespace

TEST_CASE_METHOD(ControlsZOffsetFixture,
                 "Controls row shows the stored ZMOD offset when idle and the live one printing",
                 "[ui_integration][controls][zoffset][zmod][regression]") {
    // ZMOD's END_PRINT zeroes the live offset; the stored one is what the next
    // print applies.
    set_persisted_offset(-0.15);
    set_live_offset(0.0);
    set_printing(false);
    build_and_activate();
    CHECK(row_text().find("0.150") != std::string::npos);
    CHECK(row_text().find("0.000") == std::string::npos);

    // A mid-print baby step lands in gcode_move before the stored value.
    set_live_offset(-0.15);
    set_printing(true);
    set_live_offset(-0.16);
    CHECK(row_text().find("0.160") != std::string::npos);

    // The print ends: nothing about the offsets changes but print_active.
    set_persisted_offset(-0.16);
    set_live_offset(0.0);
    set_printing(false);
    CHECK(row_text().find("0.160") != std::string::npos);
    CHECK(row_text().find("0.000") == std::string::npos);

    // Changed from Mainsail: save_variables moves with no gcode_move change.
    set_persisted_offset(-0.075);
    CHECK(row_text().find("0.075") != std::string::npos);
}
