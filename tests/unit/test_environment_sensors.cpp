// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_humidity_drop.h"

#include "../lvgl_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/ams_state_test_access.h"
#include "../test_helpers/sensor_manager_test_access.h"
#include "../ui_test_utils.h"
#include "ams_state.h"
#include "config.h"
#include "core/observer_factory.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "hardware_object_table.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "humidity_drop_geometry.h"
#include "humidity_sensor_manager.h"
#include "lane_source_store.h"
#include "load_cell_manager.h"
#include "printer_discovery.h"
#include "settings_manager.h"
#include "theme_manager.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::ui::humidity_drop;

namespace {

struct Pixel {
    uint8_t b, g, r, a;
};

struct Canvas {
    int w, h;
    std::vector<uint8_t> px;
    Canvas(int w_, int h_) : w(w_), h(h_), px(static_cast<size_t>(w_ * h_ * 4), 0xAB) {}
    Pixel at(int x, int y) const {
        const uint8_t* p = &px[static_cast<size_t>((y * w + x) * 4)];
        return {p[0], p[1], p[2], p[3]};
    }
};

// Distinct, saturated colours so a pixel's source is readable from its value.
const DropColors kColors{{255, 0, 0}, {0, 0, 255}, {0, 255, 0}, {255, 255, 255}};

Canvas render(int w, int h, int humidity_x10, float phase = 0.0f) {
    Canvas c(w, h);
    rasterize(c.px.data(), w, h, w * 4, kColors, humidity_x10, phase);
    return c;
}

// A pixel whose dominant channel is green or blue: painted by a wave, not the outline.
bool is_fill(const Pixel& p) {
    return p.a > 128 && (p.g > p.r + 40 || p.b > p.r + 40);
}

int count_fill(const Canvas& c) {
    int n = 0;
    for (int y = 0; y < c.h; ++y)
        for (int x = 0; x < c.w; ++x)
            n += is_fill(c.at(x, y)) ? 1 : 0;
    return n;
}

} // namespace

// Level

namespace {
int brightness(Rgb c) {
    return c.r * 299 + c.g * 587 + c.b * 114;
}
float hue_of(Rgb c) {
    const float r = c.r, g = c.g, b = c.b;
    return std::atan2(std::sqrt(3.0f) * (g - b), 2.0f * r - g - b);
}
} // namespace

TEST_CASE("humidity_drop: every colour derives from the theme's water colour",
          "[humidity_drop][theme]") {
    const Rgb dark_bg{0x1e, 0x1e, 0x22};
    const Rgb light_bg{0xf0, 0xf0, 0xf0};
    for (Rgb water : {Rgb{0x3A, 0x7C, 0xC8}, Rgb{0x1B, 0x3A, 0x5C}, Rgb{0x31, 0x74, 0x8F},
                      Rgb{0x83, 0xA5, 0x98}, Rgb{0x8B, 0xE9, 0xFD}}) {
        for (Rgb bg : {dark_bg, light_bg}) {
            CAPTURE(int(water.r), int(water.g), int(water.b), int(bg.r));
            const DropColors c = water_colors(water, bg);
            // The theme's hue survives.
            CHECK(std::fabs(hue_of(c.front) - hue_of(water)) < 0.2f);
            CHECK(std::fabs(hue_of(c.back) - hue_of(water)) < 0.2f);
            // Lighter wave in front, darker behind, highlight lighter still.
            CHECK(brightness(c.front) > brightness(c.back));
            CHECK(brightness(c.highlight) > brightness(c.front));
            // The outline stands off its background.
            CHECK(std::abs(brightness(c.outline) - brightness(bg)) > 255 * 1000 / 4);
        }
    }
    // A slate theme colour is lifted toward water, not left grey-blue.
    const DropColors slate = water_colors({0x1B, 0x3A, 0x5C}, light_bg);
    const int spread = std::max({slate.front.r, slate.front.g, slate.front.b}) -
                       std::min({slate.front.r, slate.front.g, slate.front.b});
    CHECK(spread > 110);
    // A theme that chose no hue keeps a grey drop.
    const DropColors grey = water_colors({0x80, 0x80, 0x80}, dark_bg);
    CHECK(grey.front.r == grey.front.g);
    CHECK(grey.front.g == grey.front.b);
    // Background decides which tone outlines: light on dark, dark on light.
    CHECK(brightness(water_colors({0x3A, 0x7C, 0xC8}, dark_bg).outline) >
          brightness(water_colors({0x3A, 0x7C, 0xC8}, light_bg).outline));
}

TEST_CASE("humidity_drop: only a drawn, partial fill animates, and only with animations on",
          "[humidity_drop]") {
    CHECK(should_animate(true, true, 500));
    CHECK(should_animate(true, true, 10));
    CHECK_FALSE(should_animate(false, true, 500));
    CHECK_FALSE(should_animate(true, false, 500));
    CHECK_FALSE(should_animate(true, true, 0));
    CHECK_FALSE(should_animate(true, true, 1000));
    CHECK_FALSE(should_animate(true, true, 1200));
    CHECK_FALSE(should_animate(true, true, kUnknown));
}

// Rasterization

TEST_CASE("humidity_drop: 0% and unknown fill nothing; 100% fills the inside", "[humidity_drop]") {
    const int size = 48;
    const DropShape s = fit_drop(size, size);
    CHECK(count_fill(render(size, size, 0)) == 0);
    CHECK(count_fill(render(size, size, kUnknown)) == 0);

    const Canvas full = render(size, size, 1000);
    const Pixel centre = full.at(static_cast<int>(s.cx), static_cast<int>(s.cy));
    CHECK(is_fill(centre));
    const int near_tip_y = static_cast<int>(s.tip_y + stroke_width(s) * 3.0f);
    CHECK(is_fill(full.at(static_cast<int>(s.cx), near_tip_y)));
}

TEST_CASE("humidity_drop: the fill grows with humidity", "[humidity_drop]") {
    const int size = 64;
    const int f15 = count_fill(render(size, size, 150));
    const int f50 = count_fill(render(size, size, 500));
    const int f85 = count_fill(render(size, size, 850));
    const int f100 = count_fill(render(size, size, 1000));
    CHECK(f15 > 0);
    CHECK(f15 < f50);
    CHECK(f50 < f85);
    // Past 85% only the outline-thin tip is left to fill.
    CHECK(f85 <= f100);
    CHECK(count_fill(render(size, size, 750)) < f85);
}

// Widget

TEST_CASE_METHOD(XMLTestFixture, "humidity_drop: a font change resizes it with the icon",
                 "[humidity_drop][widget]") {
    // bind_tile_rung re-faces an icon by its text font; the drop follows the same font.
    helix::ui::register_humidity_drop_widget();
    const char* attrs[] = {"size", "xs", nullptr};
    auto* drop = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "humidity_drop", attrs));
    REQUIRE(drop != nullptr);
    lv_obj_update_layout(test_screen());
    const int32_t small_h = lv_obj_get_height(drop);
    lv_obj_set_style_text_font(drop, &mdi_icons_48, LV_PART_MAIN);
    lv_obj_update_layout(test_screen());
    CHECK(lv_obj_get_height(drop) > small_h);
    CHECK(lv_obj_get_height(drop) == static_cast<int32_t>(lv_font_get_line_height(&mdi_icons_48)));
    lv_obj_delete(drop);
}

TEST_CASE_METHOD(XMLTestFixture, "humidity_drop: explicit width and height win over the font",
                 "[humidity_drop][widget]") {
    helix::ui::register_humidity_drop_widget();
    const char* attrs[] = {"width", "90", "height", "120", "size", "xs", nullptr};
    auto* drop = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "humidity_drop", attrs));
    REQUIRE(drop != nullptr);
    lv_obj_update_layout(test_screen());
    CHECK(lv_obj_get_width(drop) == 90);
    CHECK(lv_obj_get_height(drop) == 120);
    lv_obj_delete(drop);
}

TEST_CASE_METHOD(XMLTestFixture, "humidity_drop: a theme change re-tints the drop",
                 "[humidity_drop][widget][theme]") {
    helix::ui::register_humidity_drop_widget();
    auto& tm = ThemeManager::instance();
    const char* attrs[] = {"size", "lg", nullptr};
    auto* drop = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "humidity_drop", attrs));
    REQUIRE(drop != nullptr);
    helix::ui::humidity_drop_set_value(drop, 1000);
    lv_obj_update_layout(test_screen());
    // The drop's centre pixel, as it draws: red minus blue.
    auto centre_warmth = [drop]() {
        lv_draw_buf_t* snap = lv_snapshot_take(drop, LV_COLOR_FORMAT_ARGB8888);
        REQUIRE(snap != nullptr);
        const uint32_t x = snap->header.w / 2;
        const uint32_t y = snap->header.h * 2 / 3;
        const uint8_t* p = snap->data + y * snap->header.stride + x * 4;
        const int warmth = int(p[2]) - int(p[0]);
        lv_draw_buf_destroy(snap);
        return warmth;
    };

    const DropColors before = helix::ui::humidity_drop_colors();
    const int cool = centre_warmth();
    ThemePalette warm = tm.current_palette();
    warm.info = lv_color_hex(0xC8503A);
    tm.preview_palette(warm);
    const DropColors during = helix::ui::humidity_drop_colors();
    CHECK(during.front.r > during.front.b);
    CHECK((during.front.r != before.front.r || during.front.b != before.front.b));
    // The same drop, redrawn with no restart, now in the warm water.
    CHECK(centre_warmth() > cool + 60);
    tm.cancel_preview();
    CHECK(centre_warmth() == cool);
    lv_obj_delete(drop);
    const DropColors after = helix::ui::humidity_drop_colors();
    CHECK(after.front.r == before.front.r);
    CHECK(after.front.b == before.front.b);
}

using namespace helix;
using namespace helix::sensors;
using json = nlohmann::json;

namespace helix::sensors {
class HumiditySensorManagerTestAccess {
  public:
    static void reset(HumiditySensorManager& obj) {
        SensorManagerTestAccess::reconcile(obj, {});
        std::lock_guard<std::recursive_mutex> lock(obj.mutex());
        obj.humidity_.clear();
        obj.set_sync_mode(true);
        if (obj.subjects_initialized()) {
            lv_subject_set_int(&obj.chamber_humidity_, -1);
        }
    }
};
} // namespace helix::sensors

namespace {

PrinterDiscovery discovery_of(const std::vector<std::string>& objects) {
    PrinterDiscovery hw;
    hw.parse_objects(json(objects));
    return hw;
}

class HumiditySensorTestFixture : public LVGLTestFixture {
  public:
    HumiditySensorTestFixture() {
        mgr().init_subjects();
        HumiditySensorManagerTestAccess::reset(mgr());
    }

    ~HumiditySensorTestFixture() override {
        HumiditySensorManagerTestAccess::reset(mgr());
    }

  protected:
    HumiditySensorManager& mgr() {
        return HumiditySensorManager::instance();
    }

    void discover(const std::vector<std::string>& objects) {
        mgr().discover(discovery_of(objects));
    }

    void discover_test_sensors() {
        discover({"bme280 chamber", "htu21d dryer"});
    }

    void update_sensor_state(const std::string& klipper_name, float humidity, float temperature,
                             float pressure = 0.0f) {
        json status;
        status[klipper_name]["humidity"] = humidity;
        status[klipper_name]["temperature"] = temperature;
        if (pressure > 0.0f) {
            status[klipper_name]["pressure"] = pressure;
        }
        mgr().update_from_status(status);
    }

    SensorEntry entry(const std::string& klipper_name) {
        SensorEntry e;
        REQUIRE(mgr().find(klipper_name, e));
        return e;
    }

    int chamber() {
        return lv_subject_get_int(mgr().get_chamber_humidity_subject());
    }
};

} // namespace

// Status and subject

TEST_CASE_METHOD(HumiditySensorTestFixture, "HumiditySensorManager - chamber humidity subject",
                 "[humidity][state]") {
    SECTION("0 when the CHAMBER sensor has reported nothing yet") {
        discover_test_sensors();
        CHECK(chamber() == 0);
    }

    SECTION("-1 with no sensors") {
        CHECK(chamber() == -1);
    }

    SECTION("Follows the chamber sensor (humidity x 10)") {
        discover_test_sensors();
        update_sensor_state("bme280 chamber", 45.5f, 25.0f, 1013.25f);
        CHECK(chamber() == 455);
        update_sensor_state("bme280 chamber", 52.3f, 25.0f);
        CHECK(chamber() == 523);
    }

    SECTION("The dryer sensor does not move the chamber subject") {
        discover_test_sensors();
        update_sensor_state("htu21d dryer", 20.1f, 55.0f);
        CHECK(chamber() == 0);
    }

    SECTION("-1 when the chamber sensor is disabled") {
        discover_test_sensors();
        update_sensor_state("bme280 chamber", 45.5f, 25.0f);
        mgr().set_enabled("bme280 chamber", false);
        CHECK(chamber() == -1);
        mgr().set_enabled("bme280 chamber", true);
        CHECK(chamber() == 455);
    }

    SECTION("Null fields in a field-restricted update are ignored") {
        discover_test_sensors();
        update_sensor_state("bme280 chamber", 45.5f, 25.0f);
        json status;
        status["bme280 chamber"]["humidity"] = nullptr;
        status["bme280 chamber"]["temperature"] = 26.0f;
        mgr().update_from_status(status);
        CHECK(chamber() == 455);
    }

    SECTION("Status for an unknown sensor or an empty status is ignored") {
        discover_test_sensors();
        update_sensor_state("bme280 chamber", 45.5f, 25.0f);
        update_sensor_state("bme280 other", 99.0f, 25.0f);
        mgr().update_from_status(json::object());
        CHECK(chamber() == 455);
        CHECK(mgr().sensor_count() == 2);
    }

    SECTION("Re-discovery with the chamber sensor gone resets the subject") {
        discover_test_sensors();
        update_sensor_state("bme280 chamber", 45.5f, 25.0f);
        discover({"htu21d dryer"});
        CHECK(chamber() == -1);
    }

    SECTION("A chamber sensor that comes back starts without its old reading") {
        discover_test_sensors();
        update_sensor_state("bme280 chamber", 45.5f, 25.0f);
        discover({"htu21d dryer"});
        discover_test_sensors();
        CHECK(chamber() == 0);
    }
}

// Outside sync mode a status update reaches the subject only through the queue,
// and a deferral queued before deinit_subjects() is dropped.
TEST_CASE_METHOD(HumiditySensorTestFixture, "HumiditySensorManager - status refresh is deferred",
                 "[humidity][lifetime]") {
    discover_test_sensors();
    mgr().set_sync_mode(false);

    update_sensor_state("bme280 chamber", 45.0f, 25.0f);
    CHECK(chamber() == 0);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(chamber() == 450);

    update_sensor_state("bme280 chamber", 50.0f, 25.0f);
    mgr().deinit_subjects();
    helix::ui::UpdateQueue::instance().drain_until_empty();
    mgr().init_subjects();
    mgr().set_sync_mode(true);
    CHECK(chamber() == -1);
}

namespace helix::sensors {
class LoadCellManagerTestAccess {
  public:
    static void reset(LoadCellManager& obj) {
        obj.set_sync_mode(true);
        SensorManagerTestAccess::reconcile(obj, {});
        std::lock_guard<std::recursive_mutex> lock(obj.mutex());
        obj.readings_.clear();
        obj.deinit_subjects();
    }
};
} // namespace helix::sensors

namespace {} // namespace

class LoadCellTestFixture : public LVGLTestFixture {
  public:
    LoadCellTestFixture() {
        LoadCellManagerTestAccess::reset(mgr());

        mgr().init_subjects();

        Config::get_instance()->reset_to_defaults();
        AmsState::instance().clear_external_spool_info();
    }

    ~LoadCellTestFixture() {
        LoadCellManagerTestAccess::reset(mgr());
        AmsState::instance().clear_external_spool_info();
    }

  protected:
    LoadCellManager& mgr() {
        return LoadCellManager::instance();
    }

    // Helper to discover standard test sensors using config keys (how production works)
    void discover_test_sensors() {
        std::vector<std::string> klipper_objects = {"load_cell", "load_cell spool_weight"};
        discover(klipper_objects);
    }

    void discover(const std::vector<std::string>& objects) {
        mgr().discover(discovery_of(objects));
    }

    // Helper to simulate Moonraker status update
    void update_sensor_state(const std::string& klipper_name, float force_g) {
        json status;
        status[klipper_name]["force_g"] = force_g;
        mgr().update_from_status(status);
    }

    // The resolved record, which is what every view reads.
    SlotInfo ams_state_spool_info() {
        const auto info = AmsState::instance().get_external_spool_info();
        REQUIRE(info.has_value());
        return *info;
    }

    bool has_external_spool() {
        return AmsState::instance().get_external_spool_info().has_value();
    }
};

TEST_CASE_METHOD(LoadCellTestFixture,
                 "LoadCellManager - the spool cell's weight is published past 0.5 g down or 1 g up",
                 "[load_cell][state][ams]") {
    discover_test_sensors();
    auto& ams = AmsState::instance();
    ams.init_subjects(false);
    int notifications = 0;
    ObserverGuard guard = helix::ui::observe<int>(
        ams.get_external_spool_color_subject(), &notifications, [](int* n, int) { ++*n; },
        ams.get_subjects_lifetime(), helix::ui::Dispatch::Immediate);
    const auto weight = [this] { return ams_state_spool_info().remaining_weight_g; };
    const auto read = [this](float g) { update_sensor_state("load_cell spool_weight", g); };

    // A cell without the role publishes nothing.
    update_sensor_state("load_cell", 300.0);
    REQUIRE_FALSE(has_external_spool());

    const int before = notifications;
    read(300.0f);
    CHECK(notifications > before);
    CHECK(weight() == 300.0f);

    struct Row {
        float read;
        float published;
    };
    const Row rows[] = {
        {299.6f, 300.0f}, {299.5f, 299.5f}, {300.4f, 299.5f}, {300.5f, 300.5f}, {310.0f, 310.0f}};
    for (const Row& row : rows) {
        INFO("reading " << row.read);
        read(row.read);
        CHECK(weight() == row.published);
    }

    // A frame without a usable force_g keeps the published weight.
    mgr().update_from_status({{"load_cell spool_weight", json::object()}});
    mgr().update_from_status({{"load_cell spool_weight", {{"force_g", nullptr}}}});
    CHECK(weight() == 310.0f);

    // An identical frame does not push again: a planted reading survives it.
    helix::ams::Observation marker(helix::ams::ObservationSource::Metered);
    marker.remaining_weight_g = 12345.0f;
    helix::ams::ingest(helix::ams::kBypassLaneId, marker);
    read(310.0f);
    CHECK(weight() == 12345.0f);

    // A new reading shows over an earlier user edit of the weight.
    ams.clear_external_spool_info(); // drops the planted metered reading
    SlotInfo spool;
    spool.material = "PLA";
    spool.remaining_weight_g = 750.0f;
    helix::AmsStateTestAccess::seed_external_spool(spool);
    REQUIRE(weight() == 750.0f);
    read(290.0f);
    CHECK(weight() == 290.0f);
}

// A reading belongs to the sensor discovery lists; when the cell vanishes its
// reading goes too, so a later printer's cell of the same name starts empty.
TEST_CASE_METHOD(LoadCellTestFixture,
                 "LoadCellManager - a reconnect without the load cell drops its reading",
                 "[load_cell][state]") {
    discover({"load_cell"});
    update_sensor_state("load_cell", 300.0);
    REQUIRE(ams_state_spool_info().remaining_weight_g == 300.0);

    discover({});
    AmsState::instance().clear_external_spool_info();
    discover({"load_cell"});
    CHECK_FALSE(has_external_spool());
}
