// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// FilamentPanel::update_status() may skip re-rendering a constant arm, but never a changed one,
// so every arm records itself; the interpolating arms return early and are the easy ones to
// miss. An unset nozzle target renders as a dash.

#include "ui_panel_filament.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/filament_panel_test_access.h"
#include "ams_state.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "printer_state.h"
#include "theme_manager.h"
#include "tool_state.h"

#include <lvgl.h>
#include <memory>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;
using TA = helix::ui::FilamentPanelTestAccess;

namespace {

/// A FilamentPanel built from real XML, which is what supplies status_icon_ and
/// the status label. Constructing the panel without it would exercise the arm
/// logic against widgets that do not exist.
struct StatusHarness {
    explicit StatusHarness(LVGLUITestFixture& f) : fx(f) {
        // The panel wires observers on ToolState + AmsState in its ctor.
        ToolState::instance().init_subjects(true);
        AmsState::instance().init_subjects(true);

        panel = std::make_unique<FilamentPanel>(fx.state(), fx.api());
        panel->init_subjects();

        root = static_cast<lv_obj_t*>(lv_xml_create(fx.test_screen(), "filament_panel", nullptr));
        REQUIRE(root != nullptr);
        panel->setup(root, fx.test_screen());
        fx.process_lvgl(30);
    }

    /// Drive the nozzle through PrinterState, the way Moonraker does, so the
    /// panel's own temperature observers set the members update_status() reads.
    void set_nozzle(double current, double target) {
        nlohmann::json status = {{"extruder", {{"temperature", current}, {"target", target}}}};
        fx.state().update_from_status(status);
        helix::ui::UpdateQueue::instance().drain();
        fx.process_lvgl(10);
    }

    /// What a user would actually be reading off the status line.
    std::string status_text() const {
        lv_subject_t* s = lv_xml_get_subject(nullptr, "filament_status");
        REQUIRE(s != nullptr);
        const char* v = lv_subject_get_string(s);
        return v ? v : "";
    }

    LVGLUITestFixture& fx;
    std::unique_ptr<FilamentPanel> panel;
    lv_obj_t* root = nullptr;
};

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "FilamentPanel: returning to a cached arm still repaints",
                 "[filament][status][panel]") {
    StatusHarness h(*this);

    // Ready -> the constant arm records itself.
    h.set_nozzle(210.0, 0.0);
    TA::update_status(*h.panel);
    const std::string ready = h.status_text();
    REQUIRE_FALSE(ready.empty());

    // Heating: an interpolating arm, which returns early from the middle of the
    // function. If it does not record itself, the marker still reads "Ready".
    h.set_nozzle(40.0, 210.0);
    TA::update_status(*h.panel);
    const std::string heating = h.status_text();
    REQUIRE(heating != ready);

    // Back to Ready. This is the assertion the cache can break: with a stale
    // marker the early-out fires and the panel is stranded on the heating text
    // for the rest of the session.
    h.set_nozzle(210.0, 0.0);
    TA::update_status(*h.panel);
    CHECK(h.status_text() == ready);
}

TEST_CASE_METHOD(LVGLUITestFixture, "FilamentPanel: an unset nozzle target reads as a dash",
                 "[filament][panel][temp_format]") {
    auto text = []() {
        lv_subject_t* s = lv_xml_get_subject(nullptr, "filament_temp_display");
        REQUIRE(s != nullptr);
        return std::string(lv_subject_get_string(s));
    };

    {
        // The constructor's text, read before setup() wires the temperature
        // observers that would overwrite it.
        ToolState::instance().init_subjects(true);
        AmsState::instance().init_subjects(true);
        FilamentPanel panel(state(), api());
        panel.init_subjects();
        CHECK(text().find("/ 0") == std::string::npos);
        CHECK(text().find("—") != std::string::npos);
    }

    StatusHarness h(*this);
    h.set_nozzle(210.0, 0.0);
    CHECK(text() == "210 / —°C");

    h.set_nozzle(40.0, 215.0);
    CHECK(text() == "40 / 215°C");
}
