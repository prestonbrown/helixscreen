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
#include "machine_status.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "src/ui/panel_widgets/printer_state_model.h"
#include "src/ui/panel_widgets/printer_state_widget.h"
#include "theme_manager.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

// Classification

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

// Bound outcome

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

TEST_CASE_METHOD(PrinterStateFixture,
                 "printer_state: word and dot follow the job, Klipper and the link outranking it",
                 "[printer_state][widget_size]") {
    PanelWidgetHarness<PrinterStateWidget> h(test_screen(), "printer_state", state());
    h.resize(4, 1, 234, 54);

    struct Row {
        const char* job;
        KlippyState klippy;
        ConnectionState connection;
        const char* word;
        const char* dot;
    };
    using K = KlippyState;
    using C = ConnectionState;
    // In order: the last row shows the job again once the link is back.
    const Row rows[] = {
        {"standby", K::READY, C::CONNECTED, "idle", "text_muted"},
        {"printing", K::READY, C::CONNECTED, "printing", "success"},
        {"paused", K::READY, C::CONNECTED, "paused", "warning"},
        {"complete", K::READY, C::CONNECTED, "complete", "success"},
        {"cancelled", K::READY, C::CONNECTED, "canceled", "text_muted"},
        {"error", K::READY, C::CONNECTED, "failed", "danger"},
        {"printing", K::STARTUP, C::CONNECTED, "starting", "warning"},
        {"printing", K::ERROR, C::CONNECTED, "error", "danger"},
        {"printing", K::READY, C::RECONNECTING, "offline", "warning"},
        {"printing", K::READY, C::FAILED, "offline", "danger"},
        {"printing", K::READY, C::CONNECTED, "printing", "success"},
    };
    for (const auto& row : rows) {
        CAPTURE(row.job, static_cast<int>(row.klippy), static_cast<int>(row.connection));
        set_job(row.job);
        state().set_klippy_state_sync(row.klippy);
        set_connection(row.connection);
        CHECK(shown_word(h) == row.word);
        CHECK(dot_is(h, row.dot));
    }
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
