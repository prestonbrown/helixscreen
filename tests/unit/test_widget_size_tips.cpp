// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_fonts.h"
#include "ui_modal.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "../test_helpers/scoped_moonraker_api.h"
#include "../ui_test_utils.h"
#include "display_settings_manager.h"
#include "featured_tip.h"
#include "lib/lvgl/src/misc/lv_timer_private.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "panel_widget_manager.h"
#include "panel_widget_size.h"
#include "printer_state.h"
#include "src/ui/panel_widgets/tips_model.h"
#include "src/ui/panel_widgets/tips_widget.h"
#include "tips_manager.h"

#include <algorithm>
#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::widget_size;

namespace {

/// A tips tile beside a mock Moonraker whose database another program on the
/// printer host writes its featured line to.
class FeaturedTipFixture : public LVGLUITestFixture {
  public:
    FeaturedTipFixture()
        : client_(MoonrakerClientMock::PrinterType::VORON_24), api_(client_, get_printer_state()),
          scoped_api_(&api_) {
        // The "Tip:" label's hidden flag binds to a widget subject, as at startup.
        PanelWidgetManager::instance().init_widget_subjects();
    }
    // A featured line holds every tips tile for one rotation; let it pass so
    // the next case starts on the tips.
    ~FeaturedTipFixture() override {
        UITest::advance_ms(61000);
    }

    void post(const std::string& id, const std::string& title) {
        client_.mock_db_set(
            featured_tip::kNamespace, featured_tip::kKey,
            nlohmann::json{{"id", id}, {"title", title}, {"source", "Print Handy"}});
    }

    MoonrakerClientMock client_;
    MoonrakerAPIMock api_;
    ScopedMoonrakerApi scoped_api_;
};

/// The line the tile shows, whole: the label itself may end in an ellipsis.
/// @p inst names the copy by its subject prefix.
std::string shown_text(const std::string& inst = "tips") {
    lv_subject_t* subject = lv_xml_get_subject(nullptr, (inst + "_status_text").c_str());
    REQUIRE(subject != nullptr);
    return lv_subject_get_string(subject);
}

bool tile_shows(const std::string& text, uint32_t budget_ms, const std::string& inst = "tips") {
    return UITest::advance_until([&] { return shown_text(inst) == text; }, budget_ms);
}

/// Height @p label needs for all of its text at its own font and laid-out width.
int32_t full_text_height(lv_obj_t* label, const char* text) {
    lv_point_t size;
    lv_text_get_size(&size, text, lv_obj_get_style_text_font(label, LV_PART_MAIN),
                     lv_obj_get_style_text_letter_space(label, LV_PART_MAIN),
                     lv_obj_get_style_text_line_space(label, LV_PART_MAIN),
                     lv_obj_get_content_width(label), LV_TEXT_FLAG_NONE);
    return size.y;
}

} // namespace

// tips picks its text font from physical width, not colspan, and gives
// its title the height of the tile.
//
// `compact` is the widget's only branch (`on_size_changed` predicate at
// tips_widget.cpp:165), so no isolation is needed beyond the two cases below
// — each contradicts colspan against width_px so a span-reading
// implementation fails instead of passing by coincidence. The predicate
// restyles two objects: the named tip label (`status_text_label`, cached as
// `tip_label_`) and the unnamed "Tip:" prefix label (first child of
// `tip_container`). The help_circle icon (last child) uses
// `theme_manager_get_font("icon_font_md")` unconditionally — not
// size-dependent — so it is left alone per the task brief and not asserted
// here.

TEST_CASE_METHOD(FeaturedTipFixture,
                 "a featured line drops the Tip label and shrinks until it fits, until the tips "
                 "come back",
                 "[widget_size][tips][featured_tip]") {
    PanelWidgetHarness<TipsWidget> h(test_screen(), "tips");
    lv_obj_t* tip_container = h.child("tip_container");
    REQUIRE(tip_container != nullptr);
    lv_obj_t* label = h.child("status_text_label");
    REQUIRE(label != nullptr);
    lv_obj_t* prefix = lv_obj_get_child(tip_container, 0);
    REQUIRE(prefix != label);

    // The one-row tile the 1024x600 home page gives tips, measured with ctl geom.
    const int tile_w = 446;
    const int tile_h = 108;
    REQUIRE(tile_w >= w_wide());
    h.resize(2, 1, tile_w, tile_h);

    const std::string joke =
        "Looking for self intersections with the patience of a tax auditor. I would ask "
        "the vertices to explain, but they all point elsewhere.";
    post("shrinks-to-fit", joke);
    h.widget().on_activate();
    REQUIRE(tile_shows(joke, 2000));
    lv_obj_update_layout(h.root());

    CHECK(lv_obj_is_hidden(prefix));
    CHECK(lv_obj_get_style_text_font(label, LV_PART_MAIN) !=
          theme_manager_get_font("font_heading"));
    // The text needs no more than the tile's height, so no ellipsis.
    CHECK(full_text_height(label, joke.c_str()) <= tile_h);

    // Mixed with the tips, the line holds the tile for one rotation. A grid
    // rebuild after that recycles the tile onto a tip, which gets its label back.
    UITest::advance_ms(61000);
    h.widget().detach_tile();
    h.widget().attach_tile(h.root(), test_screen());
    REQUIRE(UITest::advance_until([&] { return shown_text() != joke; }, 1000));
    UITest::advance_ms(400); // the fade-in
    lv_obj_update_layout(h.root());
    CHECK_FALSE(lv_obj_is_hidden(prefix));
    h.widget().on_deactivate();
}

TEST_CASE_METHOD(FeaturedTipFixture,
                 "two tips tiles share one featured poll and each fit the line to its own box",
                 "[widget_size][tips][featured_tip][multi_instance]") {
    PanelWidgetHarness<TipsWidget> wide(test_screen(), "tips");
    PanelWidgetHarness<TipsWidget> narrow(test_screen(), "tips:2");
    wide.resize(2, 1, 446, 108);
    narrow.resize(2, 1, w_wide() - 1, 108);

    post("two-tiles", "These go to eleven.");
    wide.widget().on_activate();
    narrow.widget().on_activate();
    REQUIRE(tile_shows("These go to eleven.", 2000, "tips"));
    REQUIRE(tile_shows("These go to eleven.", 2000, "tips_2"));
    // Each copy picks its face for its own width: a compact tile never reads in the heading face.
    CHECK(lv_obj_get_style_text_font(wide.child("status_text_label"), LV_PART_MAIN) ==
          theme_manager_get_font("font_heading"));
    CHECK(lv_obj_get_style_text_font(narrow.child("status_text_label"), LV_PART_MAIN) !=
          theme_manager_get_font("font_heading"));

    // The poll runs while any copy is on screen, and stops with the last.
    wide.widget().on_deactivate();
    CHECK(tips_model::polling());
    narrow.widget().on_deactivate();
    CHECK_FALSE(tips_model::polling());
}

TEST_CASE_METHOD(FeaturedTipFixture,
                 "a featured line that arrives during the fade-in shows after it",
                 "[widget_size][tips][featured_tip]") {
    auto& display = DisplaySettingsManager::instance();
    const bool saved_animations = display.get_animations_enabled();
    display.set_animations_enabled(true);
    // Attaching fades the first tip in.
    PanelWidgetHarness<TipsWidget> h(test_screen(), "tips");
    h.resize(2, 1, 446, 108);
    lv_obj_t* label = h.child("status_text_label");
    REQUIRE(label != nullptr);
    UITest::advance_ms(350); // past the fade-out: the first tip is fading in
    REQUIRE(lv_obj_get_style_opa(label, LV_PART_MAIN) < LV_OPA_COVER);

    post("during-fade-in", "These go to eleven.");
    h.widget().on_activate();
    CHECK(tile_shows("These go to eleven.", 1000));
    // Faded in, it wears the featured face like an instant one does.
    lv_obj_t* prefix = lv_obj_get_child(h.child("tip_container"), 0);
    REQUIRE(prefix != label);
    CHECK(lv_obj_is_hidden(prefix));

    h.widget().on_deactivate();
    display.set_animations_enabled(saved_animations);
}

TEST_CASE_METHOD(FeaturedTipFixture, "tapping a featured line titles its dialog with the source",
                 "[widget_size][tips][featured_tip]") {
    PanelWidgetHarness<TipsWidget> h(test_screen(), "tips");
    h.resize(2, 1, 446, 108);
    post("tap-for-source", "Measure twice, slice once.");
    h.widget().on_activate();
    REQUIRE(tile_shows("Measure twice, slice once.", 2000));

    lv_obj_send_event(h.child("tip_container"), LV_EVENT_CLICKED, nullptr);
    UITest::advance_ms(50);
    lv_obj_t* dialog = Modal::get_top();
    REQUIRE(dialog != nullptr);
    lv_obj_t* title = lv_obj_find_by_name(dialog, "dialog_title");
    REQUIRE(title != nullptr);
    CHECK(std::string(lv_label_get_text(title)) == "Print Handy");
    Modal::hide(dialog);
    h.widget().on_deactivate();
}

TEST_CASE_METHOD(FeaturedTipFixture,
                 "a detached tips tile keeps no timer and drops a featured reply in flight",
                 "[widget_size][tips][featured_tip]") {
    PanelWidgetHarness<TipsWidget> h(test_screen(), "tips");
    // A cancelled timer keeps its node until LVGL reaps it, with no callback.
    auto live_timers = []() {
        int n = 0;
        for (lv_timer_t* t = lv_timer_get_next(nullptr); t; t = lv_timer_get_next(t)) {
            n += t->timer_cb != nullptr ? 1 : 0;
        }
        return n;
    };
    const int before = live_timers();
    post("in-flight-at-detach", "Nobody is watching this tile.");
    h.widget().on_activate(); // polls at once; the mock answers on its own thread
    REQUIRE(live_timers() > before);

    h.widget().detach_tile();
    CHECK(live_timers() == before);
    UITest::wait_ms(300);
    CHECK(shown_text() != "Nobody is watching this tile.");

    h.widget().attach_tile(h.root(), test_screen());
    h.widget().on_deactivate();
}

// PID-unique paths keep parallel test shards apart.
class TipsManagerTestFixture {
  protected:
    const std::string test_tips_file =
        "/tmp/test_printing_tips_" + std::to_string(getpid()) + ".json";

  public:
    TipsManagerTestFixture() {
        write(R"({"version": "1.0.0-test", "categories": {
            "first": {"name": "First", "tips": [
                {"id": "tip-001", "title": "Test Tip 1", "content": "One"}]},
            "second": {"name": "Second", "tips": [
                {"id": "tip-002", "title": "Test Tip 2", "content": "Two"}]}}})");
    }
    // The file is removed however a case ends.
    ~TipsManagerTestFixture() {
        remove(test_tips_file.c_str());
    }

  protected:
    void write(const char* json) {
        std::ofstream(test_tips_file) << json;
    }
};

TEST_CASE_METHOD(TipsManagerTestFixture, "TipsManager: init() takes a tips database or refuses it",
                 "[ui][init]") {
    TipsManager* mgr = TipsManager::get_instance();
    REQUIRE(mgr->init(test_tips_file));
    REQUIRE(mgr->get_total_tips() == 2);
    REQUIRE(mgr->get_version() == "1.0.0-test");
    auto titles = mgr->get_all_titles();
    std::sort(titles.begin(), titles.end());
    CHECK(titles == std::vector<std::string>{"Test Tip 1", "Test Tip 2"});

    // FIXED_TMP_OK: read-only input: the file does not exist
    CHECK_FALSE(mgr->init("/tmp/nonexistent_tips.json"));
    write(R"({"invalid": "json", "missing": ["categories"]})");
    CHECK_FALSE(mgr->init(test_tips_file));
    write(R"({"version": "1.0.0", "categories": {}})");
    REQUIRE(mgr->init(test_tips_file));
    CHECK(mgr->get_total_tips() == 0);
}

TEST_CASE_METHOD(TipsManagerTestFixture,
                 "TipsManager: get_random_unique_tip() resets after exhaustion", "[ui][unique]") {
    TipsManager* mgr = TipsManager::get_instance();
    REQUIRE(mgr->init(test_tips_file));

    const std::string first = mgr->get_random_unique_tip().id;
    const std::string second = mgr->get_random_unique_tip().id;
    REQUIRE_FALSE(first.empty());
    REQUIRE_FALSE(second.empty());
    CHECK(first != second);
    // Every tip shown: the next call starts over.
    CHECK_FALSE(mgr->get_random_unique_tip().id.empty());
}
