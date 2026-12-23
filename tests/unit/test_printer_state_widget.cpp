// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_printer_state_widget.cpp
 * @brief The Printer State home widget: the machine-status classification, and the bound
 * outcome against the real subjects, fonts and XML.
 *
 * Boxes are tile sizes from a live grid at 800x480: 55x54 (0.5x0.5), 114x54 (1x0.5) and
 * 234x54 (2x0.5).
 *
 * Run with: ./build/bin/helix-tests "[printer_state]"
 */

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "core/update_queue.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "src/ui/panel_widgets/printer_state_model.h"
#include "src/ui/panel_widgets/printer_state_widget.h"
#include "theme_manager.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

namespace {

struct PrinterStateFixture : public LVGLUITestFixture {
    PrinterStateFixture() {
        printer_state_model::init_subjects();
        state().set_printer_connection_state(static_cast<int>(ConnectionState::CONNECTED), "");
        state().set_klippy_state_sync(KlippyState::READY);
        set_job("standby");
    }
    ~PrinterStateFixture() override {
        set_job("standby");
    }

    void set_job(const char* job) {
        state().update_from_status({{"print_stats", {{"state", job}}}});
        drain();
    }
    void set_connection(ConnectionState conn) {
        state().set_printer_connection_state(static_cast<int>(conn), "");
        drain();
    }
    void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
};

/// Which word the tile shows (its label's name less the prefix), or "" when none.
std::string shown_word(PanelWidgetHarnessBase& h) {
    lv_obj_t* words = h.child("printer_state_words");
    REQUIRE(words != nullptr);
    if (lv_obj_is_hidden(words)) {
        return "";
    }
    std::string shown;
    int visible = 0;
    for (uint32_t i = 0; i < lv_obj_get_child_count(words); ++i) {
        lv_obj_t* w = lv_obj_get_child(words, static_cast<int32_t>(i));
        if (!lv_obj_is_hidden(w)) {
            ++visible;
            shown = lv_obj_get_name(w) + std::string_view("printer_state_word_").size();
        }
    }
    CHECK(visible == 1);
    return shown;
}

} // namespace

TEST_CASE_METHOD(PrinterStateFixture, "printer_state: a narrow tile shows the dot alone",
                 "[printer_state][widget_size]") {
    PanelWidgetHarness<PrinterStateWidget> h(test_screen(), "printer_state", state());
    set_job("printing");

    h.resize(1, 1, 55, 54);
    CHECK(shown_word(h).empty());
    CHECK_FALSE(lv_obj_is_hidden(h.child("printer_state_dot")));
    CHECK(h.widget().fits_at(55, 54));

    h.resize(2, 1, 114, 54);
    CHECK(shown_word(h) == "printing");

    // A box that holds "Idle" but not "Printing": the state changing in place re-decides.
    set_job("standby");
    h.resize(1, 1, 75, 54);
    REQUIRE(shown_word(h) == "idle");
    set_job("printing");
    CHECK(shown_word(h).empty());
    set_job("standby");
    CHECK(shown_word(h) == "idle");
}
