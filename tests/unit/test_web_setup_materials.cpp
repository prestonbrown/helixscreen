// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_web_setup_materials.cpp
 * @brief Web Setup's material table: the browser reads every material as the
 *        Material Temperatures screen shows it, and a change saves through the
 *        screen's own check and save, all or nothing, with an exact one-deep revert.
 */

#include "ui_settings_material_temps.h"

#include "../fake_moonraker_client.h"
#include "../test_fixtures.h"
#include "../test_helpers/material_settings_manager_test_access.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../test_helpers/scoped_moonraker_api.h"
#include "core/temperature_units.h"
#include "display_settings_manager.h"
#include "filament_catalog.h"
#include "filament_database.h"
#include "material_settings_manager.h"
#include "moonraker_api.h"
#include "web_setup_materials.h"

#include <filesystem>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::web_setup;
using json = nlohmann::json;

namespace {

struct WebMaterialsFixture : XMLTestFixture {
    helix::test::FakeMoonrakerClient client;
    MoonrakerAPI api{client, state()};
    ScopedMoonrakerApi installed{&api};
    MaterialsEndpoint endpoint;

    WebMaterialsFixture() {
        clean();
        MaterialSettingsManager::instance().init();
        helix::writable_hardware(api).parse_objects(
            json{"extruder", "gcode_macro HEAT_PLA", "gcode_macro _HIDDEN_HELPER"});
    }
    ~WebMaterialsFixture() override {
        clean();
    }

    static void clean() {
        TestAccess::reset(MaterialSettingsManager::instance());
        std::error_code ec;
        std::filesystem::remove(
            helix::printer::detail::user_overlay_dir_ref() + "/user_filaments.json", ec);
        filament::reload_materials();
    }

    json call(SetupRoute route, const std::string& body, int& status) {
        const SetupReply r = endpoint.handle(route, body);
        status = r.status;
        return json::parse(r.body, nullptr, false);
    }

    /// A POST body changing @p material to @p record.
    static std::string body(const std::string& material, const json& record) {
        return json{{"materials", {{material, record}}}}.dump();
    }

    /// PLA as the screen opens it, as a wire record.
    static json pla_record() {
        const auto e = settings::material_edit_now("PLA");
        return {{"nozzle_min", e.nozzle_min},  {"nozzle_max", e.nozzle_max}, {"bed", e.bed},
                {"chamber", e.chamber},        {"max_flow", nullptr},        {"macro", e.macro},
                {"macro_heats", e.macro_heats}};
    }
};

const json* material_in(const json& j, const std::string& name) {
    for (const auto& m : j["materials"]) {
        if (m["name"] == name) {
            return &m;
        }
    }
    return nullptr;
}

} // namespace

TEST_CASE_METHOD(WebMaterialsFixture,
                 "web materials: GET shows each material as the edit view opens it",
                 "[web_setup][web_materials]") {
    filament::MaterialOverride ovr;
    ovr.bed_temp = 66;
    MaterialSettingsManager::instance().set_override("PLA", ovr);

    int status = 0;
    const json j = call(SetupRoute::GetMaterials, "", status);
    REQUIRE(status == 200);
    REQUIRE(j["materials"].size() == filament::materials()->size());
    const json* pla = material_in(j, "PLA");
    REQUIRE(pla != nullptr);
    CHECK((*pla)["overridden"] == true);
    CHECK((*pla)["value"]["bed"] == 66);
    CHECK((*pla)["default"]["bed"] == filament::find_shipped_material("PLA")->bed_temp);
    // The printer's own `_` helpers are not offered to preheat with.
    CHECK(j["macros"] == json::array({"HEAT_PLA"}));
    CHECK(j["can_revert"] == false);
}

TEST_CASE_METHOD(WebMaterialsFixture,
                 "web materials: a change saves as the screen saves, and revert restores the "
                 "override it replaced",
                 "[web_setup][web_materials]") {
    filament::MaterialOverride before;
    before.bed_temp = 66;
    MaterialSettingsManager::instance().set_override("PLA", before);

    json record = pla_record();
    record["nozzle_max"] = 231;
    record["macro"] = "HEAT_PLA";
    record["macro_heats"] = false;
    int status = 0;
    json j = call(SetupRoute::ApplyMaterials, body("PLA", record), status);
    REQUIRE(status == 200);
    CHECK(j["materials"]["PLA"]["nozzle_max"] == 231);

    const auto* saved = MaterialSettingsManager::instance().get_override("PLA");
    REQUIRE(saved != nullptr);
    CHECK(saved->nozzle_max == 231);
    CHECK(saved->bed_temp == 66);
    CHECK(saved->preheat_macro == std::string("HEAT_PLA"));
    CHECK(saved->macro_handles_heating == false);
    // Sparse against the shipped row, as the screen's Save stores it.
    CHECK_FALSE(saved->nozzle_min.has_value());

    j = call(SetupRoute::RevertMaterials, "", status);
    REQUIRE(status == 200);
    const auto* restored = MaterialSettingsManager::instance().get_override("PLA");
    REQUIRE(restored != nullptr);
    CHECK(restored->bed_temp == 66);
    CHECK_FALSE(restored->nozzle_max.has_value());
    CHECK_FALSE(restored->preheat_macro.has_value());

    call(SetupRoute::RevertMaterials, "", status);
    CHECK(status == 404);
}

TEST_CASE_METHOD(WebMaterialsFixture,
                 "web materials: one refused record keeps every other one unsaved",
                 "[web_setup][web_materials]") {
    json good = pla_record();
    good["bed"] = 70;
    json hot = pla_record();
    hot["nozzle_max"] = settings::kMaterialNozzleMaxC + 1;
    const std::string request = json{{"materials", {{"PLA", good}, {"PETG", hot}}}}.dump();

    int status = 0;
    const json j = call(SetupRoute::ApplyMaterials, request, status);
    CHECK(status == 400);
    CHECK(j["material"] == "PETG");
    CHECK_FALSE(MaterialSettingsManager::instance().has_override("PLA"));
}

TEST_CASE_METHOD(WebMaterialsFixture,
                 "web materials: a macro must be one the printer lists for preheating",
                 "[web_setup][web_materials]") {
    json record = pla_record();
    int status = 0;
    for (const char* refused : {"_HIDDEN_HELPER", "NOT_ON_PRINTER"}) {
        record["macro"] = refused;
        CAPTURE(refused);
        call(SetupRoute::ApplyMaterials, body("PLA", record), status);
        CHECK(status == 400);
    }
    CHECK_FALSE(MaterialSettingsManager::instance().has_override("PLA"));
}

TEST_CASE_METHOD(WebMaterialsFixture,
                 "web materials: null resets a shipped material, never a type the user defined",
                 "[web_setup][web_materials]") {
    filament::MaterialOverride ovr;
    ovr.bed_temp = 66;
    MaterialSettingsManager::instance().set_override("PLA", ovr);
    int status = 0;
    call(SetupRoute::ApplyMaterials, body("PLA", nullptr), status);
    CHECK(status == 200);
    CHECK_FALSE(MaterialSettingsManager::instance().has_override("PLA"));

    filament::MaterialOverride mine;
    mine.nozzle_min = 200;
    mine.nozzle_max = 220;
    mine.bed_temp = 60;
    mine.chamber_temp = 0;
    MaterialSettingsManager::instance().set_override("MYPLA", mine);
    REQUIRE(filament::find_material("MYPLA").has_value());
    call(SetupRoute::ApplyMaterials, body("MYPLA", nullptr), status);
    CHECK(status == 400);
    CHECK(filament::find_material("MYPLA").has_value());
}

TEST_CASE_METHOD(WebMaterialsFixture,
                 "web materials: a name in another case or spelling edits the table's own "
                 "material, and revert restores its override",
                 "[web_setup][web_materials]") {
    filament::MaterialOverride before;
    before.bed_temp = 66;
    MaterialSettingsManager::instance().set_override("PLA", before);
    json record = pla_record();
    record["nozzle_max"] = 231;

    int status = 0;
    const json j = call(SetupRoute::ApplyMaterials, body("pla", record), status);
    REQUIRE(status == 200);
    CHECK(j["materials"].contains("PLA"));
    REQUIRE(MaterialSettingsManager::instance().get_override("PLA") != nullptr);
    CHECK(MaterialSettingsManager::instance().get_override("PLA")->nozzle_max == 231);

    call(SetupRoute::RevertMaterials, "", status);
    REQUIRE(status == 200);
    const auto* restored = MaterialSettingsManager::instance().get_override("PLA");
    REQUIRE(restored != nullptr);
    CHECK(restored->bed_temp == 66);
    CHECK_FALSE(restored->nozzle_max.has_value());

    // The same material twice in one POST, under two spellings.
    const std::string twice = json{{"materials", {{"PLA", record}, {"pla", record}}}}.dump();
    call(SetupRoute::ApplyMaterials, twice, status);
    CHECK(status == 400);

    call(SetupRoute::ApplyMaterials, body("pla", nullptr), status);
    CHECK(status == 200);
    CHECK_FALSE(MaterialSettingsManager::instance().has_override("PLA"));
}

TEST_CASE_METHOD(WebMaterialsFixture,
                 "web materials: every field outside the screen's rules refuses the POST",
                 "[web_setup][web_materials]") {
    auto with = [](const char* key, const json& value) {
        json r = pla_record();
        r[key] = value;
        return body("PLA", r);
    };
    json too_many = json::object();
    for (const auto& m : *filament::materials()) {
        if (too_many.size() > kMaxMaterialEdits) {
            break;
        }
        too_many[m.name] = nullptr;
    }
    REQUIRE(too_many.size() == kMaxMaterialEdits + 1);
    json low_max = pla_record();
    low_max["nozzle_min"] = 230;
    low_max["nozzle_max"] = 220;
    const std::vector<std::pair<const char*, std::string>> refused = {
        {"bed past its bound", with("bed", settings::kMaterialBedMaxC + 1)},
        {"chamber past its bound", with("chamber", settings::kMaterialChamberMaxC + 1)},
        {"flow under the settable range", with("max_flow", 0.1)},
        {"flow over the settable range", with("max_flow", 101)},
        {"flow no float holds", with("max_flow", 1e300)},
        {"min over max", body("PLA", low_max)},
        {"a temperature as text", with("bed", "60")},
        {"a temperature with a fraction", with("bed", 60.5)},
        {"macro_heats not a bool", with("macro_heats", 1)},
        {"an unknown material", body("NOT_A_MATERIAL", pla_record())},
        {"one material too many", json{{"materials", too_many}}.dump()},
    };
    int status = 0;
    for (const auto& [what, request] : refused) {
        CAPTURE(what);
        call(SetupRoute::ApplyMaterials, request, status);
        CHECK(status == 400);
    }
    CHECK(MaterialSettingsManager::instance().get_all_overrides().empty());
}

TEST_CASE_METHOD(WebMaterialsFixture,
                 "web materials: a refusal states its bounds in degrees C, the wire's unit",
                 "[web_setup][web_materials]") {
    auto& display = DisplaySettingsManager::instance();
    const auto unit = display.get_temp_unit();
    display.set_temp_unit(units::TempUnit::Fahrenheit);
    json record = pla_record();
    record["bed"] = settings::kMaterialBedMaxC + 1;
    int status = 0;
    const json j = call(SetupRoute::ApplyMaterials, body("PLA", record), status);
    display.set_temp_unit(unit);
    CHECK(status == 400);
    CHECK(j["error"].get<std::string>().find(std::to_string(settings::kMaterialBedMaxC) + "°C") !=
          std::string::npos);
}

TEST_CASE_METHOD(WebMaterialsFixture, "web materials: revert drops an override the POST added",
                 "[web_setup][web_materials]") {
    json petg = pla_record();
    petg["bed"] = 85;
    int status = 0;
    call(SetupRoute::ApplyMaterials, body("PETG", petg), status);
    REQUIRE(status == 200);
    REQUIRE(MaterialSettingsManager::instance().has_override("PETG"));

    call(SetupRoute::RevertMaterials, "", status);
    CHECK(status == 200);
    CHECK_FALSE(MaterialSettingsManager::instance().has_override("PETG"));
}

TEST_CASE_METHOD(WebMaterialsFixture,
                 "web materials: revert leaves a type the user deleted since deleted",
                 "[web_setup][web_materials]") {
    filament::MaterialOverride mine;
    mine.nozzle_min = 200;
    mine.nozzle_max = 220;
    mine.bed_temp = 60;
    mine.chamber_temp = 0;
    MaterialSettingsManager::instance().set_override("MYPLA", mine);
    json my = pla_record();
    my["bed"] = 61;
    int status = 0;
    call(SetupRoute::ApplyMaterials, body("MYPLA", my), status);
    REQUIRE(status == 200);

    // The type is gone from the user's file, as deleting it does.
    clean();
    MaterialSettingsManager::instance().init();
    REQUIRE_FALSE(filament::find_material("MYPLA").has_value());
    const json j = call(SetupRoute::RevertMaterials, "", status);
    CHECK(status == 200);
    CHECK(j["skipped"] == json::array({"MYPLA"}));
    CHECK_FALSE(filament::find_material("MYPLA").has_value());
}

TEST_CASE_METHOD(WebMaterialsFixture,
                 "web materials: a flow of 0 or null is the default; any other must be settable",
                 "[web_setup][web_materials]") {
    int status = 0;
    json record = pla_record();
    record["max_flow"] = 500;
    const json j = call(SetupRoute::ApplyMaterials, body("PLA", record), status);
    CHECK(status == 400);
    CHECK(j["error"].get<std::string>().find("0.5 to 100") != std::string::npos);

    record["max_flow"] = 0;
    record["bed"] = 61;
    call(SetupRoute::ApplyMaterials, body("PLA", record), status);
    CHECK(status == 200);
    const auto* saved = MaterialSettingsManager::instance().get_override("PLA");
    REQUIRE(saved != nullptr);
    CHECK_FALSE(saved->max_flow_mm3_s.has_value());
}
