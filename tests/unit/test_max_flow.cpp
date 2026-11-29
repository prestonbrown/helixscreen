// SPDX-License-Identifier: GPL-3.0-or-later

// The max volumetric flow rule: which source a material's limit comes from,
// the head's cap, the flow formula, and the field text both settings screens use.

#include "../lvgl_test_fixture.h"
#include "../test_helpers/material_settings_manager_test_access.h"
#include "config.h"
#include "filament_catalog.h"
#include "filament_database.h"
#include "material_settings_manager.h"
#include "max_flow.h"

#include <filesystem>
#include <fstream>

#include "../catch_amalgamated.hpp"

using namespace helix;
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

TEST_CASE("A material's limit comes from the most specific source that states one", "[max_flow]") {
    max_flow::MaterialInputs in{.user = 15.0f, .product = 21.0f, .type = 12.0f, .family = 10.0f};
    CHECK(max_flow::material_limit(in).source == Source::User);
    CHECK(max_flow::material_limit(in).mm3_s == 15.0f);
    in.user = 0.0f;
    CHECK(max_flow::material_limit(in).source == Source::Product);
    CHECK(max_flow::material_limit(in).mm3_s == 21.0f);
    in.product = 0.0f;
    CHECK(max_flow::material_limit(in).source == Source::Type);
    CHECK(max_flow::material_limit(in).mm3_s == 12.0f);
    in.type = 0.0f;
    CHECK(max_flow::material_limit(in).source == Source::Family);
    CHECK(max_flow::material_limit(in).mm3_s == 10.0f);
    in.family = 0.0f;
    CHECK_FALSE(max_flow::material_limit(in).known());
}

TEST_CASE("The head's cap lowers the material's limit and stands in for a missing one",
          "[max_flow]") {
    const max_flow::MaterialInputs pla{.type = 12.0f};
    // No cap: the material's.
    CHECK(max_flow::resolve(pla, 0.0f).mm3_s == 12.0f);
    CHECK(max_flow::resolve(pla, 0.0f).source == Source::Type);
    // A cap above the material's changes nothing.
    CHECK(max_flow::resolve(pla, 20.0f).mm3_s == 12.0f);
    CHECK(max_flow::resolve(pla, 20.0f).source == Source::Type);
    // A lower cap wins.
    CHECK(max_flow::resolve(pla, 8.0f).mm3_s == 8.0f);
    CHECK(max_flow::resolve(pla, 8.0f).source == Source::Hotend);
    // A cap equal to the material's leaves the material as the source.
    CHECK(max_flow::resolve(pla, 12.0f).source == Source::Type);
    // A material with no limit takes the cap.
    CHECK(max_flow::resolve({}, 9.0f).mm3_s == 9.0f);
    CHECK(max_flow::resolve({}, 9.0f).source == Source::Hotend);
    CHECK_FALSE(max_flow::resolve({}, 0.0f).known());
}

TEST_CASE("Flow is speed times layer height times line width, and back", "[max_flow]") {
    // The issue's Voron 0 tower: 80 mm/s, 0.2 mm layers, 0.4 mm lines.
    CHECK(max_flow::volumetric_flow(80.0f, 0.2f, 0.4f) == Catch::Approx(6.4f));
    CHECK(max_flow::speed_for_flow(6.4f, 0.2f, 0.4f) == Catch::Approx(80.0f));
    CHECK(max_flow::speed_for_flow(12.0f, 0.0f, 0.4f) == 0.0f);
    CHECK(max_flow::volumetric_flow(-5.0f, 0.2f, 0.4f) == 0.0f);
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
    // Orca's Generic PLA states 12 mm³/s; the shipped PLA row carries it.
    const auto pla = max_flow::material_inputs("PLA", "");
    CHECK(pla.type == Catch::Approx(12.0f));
    CHECK(max_flow::material_limit(pla).source == Source::Type);

    // A picked product with its own value outranks the type's.
    const auto bambu = max_flow::material_inputs("PLA", "bambu-lab-bambu-pla-basic");
    CHECK(bambu.product == Catch::Approx(21.0f));
    CHECK(max_flow::material_limit(bambu).source == Source::Product);
    CHECK(max_flow::material_limit(bambu).mm3_s == Catch::Approx(21.0f));

    // A product of another material describes some earlier spool: ignored.
    CHECK(max_flow::material_inputs("PETG", "bambu-lab-bambu-pla-basic").product == 0.0f);

    // A type Orca has no generic profile for takes its family's base type.
    const auto pla_gf = max_flow::material_inputs("PLA-GF", "");
    CHECK(pla_gf.type == 0.0f);
    CHECK(max_flow::material_limit(pla_gf).source == Source::Family);
    CHECK(max_flow::material_limit(pla_gf).mm3_s == Catch::Approx(12.0f));

    // TPU's generic value is far below PLA's: the family default is per family.
    CHECK(max_flow::material_limit(max_flow::material_inputs("TPU-Soft", "")).mm3_s ==
          Catch::Approx(3.2f));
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
