// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_toolhead_view.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/config_test_access.h"
#include "baked_art.h"
#include "config.h"
#include "settings_manager.h"
#include "toolhead_art.h"
#include "toolhead_style.h"
#include "unit_colors.h"

#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::ui;

namespace {

struct Canvas {
    lv_draw_buf_t* buf;
    lv_obj_t* obj;
    explicit Canvas(lv_obj_t* parent) {
        buf = lv_draw_buf_create(300, 300, LV_COLOR_FORMAT_ARGB8888, 0);
        obj = lv_canvas_create(parent);
        lv_canvas_set_draw_buf(obj, buf);
    }
    ~Canvas() {
        lv_obj_delete(obj);
        lv_draw_buf_destroy(buf);
    }
    bool draw(ToolheadStyle style, std::optional<lv_color_t> filament, int32_t scale,
              const UnitColors& colors = {}) {
        lv_canvas_fill_bg(obj, lv_color_black(), LV_OPA_TRANSP);
        lv_layer_t layer;
        lv_canvas_init_layer(obj, &layer);
        const bool drawn =
            draw_toolhead_art(&layer, style, 150, 150, filament, scale, LV_OPA_COVER, colors);
        lv_canvas_finish_layer(obj, &layer);
        return drawn;
    }
    const uint8_t* at(int32_t x, int32_t y) const {
        return buf->data + y * buf->header.stride + x * 4;
    }
    std::vector<uint8_t> pixels() const {
        std::vector<uint8_t> out;
        for (int32_t y = 0; y < 300; ++y)
            out.insert(out.end(), at(0, y), at(0, y) + 300 * 4);
        return out;
    }
};

/// One printer in the config, put back as it was on the way out.
class OnePrinterConfig {
  public:
    OnePrinterConfig() : cfg_(Config::get_instance()) {
        saved_data_ = ConfigTestAccess::data(*cfg_);
        saved_active_ = ConfigTestAccess::active_printer_id(*cfg_);
        setup_printer_data(*cfg_, json::object());
    }
    ~OnePrinterConfig() {
        ConfigTestAccess::data(*cfg_) = saved_data_;
        ConfigTestAccess::active_printer_id(*cfg_) = saved_active_;
    }

  private:
    Config* cfg_;
    json saved_data_;
    std::string saved_active_;
};

} // namespace

TEST_CASE("toolhead art: a head's colors are saved per extruder", "[toolhead-art]") {
    OnePrinterConfig config;
    auto& settings = SettingsManager::instance();
    UnitColors colors;
    colors.main = 0x1C1C1C;
    colors.accent = 0xD7262E;
    settings.set_toolhead_colors("extruder1", colors);
    CHECK(settings.get_toolhead_colors("extruder1") == colors);
    CHECK(settings.get_toolhead_colors("extruder").empty());
    CHECK(Config::get_instance()->get<json>("/printers/default/appearance/toolhead_colors") ==
          json{{"extruder1", {{"main", "#1C1C1C"}, {"accent", "#D7262E"}}}});

    settings.set_toolhead_colors("extruder1", UnitColors{});
    CHECK(settings.get_toolhead_colors("extruder1").empty());
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "toolhead art: redraws reuse one composed image, a stock head ignores colors",
                 "[toolhead-art]") {
    OnePrinterConfig config;
    const ToolheadStyle style = ToolheadStyle::BAMBU;
    const ToolheadArt* art = toolhead_art_for(style);
    REQUIRE(art != nullptr);
    REQUIRE(art->color_regions == 0);
    const UnitColors picked{0x00ff00, 0x0000ff, 0xff00ff};
    SettingsManager::instance().set_toolhead_colors("extruder", picked);
    CHECK(toolhead_colors_for(style).empty());

    Canvas c(test_screen());
    const lv_color_t red = lv_color_hex(0xff0000);
    REQUIRE(c.draw(style, red, 13));
    const std::vector<uint8_t> baked = c.pixels();
    const unsigned builds = toolhead_art_build_count();
    REQUIRE(c.draw(style, red, 13));
    REQUIRE(c.draw(style, red, 13, picked));
    CHECK(toolhead_art_build_count() == builds);
    CHECK(c.pixels() == baked);

    REQUIRE(c.draw(style, lv_color_hex(0x00ff00), 13));
    CHECK(toolhead_art_build_count() == builds + 1);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "toolhead art: a printed head fills its regions with the picked colors",
                 "[toolhead-art]") {
    OnePrinterConfig config;
    const ToolheadStyle style = ToolheadStyle::STEALTHBURNER;
    const ToolheadArt* art = toolhead_art_for(style);
    REQUIRE(art != nullptr);
    REQUIRE(unit_color_region_drawn(art->color_regions, UnitColorRegion::Accent));
    const UnitColors picked{std::nullopt, 0x2040ff, std::nullopt};
    SettingsManager::instance().set_toolhead_colors("extruder", picked);
    CHECK(toolhead_colors_for(style) == picked);

    Canvas c(test_screen());
    const auto count = [&c](auto&& match) {
        int n = 0;
        for (int32_t y = 0; y < 300; ++y)
            for (int32_t x = 0; x < 300; ++x)
                n += c.at(x, y)[3] > 200 && match(c.at(x, y)) ? 1 : 0;
        return n;
    };
    const auto blue = [](const uint8_t* p) { return p[0] > 140 && p[1] < 90 && p[2] < 60; };
    const auto red = [](const uint8_t* p) { return p[2] > 140 && p[1] < 80 && p[0] < 80; };
    // Both tiers: the path tier at the smaller scale, the full one at the larger.
    for (int32_t scale : {7, 16}) {
        INFO("scale " << scale);
        REQUIRE(c.draw(style, std::nullopt, scale));
        CHECK(count(blue) == 0);
        const int shell = count(red);
        CHECK(shell > 100);
        REQUIRE(c.draw(style, std::nullopt, scale, picked));
        CHECK(count(blue) > shell * 3 / 4);
        CHECK(count(red) < shell / 20);
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "toolhead art: the tip takes the filament color",
                 "[toolhead-art]") {
    Canvas c(test_screen());
    REQUIRE(c.draw(ToolheadStyle::CREALITY_K2, lv_color_hex(0x00ff00), 16));
    int green = 0;
    for (int32_t y = 0; y < 300; ++y) {
        for (int32_t x = 0; x < 300; ++x) {
            const uint8_t* p = c.at(x, y);
            green += (p[3] > 8 && p[1] > 110 && p[0] < 60 && p[2] < 60) ? 1 : 0;
        }
    }
    CHECK(green > 4);
}

namespace {

// Aftermarket heads no stock printer ships with: drawn for the manual pick only.
const std::set<std::string> kAftermarketHeads = {"a4t", "jabberwocky", "bambu", "xol"};

} // namespace

TEST_CASE("toolhead art: every database style names drawn art, every stock head is named",
          "[toolhead-art]") {
    std::ifstream in("assets/config/printer_database.json");
    REQUIRE(in.good());
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const nlohmann::json db = nlohmann::json::parse(text, nullptr, false);
    REQUIRE(db.is_object());
    REQUIRE(db.contains("printers"));

    std::set<std::string> named;
    for (const auto& printer : db["printers"]) {
        const auto it = printer.find("toolhead_style");
        if (it == printer.end() || !it->is_string() || it->get<std::string>().empty()) {
            continue;
        }
        const std::string name = it->get<std::string>();
        INFO(printer["id"].get<std::string>() << " toolhead_style=\"" << name << "\"");
        const ToolheadStyle style = toolhead_style_from_name(name);
        REQUIRE(style != ToolheadStyle::AUTO);
        CHECK((style == ToolheadStyle::DEFAULT || toolhead_art_for(style) != nullptr));
        named.insert(name);
    }

    for (int i = 0; i < kToolheadArtCount; ++i) {
        const ToolheadArt& art = kToolheadArt[i];
        INFO("art " << art.id);
        CHECK(toolhead_art_for(art.style) == &art);
        CHECK(toolhead_style_from_name(art.id) == art.style);
        CHECK(named.count(art.id) + kAftermarketHeads.count(art.id) == 1);
    }
}
