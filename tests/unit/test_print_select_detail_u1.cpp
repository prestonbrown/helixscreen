// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_print_select_detail_u1.cpp
 * @brief The print detail view's filament card on a Snapmaker U1.
 *
 * The U1 is the backend whose mapping is not editable inline yet which has a
 * native remap picker: its pre-print send carries the pick, so
 * current_remap_block() is None and a tap on the card reaches the opener.
 */

#include "ui_print_select_detail_view.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/print_select_detail_callbacks.h"
#include "../test_helpers/scoped_cache_dir.h"
#include "../test_helpers/u1_wire.h"
#include "ams_remap.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "printer_state.h"
#include "printer_versions_state.h"
#include "tools_used_cache.h"

#include <ctime>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

/// The detail view created over a real U1, closed on the way out even when a
/// REQUIRE fails, so no section leaves the overlay pushed for the next one.
struct U1DetailFixture : LVGLUITestFixture {
    static constexpr size_t kSize = 2468;
    static constexpr time_t kMtime = 1357;

    helix::test::ScopedCacheDir guard;
    helix::test::ScopedU1Ams ams;
    helix::ui::PrintSelectDetailView view;
    lv_obj_t* root = nullptr;

    U1DetailFixture() {
        helix::test::register_detail_callbacks();
        view.init_subjects();
        view.set_analysis_dependencies(nullptr, &get_printer_state());
        root = view.create(test_screen());
        REQUIRE(root != nullptr);
        auto& warmer = helix::tools_used_cache();
        warmer.store("sub/two_tools.gcode", {kSize, kMtime}, {0, 1});
        warmer.store("sub/no_palette.gcode", {kSize, kMtime}, {0});
    }
    ~U1DetailFixture() override {
        view.hide();
        helix::ui::UpdateQueue::instance().drain();
        lv_timer_handler(); // the close callback runs on the next tick
    }

    void show_two_tools() {
        view.show("two_tools.gcode", "sub", "PLA", {"#FF0000", "#00FF00"}, {"PLA", "PETG"}, kSize,
                  kMtime);
    }

    static int subject(const char* name) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, name);
        REQUIRE(s != nullptr);
        return lv_subject_get_int(s);
    }
};

} // namespace

TEST_CASE_METHOD(U1DetailFixture, "The tap chevron on a U1 tracks the card",
                 "[print_select][detail_view][subjects][remap][snapmaker]") {
    REQUIRE(ams.backend().get_remap_strategy() == helix::AmsBackend::RemapStrategy::PrePrintSend);

    SECTION("card shown on a backend with a picker: chevron lit") {
        // The known positive: without it the zeros below could be a subject
        // nothing ever sets.
        show_two_tools();

        CHECK(subject("filament_mapping_visible") == 1);
        CHECK(subject("color_card_remappable") == 1);
        CHECK(lv_obj_find_by_name(root, "filament_chip_0") != nullptr);
    }

    SECTION("card hidden on that same backend: chevron dark") {
        // Same backend, same picker - only the card is gone, because an empty
        // palette leaves the card with no tool to map. The chevron must follow
        // the card, not the backend.
        view.show("no_palette.gcode", "sub", "PLA", {}, {}, kSize, kMtime);

        CHECK(subject("filament_mapping_visible") == 0);
        CHECK(subject("color_card_remappable") == 0);
        CHECK(lv_obj_find_by_name(root, "filament_chip_0") == nullptr);
    }

    SECTION("a firmware-table remap is never warned that the job file gets rewritten") {
        // The degraded-history advisory only makes sense for a GcodeRewrite
        // remap, which prints a modified copy and needs the plugin to put the
        // original name back. The U1 routes in firmware and never touches the
        // file, so an old Moonraker costs it nothing.
        lv_subject_t* degraded =
            get_printer_state().versions_state().get_moonraker_history_degraded_subject();
        lv_subject_set_int(degraded, 1);
        show_two_tools();

        CHECK(view.current_remap_block() == helix::printer::RemapBlock::None);
        CHECK(subject("color_card_remappable") == 1);
        CHECK(subject("color_card_remap_help_visible") == 0);

        lv_subject_set_int(degraded, 0);
    }
}

// One tap, one picker. The card inherits FilamentMappingCard::create()'s CLICKED
// handler; LVGL fires every matching handler, so a second one on this widget
// would open the picker over itself.
TEST_CASE_METHOD(U1DetailFixture, "A tap on the filament card opens the remap picker once",
                 "[print_select][detail_view][remap][snapmaker]") {
    int opens = 0;
    view.set_on_remap_requested([&opens]() { ++opens; });
    show_two_tools();

    lv_obj_t* const card = lv_obj_find_by_name(root, "filament_mapping_card");
    REQUIRE(card != nullptr);
    // The card is on screen and says it can be tapped - otherwise a count of 1
    // below could mean "one handler" or "the guard swallowed the second".
    REQUIRE(subject("color_card_remappable") == 1);

    lv_obj_send_event(card, LV_EVENT_CLICKED, nullptr);
    CHECK(opens == 1);
}
