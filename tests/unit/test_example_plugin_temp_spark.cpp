// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_HAS_PLUGINS

#include "ui_nav_manager.h"

#include "../test_fixtures.h"
#include "../test_helpers/plugin_host_test_support.h"
#include "display_settings_manager.h"
#include "panel_widget_registry.h"
#include "plugin_canvas.h"
#include "plugin_host.h"

#include "../catch_amalgamated.hpp"

using namespace helix::plugin;
using namespace helix::plugin::test;

namespace {

/// App subjects (the heater fields the plugin watches) plus a seeded
/// NavigationManager, so one fixture covers the subject cases and the overlay case.
class TempSparkFx : public XMLTestFixture {
  public:
    std::array<lv_obj_t*, kUiPanelCount> panels{};
    lv_obj_t* tile = nullptr;

    TempSparkFx() {
        DisplaySettingsManager::instance().set_animations_enabled(false);
        for (auto& p : panels)
            p = lv_obj_create(lv_screen_active());
        NavigationManager::instance().set_panels(panels.data());
    }
    ~TempSparkFx() override {
        if (tile)
            lv_obj_delete(tile);
        drain();
        process_lvgl(100); // deferred overlay deletes
        DisplaySettingsManager::instance().set_animations_enabled(true);
    }

    /// The home tile at its 2x1 size, laid out and drained: the spark canvas
    /// reports its content size and the plugin redraws for it.
    lv_obj_t* make_tile() {
        tile =
            static_cast<lv_obj_t*>(lv_xml_create(lv_screen_active(), "temp-spark__tile", nullptr));
        REQUIRE(tile);
        lv_obj_set_size(tile, 400, 200);
        lv_obj_update_layout(tile);
        drain();
        return tile;
    }
};

/// The enabled block plus a 1 s sample interval, so a timer tick is one wait_ms away.
json spark_block() {
    json block = enabled("temp-spark", {});
    block["settings"]["temp-spark"] = {
        {"heater", "extruder"}, {"interval_s", 1}, {"show_target", true}};
    return block;
}

/// A store payload with one heater whose temperatures count from `from`.
json store_series(const std::string& heater, double from) {
    std::vector<double> temps;
    for (int i = 0; i < 30; ++i)
        temps.push_back(from + i);
    return json{{heater, {{"temperatures", temps}}}};
}

std::string text_subject(const char* name) {
    return lv_subject_get_string(lv_xml_get_subject(nullptr, name));
}

void set_deci(const char* subject, int deci) {
    lv_subject_set_int(lv_xml_get_subject(nullptr, subject), deci);
}

/// Answers the call requests since `next`, in order, with `value`.
void answer_calls(HostRig& rig, size_t& next, const json& value) {
    while (next < rig.fake.requests.size()) {
        auto& r = rig.fake.requests[next++];
        if (r.kind == "call")
            r.reply(RpcResult{true, value, {}});
    }
    drain();
}

} // namespace

TEST_CASE_METHOD(TempSparkFx, "temp-spark backfills the window from the store",
                 "[plugin][example]") {
    set_deci("extruder_target", 2000);
    HostRig rig(spark_block());
    rig.host->load_from("examples/plugins");
    make_tile(); // the spark canvas knows its size before the window arrives
    REQUIRE(rig.fake.requests.size() == 1);
    CHECK(rig.fake.requests[0].a == "server.temperature_store");
    size_t next = 0;
    answer_calls(rig, next, store_series("extruder", 25.0));

    const DisplayList* spark = canvas_committed("temp-spark__spark");
    REQUIRE(spark);
    bool line = false;
    for (const CanvasPrim& p : spark->prims) {
        line = line || (p.op == CanvasOp::Polyline && p.count == 30);
    }
    CHECK(line);
    CHECK(text_subject("temp-spark__value") == "54");
    CHECK(text_subject("temp-spark__target_beside") == "/ 200");
    CHECK(text_subject("temp-spark__min_text") == "25°");
    CHECK(text_subject("temp-spark__max_text") == "54°");
    CHECK(text_subject("temp-spark__avg_text") == "40°"); // mean of 25..54
    CHECK(text_subject("temp-spark__target_text") == "200°");
}

TEST_CASE_METHOD(TempSparkFx, "the tile event opens the detail overlay until unload",
                 "[plugin][example]") {
    HostRig rig(spark_block());
    rig.host->load_from("examples/plugins");
    size_t next = 0;
    answer_calls(rig, next, store_series("extruder", 25.0));
    // The detail view extends overlay_panel, whose header is a header_bar; an
    // unregistered dependency silently vanishes from the tree in tests.
    REQUIRE(register_component("header_bar"));

    rig.host->dispatch_event("temp-spark__open");
    drain();
    CHECK(NavigationManager::instance().has_open_overlays());
    CHECK(rig.host->overlays().open_count("temp-spark") == 1);

    // The overlay's title arrives as the creation attr overlay() passes; a
    // header's title_subject retitles only on change, and the heater label
    // never changes after load. The header uppercases what it shows.
    lv_obj_t* title = lv_obj_find_by_name(lv_screen_active(), "header_title");
    REQUIRE(title);
    CHECK(std::string(lv_label_get_text(title)) == "EXTRUDER");

    rig.host->disable("temp-spark");
    drain(); // close_all queues go_back; its body runs on the next queue pass
    process_lvgl(500);
    CHECK_FALSE(NavigationManager::instance().has_open_overlays());
    CHECK(rig.host->overlays().open_count("temp-spark") == 0);
}

#endif // HELIX_HAS_PLUGINS
