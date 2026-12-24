// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_component_keypad.h"
#include "ui_nav_manager.h"
#include "ui_settings_print_cost.h"

#include "../lvgl_ui_test_fixture.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "json_fwd.h"
#include "moonraker_types.h"
#include "print_cost.h"
#include "settings_manager.h"
#include "spoolman_types.h"

#include <array>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix::print_cost;
using Catch::Approx;
using namespace helix;

// Pure print-cost rules: grams from metadata, price per gram, totals,
//        the shared record's key and parse, and which source a surface shows.

using json = nlohmann::json;

// Grams

TEST_CASE("file_tool_grams: per-tool weights, else the file total, else length at density",
          "[print_cost][grams]") {
    struct Row {
        const char* name;
        std::vector<double> weights;
        double weight_total;
        double length_mm;
        const char* material;
        std::vector<std::pair<int, double>> want; ///< tool, grams
    };
    const Row rows[] = {
        {"per-tool split wins over the total",
         {0.0, 12.5, 0.0, 3.0},
         99.0,
         0.0,
         "PLA",
         {{1, 12.5}, {3, 3.0}}},
        {"all-zero split falls back to the total",
         {0.0, 0.0},
         40.0,
         0.0,
         "PLA",
         {{kWholeFile, 40.0}}},
        // 10 m x pi x 0.875^2 mm^2 = 24.05 cm^3; PLA 1.24 g/cm^3 = 29.83 g
        {"length alone", {}, 0.0, 10000.0, "PLA", {{kWholeFile, 29.83}}},
        {"no density for an unknown material", {}, 0.0, 10000.0, "Unobtainium", {}},
        {"no weight and no length", {}, 0.0, 0.0, "PLA", {}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        FileMetadata md;
        md.filament_weights = row.weights;
        md.filament_weight_total = row.weight_total;
        md.filament_total = row.length_mm;
        const auto grams = file_tool_grams(md, row.material, 1.75f);
        REQUIRE(grams.size() == row.want.size());
        for (size_t i = 0; i < grams.size(); ++i) {
            CHECK(grams[i].tool == row.want[i].first);
            CHECK(grams[i].grams == Approx(row.want[i].second).margin(0.05));
        }
    }
}

// Price per gram

TEST_CASE("price_per_gram: the spool, then the material's setting, then the default, then none",
          "[print_cost][price]") {
    struct Row {
        std::optional<SpoolPrice> spool;
        const char* material;
        double default_per_kg;
        PriceSource source;
        double per_gram;
    };
    const Row rows[] = {
        {SpoolPrice{25.0, 1000.0}, "PLA", 10.0, PriceSource::Spoolman, 0.025},
        {SpoolPrice{0.0, 1000.0}, "petg", 10.0, PriceSource::Setting, 0.030},
        {SpoolPrice{20.0, 0.0}, "PETG", 10.0, PriceSource::Setting, 0.030},
        {std::nullopt, "ASA", 15.0, PriceSource::Setting, 0.015},
        {std::nullopt, "ASA", 0.0, PriceSource::None, 0.0},
    };
    for (const Row& row : rows) {
        CAPTURE(row.material, row.default_per_kg, row.spool.has_value());
        CostSettings s;
        s.price_per_kg["PLA"] = 50.0;
        s.price_per_kg["PETG"] = 30.0;
        s.default_price_per_kg = row.default_per_kg;
        const auto p = price_per_gram(row.spool, row.material, s);
        CHECK(p.source == row.source);
        CHECK(p.per_gram == Approx(row.per_gram));
    }
}

// Totals

TEST_CASE("compute: sums each tool's cost and the electricity", "[print_cost][total]") {
    CostSettings s;
    s.price_per_kg["PETG"] = 30.0;
    s.watts = 100.0;
    s.price_per_kwh = 0.50;

    std::vector<ToolInput> tools = {
        {0, 100.0, "PLA", SpoolPrice{20.0, 1000.0}}, // 2.00 from Spoolman
        {2, 50.0, "PETG", std::nullopt},             // 1.50 from the setting
    };
    const Breakdown b = compute(tools, 3600.0, s); // 0.1 kWh x 0.50 = 0.05

    REQUIRE(b.tools.size() == 2);
    CHECK(b.tools[0].tool == 0);
    CHECK(b.tools[0].cost == Approx(2.00));
    CHECK(b.tools[0].source == PriceSource::Spoolman);
    CHECK(b.tools[1].tool == 2);
    CHECK(b.tools[1].cost == Approx(1.50));
    CHECK(b.tools[1].source == PriceSource::Setting);
    CHECK(b.filament == Approx(3.50));
    CHECK(b.electricity == Approx(0.05));
    CHECK(b.total == Approx(3.55));
    CHECK(b.complete);

    // A printing tool with no price, or no tool at all, leaves the total incomplete.
    tools.push_back({1, 10.0, "TPU", std::nullopt});
    CHECK_FALSE(compute(tools, 0.0, s).complete);
    CHECK_FALSE(compute({}, 0.0, s).complete);
}

TEST_CASE("scaled: filament by fraction, electricity by elapsed time", "[print_cost][total]") {
    CostSettings s;
    s.watts = 100.0;
    s.price_per_kwh = 0.50;
    const Breakdown est =
        compute({{0, 100.0, "PLA", SpoolPrice{20.0, 1000.0}}}, 7200.0, s); // 2.00 + 0.10

    const Breakdown half = scaled(est, 0.5, 1800.0, s);
    CHECK(half.filament == Approx(1.00));
    CHECK(half.tools[0].grams == Approx(50.0));
    CHECK(half.electricity == Approx(0.025));
    CHECK(half.total == Approx(1.025));
    CHECK(half.complete);

    // A fraction past the ends is clamped: the actual never exceeds the file's filament.
    CHECK(scaled(est, 1.7, 0.0, s).filament == Approx(2.00));
    CHECK(scaled(est, -1.0, 0.0, s).filament == 0.0);
}

TEST_CASE("currency_source: the setting's unless a line was priced from Spoolman",
          "[print_cost][currency]") {
    CostSettings s;
    s.price_per_kg["PLA"] = 25.0;
    s.watts = 100.0;
    s.price_per_kwh = 0.30;
    const ToolInput from_spool{0, 10.0, "PLA", SpoolPrice{20.0, 1000.0}};
    const ToolInput from_setting{1, 10.0, "PLA", std::nullopt};
    // A spool Spoolman knows but that has no price is priced by the setting.
    const ToolInput priceless_spool{2, 10.0, "PLA", SpoolPrice{0.0, 1000.0}};

    CHECK(currency_source(compute({from_setting, priceless_spool}, 3600.0, s)) ==
          CurrencySource::Setting);
    CHECK(currency_source(compute({from_spool}, 0.0, s)) == CurrencySource::Spoolman);
    // A mix, or electricity beside a Spoolman price, assumes one currency: Spoolman's.
    CHECK(currency_source(compute({from_spool, from_setting}, 0.0, s)) == CurrencySource::Spoolman);
    CHECK(currency_source(compute({from_spool}, 3600.0, s)) == CurrencySource::Spoolman);
}

TEST_CASE("currency_option: finds the saved code's option, and none for an unknown code",
          "[print_cost][currency]") {
    constexpr std::string_view kOptions = "USD\nEUR\nGBP\nCHF";
    CHECK(currency_option(kOptions, "USD") == 0u);
    CHECK(currency_option(kOptions, "CHF") == 3u);
    CHECK(currency_option(kOptions, "eur") == 1u); // a hand-edited settings file
    CHECK_FALSE(currency_option(kOptions, "SGD").has_value());
    CHECK_FALSE(currency_option(kOptions, "").has_value());
    CHECK_FALSE(currency_option(kOptions, "US").has_value()); // a prefix is not a match
}

// Record

TEST_CASE("record_key: percent-encodes every byte Moonraker could read as structure",
          "[print_cost][record]") {
    CHECK(record_key("parts/benchy.gcode") == "print_cost.parts%2Fbenchy%2Egcode");
    CHECK(record_key("a b%c~_-Z9") == "print_cost.a%20b%25c~_-Z9");
    // UTF-8 bytes are encoded one by one.
    CHECK(record_key("\xC3\xA9") == "print_cost.%C3%A9");
}

namespace {
json full_record() {
    return json::parse(R"({
        "version": 1,
        "source": "print-handy",
        "filename": "benchy.gcode",
        "file_modified": 1731970000.5,
        "currency": "EUR",
        "estimate": {"total": 1.25, "filament": 1.10, "electricity": 0.15, "at": 1731970100,
                     "tools": [{"tool": 0, "grams": 12.3, "cost": 0.40, "price_source": "spoolman"},
                               {"tool": 1, "grams": 20.0, "cost": 0.70, "price_source": "setting"}]},
        "actual": {"total": 1.31, "filament": 1.12, "electricity": 0.19, "at": 1731980000,
                   "tools": []}
    })",
                       nullptr, false);
}
} // namespace

TEST_CASE("parse_record: reads every field of a version-1 record", "[print_cost][record]") {
    const auto r = parse_record(full_record());
    REQUIRE(r.has_value());
    CHECK(r->source == "print-handy");
    CHECK(r->currency == "EUR");
    CHECK(r->file_modified == Approx(1731970000.5));
    REQUIRE(r->estimate.has_value());
    CHECK(r->estimate->total == Approx(1.25));
    CHECK(r->estimate->filament == Approx(1.10));
    CHECK(r->estimate->electricity == Approx(0.15));
    REQUIRE(r->estimate->tools.size() == 2);
    CHECK(r->estimate->tools[1].tool == 1);
    CHECK(r->estimate->tools[1].grams == Approx(20.0));
    CHECK(r->estimate->tools[1].cost == Approx(0.70));
    CHECK(r->estimate->tools[0].source == PriceSource::Spoolman);
    CHECK(r->estimate->tools[1].source == PriceSource::Setting);
    REQUIRE(r->actual.has_value());
    CHECK(r->actual->total == Approx(1.31));
    CHECK(r->actual->at == Approx(1731980000.0));
}

// Source choice

TEST_CASE("choose_actual: the record's actual for this print, else wait for it",
          "[print_cost][choice]") {
    const auto r = parse_record(full_record()); // actual.at 1731980000
    REQUIRE(r.has_value());
    constexpr double kModified = 1731970000.5;

    CHECK(choose_actual(r, kModified, 1731979000.0, true) == Choice::Record);
    CHECK(choose_actual(r, kModified, 0.0, false) == Choice::Record); // start unknown
    // The actual is from an earlier run of the file: its writer has yet to add ours.
    CHECK(choose_actual(r, kModified, 1731990000.0, true) == Choice::AwaitRecord);

    auto estimate_only = r;
    estimate_only->actual.reset();
    CHECK(choose_actual(estimate_only, kModified, 1731979000.0, true) == Choice::AwaitRecord);

    // A record for another version of the file says nothing about this print.
    CHECK(choose_actual(r, kModified + 60.0, 1731979000.0, true) == Choice::Own);
    CHECK(choose_actual(std::nullopt, kModified, 0.0, true) == Choice::Own);
    CHECK(choose_actual(std::nullopt, kModified, 0.0, false) == Choice::None);
}

TEST_CASE("A cost formats as an amount even at zero", "[print_cost][price]") {
    CHECK(helix::format_price_with_currency(-0.0, "USD", true) == "$0.00");
    CHECK(helix::format_price_with_currency(-1, "USD", true).empty());
}

// Interaction tests for the Print Cost overlay: what a price, power or electricity entry on
// the keypad stores for its own row only, and what a currency pick stores.

namespace {

struct PrintCostInteractionFixture : LVGLUITestFixture {
    std::array<lv_obj_t*, kUiPanelCount> panels{};

    PrintCostInteractionFixture() {
        for (auto& p : panels) {
            p = lv_obj_create(lv_screen_active());
        }
        NavigationManager::instance().set_panels(panels.data());
        // Every row starts unset so a stored value can only come from the click under test.
        auto& settings = SettingsManager::instance();
        settings.set_cost_price_per_kg("", 0.0);
        for (const char* m : SettingsManager::kCostMaterials) {
            settings.set_cost_price_per_kg(m, 0.0);
        }
        settings.set_cost_watts(0.0);
        settings.set_cost_price_per_kwh(0.0);
        settings.set_cost_currency("USD");

        REQUIRE(helix::settings::get_print_cost_overlay().show(lv_screen_active()));
        pump();
        ui_keypad_init(lv_screen_active());
    }

    ~PrintCostInteractionFixture() {
        ui_keypad_hide();
        StaticPanelRegistry::instance().destroy_all();
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(20);
    }

    void pump() {
        for (int i = 0; i < 4; ++i) {
            helix::ui::UpdateQueue::instance().drain();
            process_lvgl(50);
        }
    }

    lv_obj_t* named(const char* name) {
        lv_obj_t* o = lv_obj_find_by_name(lv_screen_active(), name);
        REQUIRE(o != nullptr);
        return o;
    }

    /// Taps the row's value field, which opens the keypad for that row's setting.
    void open_keypad_from(const char* row) {
        ui_keypad_hide();
        helix::ui::UpdateQueue::instance().drain();
        lv_obj_t* field = lv_obj_find_by_name(named(row), "value_field");
        REQUIRE(field != nullptr);
        lv_obj_send_event(field, LV_EVENT_CLICKED, nullptr);
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE(ui_keypad_is_visible());
    }

    /// Taps the row, types the keys on the open keypad, and presses confirm.
    void enter(const char* row, std::initializer_list<const char*> keys) {
        open_keypad_from(row);
        lv_obj_t* keypad = named("keypad_panel");
        for (const char* key : keys) {
            lv_obj_t* k = lv_obj_find_by_name(keypad, key);
            REQUIRE(k != nullptr);
            lv_obj_send_event(k, LV_EVENT_CLICKED, nullptr);
        }
        lv_xml_get_event_cb(nullptr, "on_keypad_confirm")(nullptr);
        pump();
    }

    static const char* shown(const char* subject) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, subject);
        REQUIRE(s != nullptr);
        return lv_subject_get_string(s);
    }
};

} // namespace

TEST_CASE_METHOD(PrintCostInteractionFixture,
                 "Print Cost: each keypad entry stores its own row's setting and no other",
                 "[print_cost][ui_interaction][panel_interaction]") {
    struct Row {
        const char* row;
        std::initializer_list<const char*> keys;
        double pla, petg, fallback, watts, kwh; ///< stored after this entry
    };
    const Row rows[] = {
        {"row_cost_price_PLA", {"btn_2", "btn_4", "btn_dot", "btn_9", "btn_9"}, 24.99, 0, 0, 0, 0},
        {"row_cost_price_default", {"btn_3", "btn_0"}, 24.99, 0, 30, 0, 0},
        {"row_cost_watts", {"btn_2", "btn_5", "btn_0"}, 24.99, 0, 30, 250, 0},
        {"row_cost_kwh", {"btn_0", "btn_dot", "btn_1", "btn_5"}, 24.99, 0, 30, 250, 0.15},
    };
    auto& settings = SettingsManager::instance();
    for (const Row& row : rows) {
        INFO(row.row);
        enter(row.row, row.keys);
        CHECK(settings.get_cost_price_per_kg("PLA") == Catch::Approx(row.pla));
        CHECK(settings.get_cost_price_per_kg("PETG") == row.petg);
        CHECK(settings.get_cost_price_per_kg("") == Catch::Approx(row.fallback));
        CHECK(settings.get_cost_watts() == Catch::Approx(row.watts));
        CHECK(settings.get_cost_price_per_kwh() == Catch::Approx(row.kwh));
    }
    CHECK(std::string(shown("print_cost_price_PLA")) == "24.99");
}

TEST_CASE_METHOD(PrintCostInteractionFixture, "Print Cost: picking a currency stores its code",
                 "[print_cost][ui_interaction][panel_interaction]") {
    lv_obj_t* dd = lv_obj_find_by_name(named("row_cost_currency"), "dropdown");
    REQUIRE(dd != nullptr);
    REQUIRE(SettingsManager::instance().get_cost_currency() == "USD");

    lv_dropdown_set_selected(dd, 1);
    lv_obj_send_event(dd, LV_EVENT_VALUE_CHANGED, nullptr);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(SettingsManager::instance().get_cost_currency() == "EUR");
}
