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

using namespace helix::plugin::test;

namespace {

std::string const_value(const char* name) {
    const char* v = lv_xml_get_const(nullptr, name);
    return v ? v : "";
}

} // namespace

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

#endif // HELIX_HAS_PLUGINS
