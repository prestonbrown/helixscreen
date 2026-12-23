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
