// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_printer_state_widget.cpp
 * @brief The Printer State home widget: the machine-status classification, the dot-or-word
 * decision, and the bound outcome against the real subjects, fonts and XML.
 *
 * Boxes are tile sizes from a live grid at 800x480: 55x54 (0.5x0.5), 114x54 (1x0.5) and
 * 234x54 (2x0.5).
 *
 * Run with: ./build/bin/helix-tests "[printer_state]"
 */

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "core/update_queue.h"
#include "machine_status.h"
#include "panel_widget_registry.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "src/ui/panel_widgets/printer_state_layout.h"
#include "src/ui/panel_widgets/printer_state_model.h"
#include "src/ui/panel_widgets/printer_state_widget.h"
#include "theme_manager.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

// ---------------------------------------------------------------------------
// Classification
// ---------------------------------------------------------------------------

namespace {

MachineStatus status_for(ConnectionState conn, KlippyState klippy, PrintState job,
                         bool ever_connected = true, bool expected_restart = false) {
    return classify_machine_status(conn, klippy, ever_connected, expected_restart, job);
}

constexpr auto kUp = ConnectionState::CONNECTED;
constexpr auto kReady = KlippyState::READY;

} // namespace

TEST_CASE("machine status: a connected, ready printer reports its job",
          "[printer_state][machine_status]") {
    CHECK(status_for(kUp, kReady, PrintState::Idle) == MachineStatus::Idle);
    CHECK(status_for(kUp, kReady, PrintState::Preparing) == MachineStatus::Preparing);
    CHECK(status_for(kUp, kReady, PrintState::Printing) == MachineStatus::Printing);
    CHECK(status_for(kUp, kReady, PrintState::Paused) == MachineStatus::Paused);
    CHECK(status_for(kUp, kReady, PrintState::Complete) == MachineStatus::Complete);
    CHECK(status_for(kUp, kReady, PrintState::Cancelled) == MachineStatus::Canceled);
    CHECK(status_for(kUp, kReady, PrintState::Error) == MachineStatus::Failed);
}

TEST_CASE("machine status: a link that is down outranks the job",
          "[printer_state][machine_status]") {
    for (auto conn : {ConnectionState::DISCONNECTED, ConnectionState::CONNECTING,
                      ConnectionState::RECONNECTING}) {
        INFO("connection " << static_cast<int>(conn));
        // A stale Printing lifecycle from before the drop does not show.
        CHECK(status_for(conn, kReady, PrintState::Printing, false) == MachineStatus::Offline);
        CHECK(status_for(conn, kReady, PrintState::Printing, true) == MachineStatus::Reconnecting);
    }
    CHECK(status_for(ConnectionState::FAILED, kReady, PrintState::Printing, false) ==
          MachineStatus::Unreachable);
    CHECK(status_for(ConnectionState::FAILED, kReady, PrintState::Idle, true) ==
          MachineStatus::Unreachable);
}

TEST_CASE("machine status: Klipper not ready outranks the job", "[printer_state][machine_status]") {
    CHECK(status_for(kUp, KlippyState::STARTUP, PrintState::Idle) == MachineStatus::Starting);
    CHECK(status_for(kUp, KlippyState::ERROR, PrintState::Idle) == MachineStatus::KlipperError);
    CHECK(status_for(kUp, KlippyState::ERROR, PrintState::Printing) == MachineStatus::KlipperError);
    CHECK(status_for(kUp, KlippyState::SHUTDOWN, PrintState::Printing) ==
          MachineStatus::KlipperError);
    // A shutdown inside a restart the app asked for is the restart, not a fault.
    CHECK(status_for(kUp, KlippyState::SHUTDOWN, PrintState::Idle, true, true) ==
          MachineStatus::Restarting);
    // An expected restart never hides a Klipper error.
    CHECK(status_for(kUp, KlippyState::ERROR, PrintState::Idle, true, true) ==
          MachineStatus::KlipperError);
}

// ---------------------------------------------------------------------------
// Pure layout decision
// ---------------------------------------------------------------------------

namespace {

PrinterStateInput input(int w, int h) {
    PrinterStateInput in;
    in.content_w = w;
    in.content_h = h;
    in.dot_d = 10;
    in.gap = 7;
    in.word_w = 60;
    in.line_h = 20;
    return in;
}

} // namespace

TEST_CASE("printer_state layout: the word shows only where it fits beside the dot",
          "[printer_state][layout]") {
    // dot 10 + gap 7 + word 60
    CHECK_FALSE(decide_printer_state_layout(input(76, 40)).show_word);
    CHECK(decide_printer_state_layout(input(77, 40)).show_word);
    CHECK(decide_printer_state_layout(input(76, 40)).fits);
    // A box shorter than one line keeps the dot alone.
    CHECK_FALSE(decide_printer_state_layout(input(200, 19)).show_word);
    CHECK(decide_printer_state_layout(input(200, 20)).show_word);
}

TEST_CASE("printer_state layout: fits once the dot fits", "[printer_state][layout]") {
    CHECK_FALSE(decide_printer_state_layout(input(9, 40)).fits);
    CHECK_FALSE(decide_printer_state_layout(input(40, 9)).fits);
    CHECK(decide_printer_state_layout(input(10, 10)).fits);
    CHECK_FALSE(decide_printer_state_layout(input(10, 10)).show_word);
}

// ---------------------------------------------------------------------------
// Bound outcome
// ---------------------------------------------------------------------------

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

bool dot_is(PanelWidgetHarnessBase& h, const char* token) {
    lv_obj_t* dot = h.child("printer_state_dot");
    REQUIRE(dot != nullptr);
    return lv_color_eq(lv_obj_get_style_bg_color(dot, LV_PART_MAIN),
                       theme_manager_get_color(token));
}

} // namespace

TEST_CASE("printer_state widget is registered as an opt-in, multi-copy print widget",
          "[printer_state][widget_size]") {
    init_widget_registrations();
    const PanelWidgetDef* def = find_widget_def("printer_state");
    REQUIRE(def != nullptr);
    CHECK(def->factory != nullptr);
    CHECK_FALSE(def->default_enabled);
    CHECK(def->multi_instance);
    CHECK(def->category == WidgetCategory::PrintStatus);
    // Half a cell on both axes is a legal placement: the dot alone.
    CHECK(def->supports_half_col);
    CHECK(def->supports_half_row);
    CHECK(def->min_colspan == 1);
    CHECK(def->min_rowspan == 1);
}

TEST_CASE_METHOD(PrinterStateFixture, "printer_state: word and dot follow the job",
                 "[printer_state][widget_size]") {
    PanelWidgetHarness<PrinterStateWidget> h(test_screen(), "printer_state", state());
    h.resize(4, 1, 234, 54);

    CHECK(shown_word(h) == "idle");
    CHECK(dot_is(h, "text_muted"));

    set_job("printing");
    CHECK(shown_word(h) == "printing");
    CHECK(dot_is(h, "success"));

    set_job("paused");
    CHECK(shown_word(h) == "paused");
    CHECK(dot_is(h, "warning"));

    set_job("complete");
    CHECK(shown_word(h) == "complete");
    CHECK(dot_is(h, "success"));

    set_job("cancelled");
    CHECK(shown_word(h) == "canceled");
    CHECK(dot_is(h, "text_muted"));

    set_job("error");
    CHECK(shown_word(h) == "failed");
    CHECK(dot_is(h, "danger"));
}

TEST_CASE_METHOD(PrinterStateFixture, "printer_state: Klipper and the link outrank the job",
                 "[printer_state][widget_size]") {
    PanelWidgetHarness<PrinterStateWidget> h(test_screen(), "printer_state", state());
    h.resize(4, 1, 234, 54);
    set_job("printing");

    state().set_klippy_state_sync(KlippyState::STARTUP);
    drain();
    CHECK(shown_word(h) == "starting");
    CHECK(dot_is(h, "warning"));

    state().set_klippy_state_sync(KlippyState::ERROR);
    drain();
    CHECK(shown_word(h) == "error");
    CHECK(dot_is(h, "danger"));

    state().set_klippy_state_sync(KlippyState::READY);
    set_connection(ConnectionState::RECONNECTING);
    CHECK(shown_word(h) == "offline");
    CHECK(dot_is(h, "warning"));

    set_connection(ConnectionState::FAILED);
    CHECK(shown_word(h) == "offline");
    CHECK(dot_is(h, "danger"));

    set_connection(ConnectionState::CONNECTED);
    CHECK(shown_word(h) == "printing");
}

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
