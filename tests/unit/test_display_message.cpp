// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/fresh_printer_state.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../test_helpers/scoped_breakpoint.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "i_moonraker_client.h"
#include "panel_widget_manager.h"
#include "print_start_phase_label.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "src/ui/panel_widgets/display_message_widget.h"

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::ui;
using json = nlohmann::json;

namespace {
std::string shown_message(PrinterState& state) {
    return lv_subject_get_string(state.print_state().get_display_message_subject());
}
int message_visible(PrinterState& state) {
    return lv_subject_get_int(state.print_state().get_display_message_visible_subject());
}

} // namespace

TEST_CASE_METHOD(FreshPrinterState, "Display message: cleared when a job ends",
                 "[print][display_message]") {
    // Standby straight from an active job (Klipper restart, SDCARD_RESET_FILE,
    // firmware cancel) passes through no terminal state.
    const auto [active, end] = GENERATE(table<const char*, const char*>({{"printing", "complete"},
                                                                         {"printing", "cancelled"},
                                                                         {"printing", "error"},
                                                                         {"printing", "standby"},
                                                                         {"paused", "standby"}}));
    CAPTURE(active, end);
    state.update_from_status({{"print_stats", {{"state", active}}}});
    state.update_from_status({{"display_status", {{"message", "Layer 47/120"}}}});
    REQUIRE(shown_message(state) == "Layer 47/120");

    state.update_from_status({{"print_stats", {{"state", end}}}});

    CHECK(shown_message(state).empty());
    CHECK(message_visible(state) == 0);
    // Neither a message already up nor the step's own name is a start's progress.
    auto* current = state.print_state().get_preparing_message_visible_subject();
    state.update_from_status({{"display_status", {{"message", "Done!"}}}});
    state.update_from_status({{"print_stats", {{"state", "printing"}}}});
    CHECK(lv_subject_get_int(current) == 0);
    state.update_from_status({{"display_status", {{"message", "Heat soak 1:53"}}}});
    CHECK(lv_subject_get_int(current) == 1);
    CHECK(print_start_message_repeats_step(" heat SOAK... ", PrintStartPhase::SOAKING));
}

TEST_CASE_METHOD(FreshPrinterState, "print_active tracks PrintJobState across a full job lifecycle",
                 "[print][display_message]") {
    struct Step {
        const char* moonraker_state;
        int expected_active;
    };
    const Step steps[] = {
        {"standby", 0},  {"printing", 1}, {"paused", 1},    {"printing", 1},
        {"complete", 0}, {"standby", 0},  {"cancelled", 0}, {"error", 0},
    };

    for (const auto& s : steps) {
        json status = {{"print_stats", {{"state", s.moonraker_state}}}};
        state.update_from_status(status);
        helix::ui::UpdateQueue::instance().drain();

        INFO("moonraker state: " << s.moonraker_state);
        REQUIRE(lv_subject_get_int(state.print_state().get_print_active_subject()) ==
                s.expected_active);
    }

    // Delta persistence: Moonraker sends deltas, so most frames carry no
    // print_stats at all. print_active must RETAIN its value across those —
    // recomputing it to 0 would hide the print card mid-print.
    json printing = {{"print_stats", {{"state", "printing"}}}};
    state.update_from_status(printing);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(lv_subject_get_int(state.print_state().get_print_active_subject()) == 1);

    // A frame with no print_stats key whatsoever.
    state.update_from_status({{"virtual_sdcard", {{"progress", 0.5}}}});
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(lv_subject_get_int(state.print_state().get_print_active_subject()) == 1);

    // And an empty frame.
    state.update_from_status(json::object());
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(lv_subject_get_int(state.print_state().get_print_active_subject()) == 1);
}

// The display-message home widget (#1125): the wrap/scroll/icon decision, and
// the bound outcome against the real fonts and XML.
//
// Boxes are tile sizes from a live grid: 114x54 (1x0.5), 234x54 (2x0.5), 234x113 (2x1)
// and 474x113 (4x1) at 800x480, and 70x64 (1x1) at 480x272.

namespace {

struct DisplayMessageFixture : public LVGLUITestFixture {
    DisplayMessageFixture() {
        set_message(nullptr);
    }
    ~DisplayMessageFixture() override {
        set_message(nullptr);
    }

    void set_message(const char* text) {
        nlohmann::json msg = text ? nlohmann::json(text) : nlohmann::json(nullptr);
        state().update_from_status({{"display_status", {{"message", msg}}}});
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
};

int subject_int(const char* name) {
    lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
    REQUIRE(subject != nullptr);
    return lv_subject_get_int(subject);
}

bool hidden(lv_obj_t* obj) {
    REQUIRE(obj != nullptr);
    return lv_obj_is_hidden(obj);
}

} // namespace

TEST_CASE_METHOD(DisplayMessageFixture,
                 "display_message: two copies each draw the verdict of their own box",
                 "[display_message][widget_size][multi_instance]") {
    PanelWidgetHarness<DisplayMessageWidget> strip(test_screen(), "display_message");
    PanelWidgetHarness<DisplayMessageWidget> tall(test_screen(), "display_message:2");
    set_message("Heating bed to 60C, then probing the mesh");
    strip.resize(2, 1, 234, 54);
    tall.resize(2, 2, 234, 113);

    CHECK(subject_int("display_message_widget_multiline") == 0);
    CHECK(subject_int("display_message_2_widget_multiline") == 1);
    CHECK_FALSE(hidden(strip.child("display_message_line")));
    CHECK(hidden(strip.child("display_message_wrapped")));
    CHECK_FALSE(hidden(tall.child("display_message_wrapped")));
    CHECK(hidden(tall.child("display_message_line")));
}
