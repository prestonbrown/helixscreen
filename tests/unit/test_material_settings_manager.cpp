// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/material_settings_manager_test_access.h"
#include "config.h"
#include "filament_catalog.h"
#include "filament_database.h"
#include "material_settings_manager.h"

#include <array>
#include <filesystem>
#include <fstream>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace filament;

// Fixture that resets MaterialSettingsManager singleton and its overlay between tests
// Reset on entry as well as exit: any earlier case, in any file, can leave the
// singleton initialized, and then this case's init() never reads its own data.
struct MaterialSettingsFixture : LVGLTestFixture {
    MaterialSettingsFixture() {
        clean();
    }
    ~MaterialSettingsFixture() override {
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

TEST_CASE_METHOD(MaterialSettingsFixture,
                 "material overrides apply over the database until cleared",
                 "[material_settings][filament][preheat]") {
    Config::get_instance();
    auto& manager = MaterialSettingsManager::instance();
    manager.init();

    MaterialOverride pla;
    pla.nozzle_min = 195;
    pla.nozzle_max = 215;
    manager.set_override("PLA", pla);
    MaterialOverride abs;
    abs.bed_temp = 110;
    abs.preheat_macro = "HEAT_SOAK_ABS";
    abs.macro_handles_heating = false;
    manager.set_override("ABS", abs);

    const auto* stored = manager.get_override("ABS");
    REQUIRE(stored != nullptr);
    CHECK_FALSE(stored->nozzle_min.has_value());
    CHECK_FALSE(stored->nozzle_max.has_value());
    CHECK(stored->bed_temp == 110);
    CHECK(stored->preheat_macro == "HEAT_SOAK_ABS");
    CHECK(stored->macro_handles_heating == false);

    auto found = find_material("PLA");
    REQUIRE(found.has_value());
    CHECK(found->nozzle_min == 195);
    CHECK(found->nozzle_max == 215);
    CHECK(found->bed_temp == 60); // not overridden
    CHECK(std::string_view(found->name) == "PLA");
    CHECK(std::string_view(found->category) == "Standard");
    CHECK(found->dry_temp_c == 45);
    CHECK(found->density_g_cm3 == Catch::Approx(1.24f));
    CHECK(std::string_view(found->compat_group) == "PLA");
    CHECK(find_material("ABS")->bed_temp == 110);

    manager.clear_override("PLA");
    CHECK_FALSE(manager.has_override("PLA"));
    CHECK(manager.get_override("PLA") == nullptr);
    CHECK(find_material("PLA")->nozzle_min == 190);
    CHECK(find_material("PLA")->nozzle_max == 220);
    CHECK(manager.has_override("ABS"));
}

// Preset materials

TEST_CASE_METHOD(MaterialSettingsFixture, "saved preset materials survive a restart and reset",
                 "[material_settings][presets]") {
    using Presets = std::array<std::string, 4>;
    const Presets defaults{"PLA", "PETG", "ABS", "TPU"};
    Config::get_instance()->get_json("/preset_materials") = nlohmann::json();
    auto& manager = MaterialSettingsManager::instance();
    const auto presets = [&manager]() {
        const auto p = manager.get_preset_materials();
        return Presets{p[0], p[1], p[2], p[3]};
    };
    manager.init();
    CHECK(presets() == defaults);

    manager.set_preset_material(1, "PC");
    manager.set_preset_material(99, "PA"); // out of range and empty do nothing
    manager.set_preset_material(0, "");
    TestAccess::reset(manager);
    manager.init();
    CHECK(presets() == Presets{"PLA", "PC", "ABS", "TPU"});

    manager.reset_preset_materials();
    CHECK(presets() == defaults);
}

TEST_CASE_METHOD(MaterialSettingsFixture, "bad preset_materials entries keep their defaults",
                 "[material_settings][presets]") {
    struct Row {
        const char* stored;
        const char* first; // what slot 0 holds afterwards
    };
    const Row row = GENERATE(values<Row>({
        {R"([1, 2])", "PLA"},                 // wrong size
        {R"(["PC", 5, "ABS", "TPU"])", "PC"}, // a non-string keeps its slot's default
    }));
    CAPTURE(row.stored);
    Config::get_instance()->get_json("/preset_materials") = nlohmann::json::parse(row.stored);
    MaterialSettingsManager::instance().init();
    const auto p = MaterialSettingsManager::instance().get_preset_materials();
    CHECK(p[0] == row.first);
    CHECK(p[1] == "PETG");
    CHECK(p[2] == "ABS");
    CHECK(p[3] == "TPU");
}

// Overlay persistence and the settings.json migration

namespace {

std::string overlay_path() {
    return helix::printer::detail::user_overlay_dir_ref() + "/user_filaments.json";
}

void write_overlay(const std::string& body) {
    std::ofstream(overlay_path()) << body;
    filament::reload_materials();
}

nlohmann::json read_overlay() {
    std::ifstream f(overlay_path());
    return f.is_open() ? nlohmann::json::parse(f) : nlohmann::json();
}

/// The overlay's `types` entry for @p name, or null.
nlohmann::json overlay_type(const std::string& name) {
    auto doc = read_overlay();
    if (doc.is_object() && doc.contains("types")) {
        for (const auto& t : doc["types"])
            if (t.value("name", "") == name)
                return t;
    }
    return nullptr;
}

} // namespace

TEST_CASE_METHOD(MaterialSettingsFixture, "settings material_overrides move into the overlay",
                 "[material_settings][migration]") {
    Config::get_instance()->get_json("/material_overrides") = nlohmann::json::parse(
        R"({"PLA": {"nozzle_min": 205, "bed_temp": 65, "chamber_temp": 0,
                    "preheat_macro": "WARM_PLA", "macro_handles_heating": false}})");

    MaterialSettingsManager::instance().init();

    auto pla = overlay_type("PLA");
    REQUIRE(pla.is_object());
    CHECK(pla["nozzle_min"] == 205);
    CHECK(pla["bed"] == 65);
    CHECK(pla["chamber"] == 0);
    CHECK(pla["preheat_macro"] == "WARM_PLA");
    CHECK(pla["macro_handles_heating"] == false);
    CHECK_FALSE(pla.contains("bed_temp"));
    CHECK_FALSE(Config::get_instance()->exists("/material_overrides"));

    CHECK(find_material("PLA")->bed_temp == 65);
    const auto* ovr = MaterialSettingsManager::instance().get_override("PLA");
    REQUIRE(ovr != nullptr);
    CHECK(ovr->bed_temp == 65);
    CHECK(ovr->preheat_macro == "WARM_PLA");
}

TEST_CASE_METHOD(MaterialSettingsFixture, "the migration is idempotent",
                 "[material_settings][migration]") {
    Config::get_instance()->get_json("/material_overrides") =
        nlohmann::json::parse(R"({"ABS": {"bed_temp": 110}})");
    MaterialSettingsManager::instance().init();
    const auto first = read_overlay();

    // A settings restore from the rolling backup brings the key back.
    Config::get_instance()->get_json("/material_overrides") =
        nlohmann::json::parse(R"({"ABS": {"bed_temp": 110}})");
    TestAccess::reset(MaterialSettingsManager::instance());
    MaterialSettingsManager::instance().init();

    CHECK(read_overlay() == first);
    CHECK(read_overlay()["types"].size() == 1);
}

TEST_CASE_METHOD(MaterialSettingsFixture, "a field already in the overlay wins the migration",
                 "[material_settings][migration]") {
    // A hand-written 70.0 counts as an override like 70.
    write_overlay(R"({"types": [{"name": "PLA", "bed": 70.0}]})");
    Config::get_instance()->get_json("/material_overrides") =
        nlohmann::json::parse(R"({"pla": {"bed_temp": 65, "nozzle_min": 205}})");

    MaterialSettingsManager::instance().init();

    auto pla = overlay_type("PLA");
    CHECK(pla["bed"] == 70);
    CHECK(pla["nozzle_min"] == 205);
    CHECK(read_overlay()["types"].size() == 1);
    CHECK(MaterialSettingsManager::instance().get_override("PLA")->bed_temp == 70);
}

TEST_CASE_METHOD(MaterialSettingsFixture, "a failed overlay write leaves settings intact",
                 "[material_settings][migration]") {
    // A regular file where the overlay's directory should be: nothing can be
    // created under it, so the save fails.
    const std::string blocker = helix::printer::detail::user_overlay_dir_ref() + "/blocker";
    std::ofstream(blocker) << "x";
    const std::string saved_dir = helix::printer::detail::user_overlay_dir_ref();
    helix::printer::detail::user_overlay_dir_ref() = blocker;

    Config::get_instance()->get_json("/material_overrides") =
        nlohmann::json::parse(R"({"PLA": {"bed_temp": 65}})");
    MaterialSettingsManager::instance().init();
    helix::printer::detail::user_overlay_dir_ref() = saved_dir;
    std::filesystem::remove(blocker);

    REQUIRE(Config::get_instance()->exists("/material_overrides"));
    CHECK(Config::get_instance()->get_json("/material_overrides")["PLA"]["bed_temp"] == 65);
}

TEST_CASE_METHOD(MaterialSettingsFixture, "a malformed material_overrides is dropped",
                 "[material_settings][migration]") {
    Config::get_instance()->get_json("/material_overrides") = "junk";
    MaterialSettingsManager::instance().init();
    CHECK_FALSE(Config::get_instance()->exists("/material_overrides"));
    CHECK_FALSE(MaterialSettingsManager::instance().has_override("PLA"));
}

TEST_CASE_METHOD(MaterialSettingsFixture, "overrides keep the hand-authored fields of an entry",
                 "[material_settings]") {
    write_overlay(R"({"types": [{"name": "PLA", "density": 1.3}]})");
    MaterialSettingsManager::instance().init();

    MaterialOverride ovr;
    ovr.bed_temp = 66;
    MaterialSettingsManager::instance().set_override("PLA", ovr);
    CHECK(overlay_type("PLA")["density"] == 1.3);
    CHECK(overlay_type("PLA")["bed"] == 66);
    CHECK_FALSE(Config::get_instance()->exists("/material_overrides"));

    MaterialSettingsManager::instance().clear_override("PLA");
    auto pla = overlay_type("PLA");
    REQUIRE(pla.is_object());
    CHECK(pla["density"] == 1.3);
    CHECK_FALSE(pla.contains("bed"));
    CHECK(find_material("PLA")->bed_temp == 60);
}

TEST_CASE_METHOD(MaterialSettingsFixture, "clearing a user-defined type keeps its definition",
                 "[material_settings]") {
    write_overlay(R"({"types": [{"name": "PEKK", "nozzle_min": 330, "nozzle_max": 360}]})");
    MaterialSettingsManager::instance().init();
    REQUIRE(MaterialSettingsManager::instance().has_override("PEKK"));

    MaterialSettingsManager::instance().clear_override("PEKK");
    CHECK(overlay_type("PEKK")["nozzle_min"] == 330);
    CHECK(find_material("PEKK")->nozzle_min == 330);
}

TEST_CASE_METHOD(MaterialSettingsFixture, "an unparseable overlay blocks the migration",
                 "[material_settings][migration]") {
    // Saving over it would replace the user's hand edits with the migrated
    // entries alone; settings keep the only copy until the file is fixed.
    std::ofstream(overlay_path()) << R"({"types": [ {"name": "PLA", )";
    Config::get_instance()->get_json("/material_overrides") =
        nlohmann::json::parse(R"({"PLA": {"bed_temp": 65}})");

    MaterialSettingsManager::instance().init();

    REQUIRE(Config::get_instance()->exists("/material_overrides"));
    CHECK(Config::get_instance()->get_json("/material_overrides")["PLA"]["bed_temp"] == 65);
    std::ifstream f(overlay_path());
    std::string body((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    CHECK(body == R"({"types": [ {"name": "PLA", )");
}

TEST_CASE_METHOD(MaterialSettingsFixture, "an empty overlay file does not block the migration",
                 "[material_settings][migration]") {
    // A zero-byte or whitespace-only file is an overlay nobody has written yet.
    const char* body = GENERATE("", " \n\t\r\n");
    std::ofstream(overlay_path()) << body;
    Config::get_instance()->get_json("/material_overrides") =
        nlohmann::json::parse(R"({"PLA": {"bed_temp": 65}})");

    MaterialSettingsManager::instance().init();

    CHECK_FALSE(Config::get_instance()->exists("/material_overrides"));
    CHECK(overlay_type("PLA")["bed"] == 65);
    CHECK(find_material("PLA")->bed_temp == 65);
}
