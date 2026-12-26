// SPDX-License-Identifier: GPL-3.0-or-later

// The max volumetric flow rule: which source a material's limit comes from,
// the head's cap, the flow formula, and the field text both settings screens use.

#include "../lvgl_test_fixture.h"
#include "../test_helpers/material_settings_manager_test_access.h"
#include "config.h"
#include "filament_catalog.h"
#include "filament_database.h"
#include "flow_ratio.h"
#include "material_settings_manager.h"
#include "max_flow.h"

#include <filesystem>
#include <fstream>

#include "../catch_amalgamated.hpp"

using namespace helix;
using Catch::Approx;
using helix::max_flow::Source;

namespace {

struct MaxFlowFixture : LVGLTestFixture {
    MaxFlowFixture() {
        clean();
        Config::get_instance();
        MaterialSettingsManager::instance().init();
    }
    ~MaxFlowFixture() override {
        max_flow::set_hotend_cap(0, 0.0f);
        clean();
    }
    static void clean() {
        TestAccess::reset(MaterialSettingsManager::instance());
        std::error_code ec;
        std::filesystem::remove(
            helix::printer::detail::user_overlay_dir_ref() + "/user_filaments.json", ec);
        filament::reload_materials();
    }
};

} // namespace

TEST_CASE("The most specific source states the limit, and a lower head cap wins", "[max_flow]") {
    struct Row {
        const char* name;
        max_flow::MaterialInputs in;
        float cap;
        std::optional<Source> source; // nullopt: no limit
        float mm3_s;
    };
    const Row rows[] = {
        {"user", {.user = 15, .product = 21, .type = 12, .family = 10}, 0, Source::User, 15},
        {"product", {.product = 21, .type = 12, .family = 10}, 0, Source::Product, 21},
        {"type", {.type = 12, .family = 10}, 0, Source::Type, 12},
        {"family", {.family = 10}, 0, Source::Family, 10},
        {"nothing states one", {}, 0, std::nullopt, 0},
        {"cap above", {.type = 12}, 20, Source::Type, 12},
        {"cap below", {.type = 12}, 8, Source::Hotend, 8},
        {"cap equal leaves the material", {.type = 12}, 12, Source::Type, 12},
        {"cap stands in for a missing limit", {}, 9, Source::Hotend, 9},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const auto limit = max_flow::resolve(row.in, row.cap);
        CHECK(limit.known() == row.source.has_value());
        if (row.source) {
            CHECK(limit.source == *row.source);
            CHECK(limit.mm3_s == row.mm3_s);
        }
    }
}

TEST_CASE_METHOD(MaxFlowFixture, "A test print's flow follows its material and the user's change",
                 "[max_flow][flow_ratio]") {
    // OrcaSlicer's: the type's own, a family's for a type that states none, a product's.
    CHECK(flow_ratio::ratio_for("PLA", "") == Approx(0.98));
    CHECK(flow_ratio::ratio_for("ASA", "") == Approx(0.926));
    CHECK(flow_ratio::ratio_for("ABS-CF", "") == Approx(0.926));
    CHECK(flow_ratio::ratio_for("No such material", "") == Approx(flow_ratio::kDefault));

    flow_ratio::step("ASA", "", -3);
    CHECK(flow_ratio::ratio_for("asa", "") == Approx(0.90));
    CHECK(flow_ratio::ratio_for("ABS", "") == Approx(0.90)); // one button with ASA
    CHECK(flow_ratio::ratio_for("PLA", "") == Approx(0.98));
    flow_ratio::step("PLA Silk", "", 1);
    CHECK(flow_ratio::ratio_for("Silk PLA", "") == Approx(0.99));
    flow_ratio::step("Silk PLA", "", -1);
    // Stepped back to where it began, it is the material's own again.
    flow_ratio::step("ASA", "", 3);
    CHECK(flow_ratio::ratio_for("ASA", "") == Approx(0.926));
}

TEST_CASE("A max flow field reads empty as the default and refuses what no hotend melts",
          "[max_flow]") {
    CHECK_FALSE(max_flow::parse_field("").has_value());
    CHECK_FALSE(max_flow::parse_field("  ").has_value());
    CHECK(max_flow::parse_field("12") == std::optional<float>(12.0f));
    CHECK(max_flow::parse_field(" 3.25 ").value() == Catch::Approx(3.3f));
    CHECK(max_flow::parse_field("0.4") == std::optional<float>(0.0f));
    CHECK(max_flow::parse_field("101") == std::optional<float>(0.0f));
    CHECK(max_flow::parse_field("12x") == std::optional<float>(0.0f));
    CHECK(max_flow::text_for_field(12.0f) == "12");
    CHECK(max_flow::text_for_field(3.2f) == "3.2");
    CHECK(max_flow::text_for_field(0.0f).empty());
    // A label keeps the number with its unit: a no-break space, never a plain one.
    CHECK(max_flow::flow_label(3.2f) == "3.2\xC2\xA0mm³/s");
    CHECK(max_flow::speed_label(40.0f) == "40\xC2\xA0mm/s");
}

TEST_CASE_METHOD(MaxFlowFixture,
                 "Defaults resolve from the catalog product, then the type, then the family",
                 "[max_flow]") {
    struct Row {
        const char* material;
        const char* product;
        Source source;
        float mm3_s;
    };
    const Row rows[] = {
        // Orca's Generic PLA states 12 mm³/s; the shipped PLA row carries it.
        {"PLA", "", Source::Type, 12.0f},
        // A picked product with its own value outranks the type's.
        {"PLA", "bambu-lab-bambu-pla-basic", Source::Product, 21.0f},
        // A type Orca has no generic profile for takes its family's base type.
        {"PLA-GF", "", Source::Family, 12.0f},
        // TPU's generic value is far below PLA's: the family default is per family.
        {"TPU-Soft", "", Source::Family, 3.2f},
    };
    for (const auto& row : rows) {
        INFO(row.material << " " << row.product);
        const auto limit =
            max_flow::material_limit(max_flow::material_inputs(row.material, row.product));
        CHECK(limit.source == row.source);
        CHECK(limit.mm3_s == Catch::Approx(row.mm3_s));
    }
    // A product of another material describes some earlier spool: ignored.
    CHECK(max_flow::material_inputs("PETG", "bambu-lab-bambu-pla-basic").product == 0.0f);
}

TEST_CASE_METHOD(MaxFlowFixture, "The user's value outranks the catalog, the cap outranks both",
                 "[max_flow]") {
    filament::MaterialOverride ovr;
    ovr.max_flow_mm3_s = 15.0f;
    MaterialSettingsManager::instance().set_override("PLA", ovr);
    const auto* saved = MaterialSettingsManager::instance().get_override("PLA");
    REQUIRE(saved != nullptr);
    CHECK(saved->max_flow_mm3_s == std::optional<float>(15.0f));

    auto limit = max_flow::limit_for("PLA", "bambu-lab-bambu-pla-basic", 0);
    CHECK(limit.source == Source::User);
    CHECK(limit.mm3_s == Catch::Approx(15.0f));

    max_flow::set_hotend_cap(0, 10.0f);
    CHECK(max_flow::hotend_cap(0) == Catch::Approx(10.0f));
    CHECK(max_flow::hotend_cap(1) == 0.0f); // per head
    limit = max_flow::limit_for("PLA", "bambu-lab-bambu-pla-basic", 0);
    CHECK(limit.source == Source::Hotend);
    CHECK(limit.mm3_s == Catch::Approx(10.0f));
    // Another head keeps the material's.
    CHECK(max_flow::limit_for("PLA", "", 1).mm3_s == Catch::Approx(15.0f));

    max_flow::set_hotend_cap(0, 0.0f);
    CHECK(max_flow::limit_for("PLA", "", 0).source == Source::User);
}

TEST_CASE_METHOD(MaxFlowFixture, "A hand-edited limit outside the settable range is no limit",
                 "[max_flow]") {
    const std::string path =
        helix::printer::detail::user_overlay_dir_ref() + "/user_filaments.json";
    for (const char* value : {"1000000", "0.1"}) {
        CAPTURE(value);
        {
            std::ofstream out(path);
            out << R"({"types": [{"name": "PLA", "max_volumetric_speed": )" << value << "}]}";
        }
        TestAccess::reset(MaterialSettingsManager::instance());
        filament::reload_materials();
        MaterialSettingsManager::instance().init();
        CHECK(max_flow::material_inputs("PLA", "").user == 0.0f);
        CHECK(max_flow::limit_for("PLA", "", 0).source == Source::Type);
    }
}
