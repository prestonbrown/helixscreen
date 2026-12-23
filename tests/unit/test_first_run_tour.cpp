// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_button.h"
#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_panel_print_select.h"
#include "ui_wizard.h"

#include "../helix_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "app_globals.h"
#include "config.h"
#include "core/subject.h"
#include "core/update_queue.h"
#include "first_run_tour.h"
#include "printer_image_manager.h"
#include "tour_overlay.h"
#include "tour_steps.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::Config;
using helix::tour::build_tour_steps;
using helix::tour::FirstRunTour;
using helix::tour::TourStep;

namespace {
void reset_tour_settings() {
    auto* cfg = Config::get_instance();
    cfg->set<bool>("/tour/completed", false);
    cfg->set<int>("/tour/last_seen_version", 0);
    // is_wizard_required() checks per-printer first, then falls back to root-level.
    // In the singleton-without-init test environment, active_printer_id_ is empty,
    // so the root-level key is the one that's read.
    cfg->set<bool>("/wizard_completed", true);
    // Edit mode gates the tour, and the subject is global, so a case that leaves
    // it set would decide every case that runs after it.
    if (helix::subject_is_live(&get_home_edit_mode_subject())) {
        lv_subject_set_int(&get_home_edit_mode_subject(), 0);
    }
    FirstRunTour::instance().set_printer_ready(true);
    // In-memory singleton state is left clean by the public API used in these
    // tests: start()/skip() always pair, and advance() past the last step calls
    // finish() which resets running_. No explicit reset needed.
}

/// A running tour drives the real navigation, so it gets the app's: every panel
/// exists and Home is active. Without it start() binds whatever screen and
/// navigation an earlier case left behind.
class TourNavFixture : public LVGLUITestFixture {
  public:
    TourNavFixture() {
        reset_tour_settings();
        std::array<lv_obj_t*, kUiPanelCount> panels{};
        for (auto& p : panels)
            p = lv_obj_create(lv_screen_active());
        nav.set_panels(panels.data());
        nav.set_active(helix::PanelId::Home);
    }
    ~TourNavFixture() override {
        nav.shutdown();
    }
    NavigationManager& nav = NavigationManager::instance();
};
} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "FirstRunTour gate: what starts the tour on its own",
                 "[tour]") {
    const struct {
        const char* name;
        bool finished;
        int seen_version;
        bool wizard_done;
        int edit_mode;
        bool printer_ready;
        bool starts;
    } rows[] = {
        {"fresh, wizard done", false, 0, true, 0, true, true},
        {"finished at this version", true, helix::tour::kTourVersion, true, 0, true, false},
        {"finished before versions were kept", true, 0, true, 0, true, true},
        {"finished the 1.0 tour", true, 1, true, 0, true, true},
        {"wizard not complete", false, 0, false, 0, true, false},
        {"home grid being edited", false, 0, true, 1, true, false},
        {"printer not discovered yet", false, 0, true, 0, false, false},
    };
    REQUIRE(helix::tour::kTourVersion == 2);
    auto* cfg = Config::get_instance();
    for (const auto& row : rows) {
        INFO(row.name);
        reset_tour_settings();
        cfg->set<bool>("/tour/completed", row.finished);
        cfg->set<int>("/tour/last_seen_version", row.seen_version);
        cfg->set<bool>("/wizard_completed", row.wizard_done);
        lv_subject_set_int(&get_home_edit_mode_subject(), row.edit_mode);
        FirstRunTour::instance().set_printer_ready(row.printer_ready);
        CHECK(FirstRunTour::should_auto_start() == row.starts);
    }
    reset_tour_settings();
}

TEST_CASE_METHOD(LVGLUITestFixture, "FirstRunTour: wizard completion re-evaluates the gate",
                 "[tour][wizard]") {
    reset_tour_settings();
    Config::get_instance()->set<bool>("/wizard_completed", false);

    // Home is already the active panel while the wizard owns the screen, so the
    // deferred set_active(PanelId::Home) returns without activating anything.
    // on_activate() is the tour's other entry point and does not run here.
    REQUIRE(NavigationManager::instance().get_active() == helix::PanelId::Home);
    REQUIRE(FirstRunTour::should_auto_start() == false);

    auto& tour = FirstRunTour::instance();
    REQUIRE(tour.is_running() == false);

    ui_wizard_complete();
    process_lvgl(200); // past the 100ms nav timer, and drains the async start

    REQUIRE(tour.is_running() == true);
    tour.skip();
}

TEST_CASE_METHOD(LVGLUITestFixture, "FirstRunTour: a modal shown before the deferred start wins",
                 "[tour]") {
    reset_tour_settings();
    auto& tour = FirstRunTour::instance();
    REQUIRE_FALSE(tour.is_running());
    REQUIRE(FirstRunTour::should_auto_start());

    // The gate passes, then a modal comes up before the queued start runs.
    tour.maybe_start();
    lv_obj_t* backdrop = lv_obj_create(lv_screen_active());
    lv_obj_t* dialog = lv_obj_create(backdrop);
    ModalStack::instance().push(backdrop, dialog, "plr_offer_stand_in");
    CHECK_FALSE(FirstRunTour::should_auto_start());
    process_lvgl(50);
    CHECK_FALSE(tour.is_running());

    ModalStack::instance().remove(backdrop, true);
    lv_obj_delete(backdrop);
    CHECK(FirstRunTour::should_auto_start());
    tour.maybe_start();
    process_lvgl(50);
    CHECK(tour.is_running());
    tour.skip();
}

namespace {
std::vector<std::string> titles(const std::vector<TourStep>& steps) {
    std::vector<std::string> out;
    for (const auto& s : steps)
        out.push_back(s.title_key);
    return out;
}
const TourStep& step_titled(const std::vector<TourStep>& steps, const std::string& title) {
    auto it = std::find_if(steps.begin(), steps.end(),
                           [&](const TourStep& s) { return s.title_key == title; });
    REQUIRE(it != steps.end());
    return *it;
}
// The returned reference points into the vector, so a temporary one dies before
// the caller can read it.
const TourStep& step_titled(std::vector<TourStep>&& steps, const std::string& title) = delete;
} // namespace

TEST_CASE("Tour steps: what each tour shows, in order, and where", "[tour]") {
    using V = std::vector<std::string>;
    using helix::tour::TourPanel;
    const auto steps = build_tour_steps(true);
    V full{"Welcome to HelixScreen",
           "Your printer at a glance",
           "Customize your home screen",
           "A new Print Status screen",
           "Controls",
           "Filament",
           "Load and unload",
           "Your filament system",
           "Advanced",
           "Settings"};
    CHECK(titles(steps) == full);
    full.erase(std::find(full.begin(), full.end(), "Your filament system"));
    const auto without = build_tour_steps(false);
    CHECK(titles(without) == full);
    // A 1.0 upgrader sees only what is new, and nothing is new on the current version.
    CHECK(titles(build_tour_steps(true, 1)) == V{"New in 1.1", "Customize your home screen",
                                                 "A new Print Status screen", "Load and unload",
                                                 "Your filament system"});
    CHECK(titles(build_tour_steps(false, 1)) == V{"New in 1.1", "Customize your home screen",
                                                  "A new Print Status screen", "Load and unload"});
    CHECK(build_tour_steps(true, helix::tour::kTourVersion).empty());

    const struct {
        const char* title;
        const char* target;
        const char* fallback;
        TourPanel panel;
    } rows[] = {
        {"Welcome to HelixScreen", "", "", TourPanel::Home},
        {"Your printer at a glance", "ams", "print_status", TourPanel::Home},
        {"Customize your home screen", "fan_stack", "printer_image", TourPanel::Home},
        {"A new Print Status screen", "", "", TourPanel::Home},
        {"Load and unload", "filament_operations_group", "", TourPanel::Filament},
        {"Your filament system", "ams_unit_card", "unit_cards_row", TourPanel::AmsOverlay},
        {"Settings", "nav_btn_settings", "", TourPanel::Home},
    };
    for (const auto& row : rows) {
        INFO(row.title);
        const TourStep& step = step_titled(steps, row.title);
        CHECK(step.target_name == row.target);
        CHECK(step.fallback_target_name == row.fallback);
        CHECK(step.panel == row.panel);
    }
    CHECK(step_titled(without, "Your printer at a glance").target_name == "nozzle_temps");
    CHECK(step_titled(steps, "Load and unload").anchor_hint ==
          helix::tour::TooltipAnchor::LeftNarrowed);
    // Print Status only has content during a print, so the card carries a picture of it.
    CHECK(step_titled(steps, "A new Print Status screen").shows_print_status_preview);
}

TEST_CASE("auto_start_seen_version: only a finished tour counts as seen", "[tour]") {
    CHECK(helix::tour::auto_start_seen_version(false, 1) == 0);
    CHECK(helix::tour::auto_start_seen_version(true, 0) == 0);
    CHECK(helix::tour::auto_start_seen_version(true, 1) == 1);
}

TEST_CASE_METHOD(TourNavFixture, "FirstRunTour: navigating elsewhere cancels and stays there",
                 "[tour]") {
    auto& t = FirstRunTour::instance();
    t.start();
    REQUIRE(t.is_running());

    nav.set_active(helix::PanelId::Controls);
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(50);

    CHECK_FALSE(t.is_running());
    CHECK(nav.get_active() == helix::PanelId::Controls);
    CHECK(Config::get_instance()->get<bool>("/tour/completed", false));
}

TEST_CASE_METHOD(TourNavFixture, "FirstRunTour: steps open their panel, skip returns Home",
                 "[tour]") {
    auto& t = FirstRunTour::instance();
    t.start();
    const auto t_list = titles(build_tour_steps(helix::tour::hardware_has_ams()));
    const auto index = std::find(t_list.begin(), t_list.end(), "Load and unload") - t_list.begin();
    for (auto i = 0; i < index; ++i) {
        REQUIRE(t.is_running());
        CHECK(nav.get_active() == helix::PanelId::Home);
        t.advance();
    }
    REQUIRE(t.is_running());
    CHECK(nav.get_active() == helix::PanelId::Filament);

    t.skip();
    CHECK(nav.get_active() == helix::PanelId::Home);
    CHECK_FALSE(t.is_running());
}

TEST_CASE_METHOD(TourNavFixture, "FirstRunTour: advance past last step finishes", "[tour]") {
    auto& t = FirstRunTour::instance();
    t.start();
    const auto count = build_tour_steps(helix::tour::hardware_has_ams()).size();
    for (std::size_t i = 0; i < count; ++i)
        t.advance();
    REQUIRE(!t.is_running());
    REQUIRE(Config::get_instance()->get<bool>("/tour/completed", false) == true);
}

namespace {
helix::tour::TourStep plain_step(const char* target) {
    helix::tour::TourStep step;
    step.target_name = target;
    step.title_key = "Title";
    step.body_key = "Body";
    return step;
}

lv_obj_t* named_box(const char* name, int x, int width) {
    lv_obj_t* box = lv_obj_create(lv_screen_active());
    lv_obj_set_name(box, name);
    lv_obj_set_pos(box, x, 100);
    lv_obj_set_size(box, width, 80);
    lv_obj_update_layout(box);
    return box;
}

// TourOverlay builds its root as dim, highlight, tooltip, in that order.
lv_obj_t* highlight_of(helix::tour::TourOverlay& overlay) {
    return lv_obj_get_child(overlay.root(), 1);
}
lv_obj_t* tooltip_of(helix::tour::TourOverlay& overlay) {
    return lv_obj_get_child(overlay.root(), 2);
}
} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "TourOverlay: a missing target falls back to the second name",
                 "[tour]") {
    named_box("fallback_target", 40, 200);
    auto with_fallback = plain_step("absent_target");
    with_fallback.fallback_target_name = "fallback_target";
    int nexts = 0, skips = 0;
    helix::tour::TourOverlay overlay(
        {with_fallback, plain_step("absent_target")}, [&] { ++nexts; }, [&] { ++skips; });
    lv_obj_t* card = tooltip_of(overlay);
    auto text = [&](const char* name) {
        return std::string(lv_label_get_text(lv_obj_find_by_name(card, name)));
    };
    lv_obj_t* next = lv_obj_find_by_name(card, "tour_next_btn");
    REQUIRE(next != nullptr);

    overlay.show_step(0);
    CHECK_FALSE(lv_obj_is_hidden(highlight_of(overlay)));
    CHECK(text("tour_title") == "Title");
    CHECK(text("tour_counter") == "1 / 2");
    const std::string first_step_label = lv_label_get_text(ui_button_get_label(next));
    CHECK_FALSE(first_step_label.empty());
    overlay.show_step(1);
    CHECK(lv_obj_is_hidden(highlight_of(overlay)));
    CHECK(text("tour_counter") == "2 / 2");
    const std::string last_step_label = lv_label_get_text(ui_button_get_label(next));
    CHECK_FALSE(last_step_label.empty());
    CHECK(last_step_label != first_step_label);

    // The card's buttons reach the tour's own callbacks.
    lv_obj_send_event(next, LV_EVENT_CLICKED, nullptr);
    lv_obj_send_event(lv_obj_find_by_name(card, "tour_skip_btn"), LV_EVENT_CLICKED, nullptr);
    CHECK((nexts == 1 && skips == 1));
}

TEST_CASE_METHOD(TourNavFixture, "FirstRunTour: a running tour holds back the plugin prompt",
                 "[tour]") {
    CHECK_FALSE(PrintSelectPanel::plugin_screen_state().modal_up);
    auto& t = FirstRunTour::instance();
    t.start();
    REQUIRE(t.is_running());
    CHECK(PrintSelectPanel::plugin_screen_state().modal_up);
    t.skip();
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "FirstRunTour: Calibrate now gets the screen and the tour waits for it",
                 "[tour][wizard][calibration_run]") {
    reset_tour_settings();
    Config::get_instance()->set<bool>("/wizard_completed", false);
    auto& tour = FirstRunTour::instance();
    REQUIRE_FALSE(tour.is_running());

    bool opened = false;
    helix::wizard::complete_then([&opened]() { opened = true; });
    // Every trigger the completion fires: the Home navigation, and a printer
    // that becomes ready meanwhile.
    tour.on_printer_ready();
    process_lvgl(200);
    CHECK(opened);
    CHECK_FALSE(tour.is_running());
    CHECK_FALSE(FirstRunTour::should_auto_start());

    // The run closes: the tour is offered again.
    tour.release_auto_start();
    process_lvgl(50);
    CHECK(tour.is_running());
    tour.skip();
}
