// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Plugin constants ride the theme's px breakpoint ladder: a _small/_medium/_large
// triplet resolves to the display's tier, with the app's fallbacks, and every
// one of the plugin's components can use it.

#if HELIX_HAS_PLUGINS

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/plugin_host_test_support.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "theme_manager.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix::plugin;
using helix::PxTierTables;
using helix::theme_manager_pick_px_tier;
using namespace helix::plugin::test;

namespace {

PxTierTables triplet(const std::string& base) {
    PxTierTables t;
    t.small[base] = "10";
    t.medium[base] = "20";
    t.large[base] = "30";
    return t;
}

std::string const_value(const char* name) {
    const char* v = lv_xml_get_const(nullptr, name);
    return v ? v : "";
}

} // namespace

TEST_CASE("pick_px_tier: optional tiers fall back to the triplet", "[plugin][consts]") {
    PxTierTables t = triplet("ab__w");
    CHECK(theme_manager_pick_px_tier(t, "ab__w", "_micro") == "10");
    CHECK(theme_manager_pick_px_tier(t, "ab__w", "_tiny") == "10");
    CHECK(theme_manager_pick_px_tier(t, "ab__w", "_medium") == "20");
    CHECK(theme_manager_pick_px_tier(t, "ab__w", "_xlarge") == "30");
    CHECK(theme_manager_pick_px_tier(t, "ab__w", "_xxlarge") == "30");
    t.tiny["ab__w"] = "5";
    t.xlarge["ab__w"] = "40";
    CHECK(theme_manager_pick_px_tier(t, "ab__w", "_micro") == "5");
    CHECK(theme_manager_pick_px_tier(t, "ab__w", "_xxlarge") == "40");
}

TEST_CASE_METHOD(LVGLUITestFixture, "a plugin's constants resolve in another of its components",
                 "[plugin][consts]") {
    HostRig rig(enabled("consts-demo", {}));
    rig.host->load_from("tests/fixtures/plugins-consts");
    REQUIRE(rig.info("consts-demo"));
    REQUIRE(rig.info("consts-demo")->status == PluginStatus::Loaded);

    // The 800x480 test display is the _medium tier.
    CHECK(const_value("consts-demo__card_w") == "104");
    CHECK(const_value("consts-demo__gap") == "7");

    lv_obj_t* card =
        static_cast<lv_obj_t*>(lv_xml_create(lv_screen_active(), "consts-demo__card", nullptr));
    REQUIRE(card != nullptr);
    lv_obj_update_layout(card);
    CHECK(lv_obj_get_width(card) == 104);
    CHECK(lv_obj_get_height(card) == 7);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "a partial triplet is a load error naming the constant and tier",
                 "[plugin][consts]") {
    HostRig rig(enabled("consts-bad", {}));
    rig.host->load_from("tests/fixtures/plugins-consts");
    const PluginInfo* info = rig.info("consts-bad");
    REQUIRE(info);
    CHECK(info->status == PluginStatus::Invalid);
    CHECK(info->reason.find("consts-bad__w") != std::string::npos);
    CHECK(info->reason.find("_medium") != std::string::npos);
}

TEST_CASE_METHOD(LVGLUITestFixture, "refresh re-resolves plugin constants on a breakpoint change",
                 "[plugin][consts]") {
    HostRig rig(enabled("consts-demo", {}));
    rig.host->load_from("tests/fixtures/plugins-consts");
    REQUIRE(rig.info("consts-demo")->status == PluginStatus::Loaded);
    const std::string before = const_value("consts-demo__card_w");

    lv_display_t* small = lv_display_create(480, 320);
    rig.host->refresh_layout_constants(small);
    const std::string after = const_value("consts-demo__card_w");
    CHECK(after != before);
    CHECK(after == "102"); // 320 high is the _tiny tier

    rig.host->refresh_layout_constants(lv_display_get_default());
    CHECK(const_value("consts-demo__card_w") == before);
    lv_display_delete(small);
}

TEST_CASE_METHOD(LVGLUITestFixture, "a theme layout refresh runs the registered hooks",
                 "[plugin][consts][theme]") {
    int calls = 0;
    lv_display_t* seen = nullptr;
    const int id = helix::theme_manager_add_layout_refresh_hook([&](lv_display_t* d) {
        ++calls;
        seen = d;
    });
    lv_display_t* display = lv_display_get_default();
    theme_manager_refresh_layout_constants(display);
    CHECK(calls == 1);
    CHECK(seen == display);

    helix::theme_manager_remove_layout_refresh_hook(id);
    theme_manager_refresh_layout_constants(display);
    CHECK(calls == 1);
}

#endif // HELIX_HAS_PLUGINS
