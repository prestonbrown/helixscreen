// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_tap_audit.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/telemetry_manager_test_access.h"
#include "../test_helpers/telemetry_test_fixture.h"
#include "core/breakpoint.h"
#include "panel_widget_size.h"
#include "system/telemetry_manager.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using namespace helix::tap_audit;

namespace {

void noop_cb(lv_event_t*) {}

class TapAuditFixture : public LVGLTestFixture {
  protected:
    TapAuditFixture() {
        lv_obj_set_size(test_screen(), 800, 480);
        lv_obj_set_style_pad_all(test_screen(), 0, 0);
        lv_obj_set_scrollable(test_screen(), false);
    }

    lv_obj_t* place(lv_obj_t* obj, int32_t x, int32_t y, int32_t w, int32_t h) {
        lv_obj_set_pos(obj, x, y);
        lv_obj_set_size(obj, w, h);
        lv_obj_update_layout(test_screen());
        return obj;
    }

    lv_obj_t* button(int32_t x, int32_t y) {
        return place(lv_button_create(test_screen()), x, y, 60, 40);
    }
};

class TapTelemetryFixture : public TapAuditFixture {
  protected:
    TapTelemetryFixture() {
        auto& tm = TelemetryManager::instance();
        TelemetryManagerTestAccess::disable_network(tm);
        indev_ = lv_indev_create();
        lv_indev_set_type(indev_, LV_INDEV_TYPE_POINTER);
        lv_indev_set_display(indev_, lv_obj_get_display(test_screen()));
        // The press tracker is process-wide, and a test that drives the real input
        // path can leave a press unreleased. Release it with telemetry off so it
        // counts nothing and the first tap here starts a fresh press.
        tm.set_enabled(false);
        on_pointer_sample(indev_, false, {0, 0});
        tm.set_enabled(true);
        tm.notify_panel_changed("home");
    }
    ~TapTelemetryFixture() override {
        lv_indev_delete(indev_);
    }

    void tap(lv_point_t at, lv_point_t release_at) {
        on_pointer_sample(indev_, true, at);
        on_pointer_sample(indev_, true, release_at);
        on_pointer_sample(indev_, false, release_at);
    }
    void tap(lv_point_t at) {
        tap(at, at);
    }

    json panel_usage() {
        auto& tm = TelemetryManager::instance();
        tm.record_panel_usage();
        for (const auto& e : tm.get_queue_snapshot()) {
            if (e.value("event", "") == "panel_usage") {
                return e;
            }
        }
        return json::object();
    }

    TelemetryTestFixture telemetry_;
    lv_indev_t* indev_ = nullptr;
};

} // namespace

TEST_CASE("Tap audit: only a static ui_xml name is a control name", "[telemetry][tap_audit]") {
    CHECK(is_static_xml_name("back_button"));
    CHECK(is_static_xml_name("abort_estop_btn"));
    CHECK_FALSE(is_static_xml_name("living_room_voron"));
    CHECK_FALSE(is_static_xml_name("back_button2"));
    CHECK_FALSE(is_static_xml_name(""));
}

TEST_CASE("Tap audit: a miss distance falls in its dp range", "[telemetry][tap_audit]") {
    CHECK(std::string(distance_bucket(0)) == "0-8");
    CHECK(std::string(distance_bucket(7)) == "0-8");
    CHECK(std::string(distance_bucket(8)) == "8-24");
    CHECK(std::string(distance_bucket(23)) == "8-24");
    CHECK(std::string(distance_bucket(24)) == "24-48");
    CHECK(std::string(distance_bucket(47)) == "24-48");
    CHECK(std::string(distance_bucket(48)) == "48+");
    CHECK(std::string(distance_bucket(std::nullopt)) == "none");
}

TEST_CASE_METHOD(TapAuditFixture, "Tap audit: the layout key names the breakpoint and the scale",
                 "[telemetry][tap_audit]") {
    const std::string bp = helix::breakpoint_name(helix::widget_size::current_breakpoint());
    CHECK(layout_key(std::nullopt) == bp + ":auto");
    CHECK(layout_key(125) == bp + ":130");
    CHECK(layout_key(84) == bp + ":80");
}

TEST_CASE_METHOD(TapAuditFixture, "Tap audit: a control is named by its nearest static name",
                 "[telemetry][tap_audit]") {
    lv_obj_t* row = lv_obj_create(test_screen());
    lv_obj_set_name(row, "back_button");
    lv_obj_t* inner = lv_obj_create(row);
    CHECK(control_key(inner) == "back_button");

    // A runtime name can hold user text: never reported, even over a static parent name.
    lv_obj_set_name(inner, "living_room_voron");
    CHECK(control_key(inner) == "other");
    CHECK(control_key(lv_obj_create(test_screen())) == "other");
}

TEST_CASE_METHOD(TapAuditFixture, "Tap audit: a tap is a hit, a disabled tap or a miss",
                 "[telemetry][tap_audit]") {
    lv_obj_t* live = button(100, 100);
    lv_obj_t* off = button(300, 100);
    lv_obj_add_state(off, LV_STATE_DISABLED);
    lv_obj_t* with_cb = place(lv_obj_create(test_screen()), 500, 100, 60, 40);
    lv_obj_add_event_cb(with_cb, noop_cb, LV_EVENT_CLICKED, nullptr);
    lv_obj_t* drawn_only = place(lv_obj_create(test_screen()), 500, 300, 60, 40);
    lv_obj_add_event_cb(drawn_only, noop_cb, LV_EVENT_DRAW_MAIN, nullptr);

    auto at = [&](int32_t x, int32_t y) { return classify(lv_obj_get_display(live), {x, y}); };
    CHECK(at(110, 110).kind == TapKind::Hit);
    CHECK(at(310, 110).kind == TapKind::Disabled);
    CHECK(at(310, 110).target == off);
    CHECK(at(510, 110).kind == TapKind::Hit);
    CHECK(at(510, 310).kind == TapKind::Miss);

    // A label inside a button bubbles its tap to the button.
    lv_obj_t* label = lv_label_create(live);
    lv_obj_set_clickable(label, true);
    lv_obj_set_event_bubble(label, true);
    lv_obj_update_layout(test_screen());
    CHECK(reacts_to_tap(label));
    lv_obj_set_event_bubble(label, false);
    CHECK_FALSE(reacts_to_tap(label));
}

TEST_CASE_METHOD(TapAuditFixture, "Tap audit: a miss measures to the nearest reachable control",
                 "[telemetry][tap_audit]") {
    const lv_point_t tap_point{400, 110};
    button(tap_point.x + lv_dpx(30), 100);
    auto miss = classify(lv_obj_get_display(test_screen()), tap_point);
    REQUIRE(miss.kind == TapKind::Miss);
    CHECK(std::string(distance_bucket(miss.nearest_dp)) == "24-48");

    // A nearer button under a cover is not reachable, so the farther one still counts.
    button(tap_point.x - lv_dpx(4) - 60, 100);
    place(lv_obj_create(test_screen()), tap_point.x - lv_dpx(4) - 70, 90, 70, 60);
    miss = classify(lv_obj_get_display(test_screen()), tap_point);
    REQUIRE(miss.kind == TapKind::Miss);
    CHECK(std::string(distance_bucket(miss.nearest_dp)) == "24-48");
}

TEST_CASE_METHOD(TapAuditFixture, "Tap audit: a miss with no reachable control is 'none'",
                 "[telemetry][tap_audit]") {
    auto miss = classify(lv_obj_get_display(test_screen()), {400, 240});
    REQUIRE(miss.kind == TapKind::Miss);
    CHECK_FALSE(miss.nearest_dp.has_value());
}

TEST_CASE_METHOD(TapTelemetryFixture,
                 "Tap audit: short taps count; disabled taps and misses are keyed",
                 "[telemetry][tap_audit][panel_usage]") {
    lv_obj_t* off = button(300, 100);
    lv_obj_set_name(off, "back_button");
    lv_obj_add_state(off, LV_STATE_DISABLED);
    button(100, 100);

    tap({310, 110});             // disabled
    tap({110, 110});             // hit
    tap({700, 400});             // miss
    tap({110, 110}, {110, 300}); // a drag: not a tap

    const json usage = panel_usage();
    REQUIRE(usage.contains("tap_count"));
    CHECK(usage["tap_count"] == 3);
    CHECK(usage["disabled_taps"] == json{{"home:back_button", 1}});
    REQUIRE(usage["touch_misses"].size() == 1);
    const std::string key = usage["touch_misses"].begin().key();
    CHECK(key.substr(key.rfind(':') + 1) == "48+");
}

TEST_CASE_METHOD(TapTelemetryFixture, "Tap audit: nothing is counted with telemetry off",
                 "[telemetry][tap_audit][panel_usage]") {
    lv_obj_t* off = button(300, 100);
    lv_obj_add_state(off, LV_STATE_DISABLED);
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(false);
    tap({310, 110});
    tm.notify_tap();
    tm.notify_disabled_tap("back_button");
    tm.notify_touch_miss("medium:auto:0-8");
    tm.set_enabled(true);
    const json usage = panel_usage();
    CHECK(usage.value("tap_count", -1) == 0);
    CHECK(usage["disabled_taps"].empty());
    CHECK(usage["touch_misses"].empty());
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Tap audit: a recovered window keeps only well-formed tap keys",
                 "[telemetry][tap_audit][snapshot]") {
    auto& tm = TelemetryManager::instance();
    TelemetryManagerTestAccess::disable_network(tm);
    tm.set_enabled(true);
    TelemetryManagerTestAccess::simulate_unclean_exit(tm);
    const json usage = {
        {"session_duration_sec", 60},
        {"disabled_taps", {{"home:back_button", 2}, {"home:Living Room", 1}, {"home", 1}}},
        {"touch_misses",
         {{"medium:auto:0-8", 3},
          {"medium:130:48+", 1},
          {"medium:auto:7cm", 1},
          {"huge:auto:0-8", 1},
          {"medium:1300:none", 1}}}};
    write_file("telemetry_snapshot.json", json{{"boot_id", "oldboot0"},
                                               {"snapshot_seq", 1},
                                               {"app_version", "1.2.0"},
                                               {"persisted_at", "2026-12-01T00:00:00Z"},
                                               {"panel_usage", usage}}
                                              .dump());
    tm.init(temp_dir().string());

    json recovered;
    for (const auto& e : tm.get_queue_snapshot()) {
        if (e.value("event", "") == "panel_usage" && e.value("boot_id", "") == "oldboot0") {
            recovered = e;
        }
    }
    REQUIRE(recovered.contains("disabled_taps"));
    CHECK(recovered["disabled_taps"] == json{{"home:back_button", 2}});
    CHECK(recovered["touch_misses"] == json{{"medium:auto:0-8", 3}, {"medium:130:48+", 1}});
}
