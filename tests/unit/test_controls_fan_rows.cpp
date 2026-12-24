// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The secondary fan rows on the Controls cooling card: which fans show and in
// what order, what each row says, the "N additional fans" overflow, and the
// live speed on a row.

#include "../test_helpers/scoped_geometry.h"
#include "controls_panel_fixture.h"
#include "i18n_plural.h"
#include "printer_fan_state.h"
#include "printer_state.h"
#include "system_settings_manager.h"

#include <cstdio>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using nlohmann::json;

namespace {

/// Every label under @p obj, depth first.
void collect_labels(lv_obj_t* obj, std::vector<std::string>& out) {
    if (lv_obj_check_type(obj, &lv_label_class)) {
        const char* txt = lv_label_get_text(obj);
        out.emplace_back(txt ? txt : "");
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(obj); ++i) {
        collect_labels(lv_obj_get_child(obj, static_cast<int32_t>(i)), out);
    }
}

class ControlsFanRowsFixture : public ControlsPanelFixture {
  public:
    lv_obj_t* list() {
        lv_obj_t* l = lv_obj_find_by_name(panel_obj, "secondary_fans_list");
        REQUIRE(l != nullptr);
        return l;
    }

    /// One entry per row, each the row's labels in order.
    std::vector<std::vector<std::string>> rows() {
        std::vector<std::vector<std::string>> out;
        lv_obj_t* l = list();
        for (uint32_t i = 0; i < lv_obj_get_child_count(l); ++i) {
            out.emplace_back();
            collect_labels(lv_obj_get_child(l, static_cast<int32_t>(i)), out.back());
        }
        return out;
    }

    /// The display name PrinterState derived for @p object_name.
    std::string display_name(const std::string& object_name) {
        for (const auto& fan : state().fan_state().get_fans()) {
            if (fan.object_name == object_name) {
                return fan.display_name;
            }
        }
        FAIL("no such fan: " << object_name);
        return {};
    }

    void set_speed(const std::string& object_name, double speed) {
        state().update_from_status(json{{object_name, json{{"speed", speed}}}});
        settle();
    }
};

} // namespace

// Priority: chamber-role fans (a filter or nevermore is the enclosure's air
// handling; so is a temperature_fan), then generic, heater and controller fans.
// The part-cooling "fan" never appears.
TEST_CASE_METHOD(ControlsFanRowsFixture,
                 "Controls fan rows show the two highest-priority secondary fans",
                 "[controls][fans][fan-rows]") {
    struct Row {
        std::vector<std::string> fans;
        const char* first;
        const char* second;
        const char* overflow; // or null
    };
    const Row row = GENERATE(Row{{"fan", "controller_fan board", "heater_fan hotend_fan",
                                  "fan_generic exhaust", "fan_generic chamber_circ"},
                                 "fan_generic chamber_circ",
                                 "fan_generic exhaust",
                                 "2 additional fans"},
                             Row{{"fan", "fan_generic exhaust", "fan_generic nevermore"},
                                 "fan_generic nevermore",
                                 "fan_generic exhaust",
                                 nullptr},
                             Row{{"fan", "heater_fan hotend_fan", "temperature_fan enclosure"},
                                 "temperature_fan enclosure",
                                 "heater_fan hotend_fan",
                                 nullptr});
    CAPTURE(row.first);
    state().fan_state().init_fans(row.fans);
    build_and_activate();

    const auto r = rows();
    REQUIRE(r.size() == (row.overflow ? 3 : 2));
    REQUIRE(r[0].size() == 3);
    CHECK(r[0][0] == display_name(row.first));
    CHECK(r[0][1] == "Off");
    REQUIRE(r[1].size() == 3);
    CHECK(r[1][0] == display_name(row.second));
    if (row.overflow) {
        // The caption, its compact form, the chevron.
        REQUIRE(r[2].size() == 3);
        CHECK(r[2][0] == row.overflow);
    }
}

TEST_CASE_METHOD(ControlsFanRowsFixture, "Controls fan overflow at 480x272 shows only the count",
                 "[controls][fans][fan-rows]") {
    state().fan_state().init_fans({"fan", "fan_generic a", "fan_generic b", "fan_generic c"});
    helix::test::ScopedGeometry micro(480, 272);
    build_and_activate();
    lv_obj_t* row = lv_obj_get_child(list(), -1);
    lv_obj_t* caption = named("more_fans_label", row);
    lv_obj_t* count = named("more_fans_count", row);
    CHECK(lv_obj_is_hidden(caption));
    CHECK_FALSE(lv_obj_is_hidden(count));
    CHECK(std::string(lv_label_get_text(count)) == "+1");
}

TEST_CASE_METHOD(ControlsFanRowsFixture, "Controls fan rows follow a language switch",
                 "[controls][fans][fan-rows][i18n]") {
    state().fan_state().init_fans({"fan", "fan_generic a", "fan_generic b", "fan_generic c"});
    build_and_activate();
    REQUIRE(rows().at(0).at(1) == "Off");

    helix::SystemSettingsManager::instance().set_language("de");
    settle();
    const std::string off = lv_tr("Off");
    REQUIRE(off != "Off");
    char more[64];
    std::snprintf(more, sizeof(more),
                  helix::ui::tr_plural("%d additional fan", "%d additional fans", 1), 1);
    const auto r = rows();
    REQUIRE(r.size() == 3);
    CHECK(r[0][1] == off);
    CHECK(r[2][0] == more);
}

TEST_CASE_METHOD(ControlsFanRowsFixture, "Controls fan row speed follows the fan, no overflow row",
                 "[controls][fans][fan-rows]") {
    state().fan_state().init_fans({"fan", "fan_generic exhaust"});
    build_and_activate();
    REQUIRE(rows().size() == 1);
    CHECK(rows()[0].size() == 3);
    REQUIRE(rows().at(0).at(1) == "Off");

    set_speed("fan_generic exhaust", 0.5);
    CHECK(rows().at(0).at(1) == "50%");

    set_speed("fan_generic exhaust", 0.0);
    CHECK(rows().at(0).at(1) == "Off");
}

TEST_CASE_METHOD(ControlsFanRowsFixture, "Controls fan speed skips a deleted row's label",
                 "[controls][fans][fan-rows]") {
    state().fan_state().init_fans({"fan", "fan_generic exhaust"});
    build_and_activate();
    lv_obj_t* row = lv_obj_get_child(list(), 0);
    REQUIRE(row != nullptr);
    const uint32_t before = lv_obj_get_child_count(list());
    lv_obj_delete(row);
    REQUIRE(lv_obj_get_child_count(list()) == before - 1);

    set_speed("fan_generic exhaust", 0.5);
}

TEST_CASE_METHOD(ControlsFanRowsFixture, "Controls fan rows rebuild when fans are rediscovered",
                 "[controls][fans][fan-rows]") {
    state().fan_state().init_fans({"fan", "fan_generic exhaust"});
    build_and_activate();
    REQUIRE(rows().size() == 1);

    state().fan_state().init_fans({"fan", "fan_generic exhaust", "fan_generic filter"});
    settle();
    settle();
    CHECK(rows().size() == 2);

    // A removed fan's speed subject is freed under the row observing it.
    state().fan_state().init_fans({"fan", "fan_generic filter"});
    settle();
    settle();
    REQUIRE(rows().size() == 1);
    set_speed("fan_generic filter", 0.5);
    CHECK(rows().at(0).at(1) == "50%");
    state().fan_state().init_fans({"fan"});
    settle();
    settle();
    CHECK(rows().empty());

    // A tap anywhere on the list opens the fan overlay.
    CHECK(lv_obj_is_clickable(list()));
}
