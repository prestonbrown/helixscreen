// SPDX-License-Identifier: GPL-3.0-or-later
//
// The power-loss recovery profile the app writes for the HelixPrint plugin
// (include/plr_profile.h): the printer database `plr` block, the resolution
// with the user's overrides, and the record shapes the plugin reads.

#include "plr_profile.h"
#include "printer_detector.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::PlrBackendKind;
using helix::PlrDbBlock;
using helix::PlrHomingCheck;
using helix::PlrUserOverride;
using helix::StorageHint;
using json = nlohmann::json;

namespace {

constexpr PlrHomingCheck kSafeHoming{true, false, true};
constexpr PlrHomingCheck kUnsafeHoming{false, false, true};
constexpr PlrHomingCheck kUnknownHoming{};

PlrDbBlock block(int tier, bool z_holds) {
    PlrDbBlock db;
    db.tier = tier;
    db.z_holds_unpowered = z_holds;
    return db;
}

} // namespace

TEST_CASE("plr_parse_db_block: absent, full and bad-typed blocks", "[plr][profile]") {
    CHECK_FALSE(helix::plr_parse_db_block(json{{"name", "X"}}).has_value());
    CHECK_FALSE(helix::plr_parse_db_block(json{{"plr", "tier 2"}}).has_value());

    auto full = helix::plr_parse_db_block(json{{"plr",
                                                {{"tier", 2},
                                                 {"backend", "qidi_print_state"},
                                                 {"storage", "emmc"},
                                                 {"z_holds_unpowered", true},
                                                 {"reason", "gantry_drops"},
                                                 {"xy_home_gcode", "G28 X0 Y0"},
                                                 {"z_lift_mm", 8.0},
                                                 {"purge_gcode", "PURGE"},
                                                 {"resume_skip_fraction", 0.25},
                                                 {"macro_vars", {{"M", {"a", "b"}}}}}}});
    REQUIRE(full.has_value());
    CHECK(full->tier == 2);
    CHECK(full->reason == std::optional<std::string>("gantry_drops"));
    CHECK(full->backend == PlrBackendKind::QidiPrintState);
    CHECK(full->storage == StorageHint::Emmc);
    CHECK(full->z_holds_unpowered);
    CHECK(full->xy_home_gcode == "G28 X0 Y0");
    CHECK(full->z_lift_mm == Catch::Approx(8.0f));
    CHECK(full->purge_gcode == std::optional<std::string>("PURGE"));
    CHECK(full->resume_skip_fraction == Catch::Approx(0.25f));
    CHECK(full->macro_vars.at("M") == std::vector<std::string>{"a", "b"});

    auto bad = helix::plr_parse_db_block(json{{"plr",
                                               {{"tier", "2"},
                                                {"backend", "marlin"},
                                                {"storage", 3},
                                                {"reason", 3},
                                                {"z_holds_unpowered", "yes"},
                                                {"xy_home_gcode", ""},
                                                {"z_lift_mm", -1},
                                                {"purge_gcode", 4},
                                                {"resume_skip_fraction", 2.0}}}});
    REQUIRE(bad.has_value());
    const PlrDbBlock defaults;
    CHECK(bad->tier == 0);
    CHECK_FALSE(bad->reason.has_value());
    CHECK(bad->backend == defaults.backend);
    CHECK(bad->storage == StorageHint::Unknown);
    CHECK_FALSE(bad->z_holds_unpowered);
    CHECK(bad->xy_home_gcode == "G28 X Y");
    CHECK(bad->z_lift_mm == Catch::Approx(defaults.z_lift_mm));
    CHECK_FALSE(bad->purge_gcode.has_value());
    CHECK(bad->resume_skip_fraction == Catch::Approx(0.0f));
    CHECK(helix::plr_parse_db_block(json{{"plr", {{"tier", 4}}}})->tier == 0);
    CHECK_FALSE(helix::plr_parse_db_block(json{{"plr", {{"reason", ""}}}})->reason.has_value());
}

TEST_CASE("plr_resolve_profile: tier from the database and the user", "[plr][profile]") {
    struct Row {
        std::optional<PlrDbBlock> db;
        std::optional<int> user_tier;
        std::optional<std::string> user_xy;
        PlrHomingCheck homing;
        int expected;
        bool guards = false; // a plugin that guards unlisted printers
    };
    const Row rows[] = {
        // unlisted printer: tier 0, rule 7
        {std::nullopt, std::nullopt, std::nullopt, kSafeHoming, 0},
        {block(1, false), std::nullopt, std::nullopt, kSafeHoming, 1},
        {block(2, true), std::nullopt, std::nullopt, kSafeHoming, 2},
        // tier 2 needs Z that holds unpowered
        {block(2, false), std::nullopt, std::nullopt, kSafeHoming, 1},
        // the user raises an unlisted printer with safe homing; tier 2 needs the
        // database to say Z holds unpowered, so a request for 2 stops at 1
        {std::nullopt, 1, std::nullopt, kSafeHoming, 1},
        {std::nullopt, 2, std::nullopt, kSafeHoming, 1},
        {block(1, false), 2, std::nullopt, kSafeHoming, 1},
        {block(2, false), 2, std::nullopt, kSafeHoming, 1},
        {block(1, true), 2, std::nullopt, kSafeHoming, 2},
        // homing the app cannot judge is unsafe for a raise
        {std::nullopt, 1, std::nullopt, kUnknownHoming, 0},
        {block(1, true), 2, std::nullopt, kUnknownHoming, 0},
        // ... but never for the database's own tier, which the plugin checks
        {block(2, true), std::nullopt, std::nullopt, kUnknownHoming, 2},
        // ... with unsafe homing and no override: off
        {std::nullopt, 1, std::nullopt, kUnsafeHoming, 0},
        // ... with unsafe homing and the user's own X/Y home command
        {std::nullopt, 1, std::string("G28 X Y Z0"), kUnsafeHoming, 1},
        {std::nullopt, 1, std::nullopt, PlrHomingCheck{false, true, false}, 1},
        // lowering is always allowed
        {block(2, true), 1, std::nullopt, kUnsafeHoming, 1},
        {block(2, true), 0, std::nullopt, kSafeHoming, 0},
        // tier 3 is reserved: a user cannot select it
        {block(1, false), 3, std::nullopt, kSafeHoming, 1},
        // a guarding plugin gives an unlisted printer tier 1, homing judged or not
        {std::nullopt, std::nullopt, std::nullopt, kSafeHoming, 1, true},
        {std::nullopt, std::nullopt, std::nullopt, kUnknownHoming, 1, true},
        // a listed block wins at any plugin version
        {block(0, false), std::nullopt, std::nullopt, kSafeHoming, 0, true},
        {block(2, true), std::nullopt, std::nullopt, kSafeHoming, 2, true},
    };
    for (const auto& row : rows) {
        PlrUserOverride user;
        user.tier = row.user_tier;
        user.xy_home_gcode = row.user_xy;
        CAPTURE(row.db ? row.db->tier : -1, row.user_tier.value_or(-1), row.homing.xy_home_safe,
                row.homing.has_xy_home_override, row.user_xy.value_or(""), row.guards);
        const auto p = helix::plr_resolve_profile(row.db, user, row.homing, row.guards);
        CHECK(p.tier == row.expected);
        CHECK(p.listed == row.db.has_value());
    }
}

TEST_CASE("plr_resolve_profile: user overrides fold into the profile", "[plr][profile]") {
    PlrDbBlock db = block(2, true);
    db.backend = PlrBackendKind::QidiPrintState;
    db.storage = StorageHint::Emmc;
    db.purge_gcode = "DB_PURGE";
    PlrUserOverride user;
    user.enabled = false;
    user.xy_home_gcode = "MY_HOME";
    user.purge_gcode = "MY_PURGE";
    user.resume_skip_fraction = 7.0f;
    auto p = helix::plr_resolve_profile(db, user, kSafeHoming, true);
    CHECK(p.backend == PlrBackendKind::QidiPrintState);
    CHECK(p.storage_hint == StorageHint::Emmc);
    CHECK(p.z_holds_unpowered);
    CHECK(p.xy_home_gcode == "MY_HOME");
    CHECK(p.purge_gcode == std::optional<std::string>("MY_PURGE"));
    CHECK(p.resume_skip_fraction == Catch::Approx(1.0f));
    CHECK(p.user_enabled == std::optional<bool>(false));

    auto plain = helix::plr_resolve_profile(db, PlrUserOverride{}, kSafeHoming, true);
    CHECK(plain.xy_home_gcode == "G28 X Y");
    CHECK(plain.purge_gcode == std::optional<std::string>("DB_PURGE"));
}

TEST_CASE("plr_profile_json and plr_user_json: the contract's shapes", "[plr][profile]") {
    PlrDbBlock db = block(2, true);
    db.backend = PlrBackendKind::QidiPrintState;
    db.storage = StorageHint::Emmc;
    db.macro_vars = {{"PRINT_START", {"bed"}}};
    json j = helix::plr_profile_json(
        helix::plr_resolve_profile(db, PlrUserOverride{}, kSafeHoming, true));
    CHECK(j == json{{"tier", 2},
                    {"backend", "qidi_print_state"},
                    {"storage_hint", "emmc"},
                    {"z_holds_unpowered", true},
                    {"xy_home_gcode", "G28 X Y"},
                    {"z_lift_mm", 5.0},
                    {"purge_gcode", nullptr},
                    {"resume_skip_fraction", 0.0},
                    {"macro_vars", {{"PRINT_START", {"bed"}}}},
                    {"listed", true},
                    {"reason", nullptr}});

    json unlisted = helix::plr_profile_json(
        helix::plr_resolve_profile(std::nullopt, PlrUserOverride{}, kSafeHoming, true));
    CHECK(unlisted["tier"] == 1);
    CHECK(unlisted["backend"] == "generic");
    CHECK(unlisted["storage_hint"] == "unknown");
    CHECK(unlisted["macro_vars"] == json::object());
    REQUIRE(unlisted.contains("listed"));
    CHECK(unlisted["listed"] == false);
    CHECK(unlisted["reason"].is_null());

    PlrDbBlock excluded = block(0, false);
    excluded.reason = "gantry_drops";
    json ex = helix::plr_profile_json(
        helix::plr_resolve_profile(excluded, PlrUserOverride{}, kSafeHoming, true));
    CHECK(ex["tier"] == 0);
    REQUIRE(ex.contains("listed"));
    CHECK(ex["listed"] == true);
    CHECK(ex["reason"] == "gantry_drops");

    CHECK(helix::plr_user_json(true) == json{{"enabled", true}});
}

TEST_CASE("plr_profile_json: a purge, a reason and several macros round-trip whole",
          "[plr][profile]") {
    PlrDbBlock db = block(1, false);
    db.backend = PlrBackendKind::Vendor;
    db.storage = StorageHint::Nand;
    db.xy_home_gcode = "G28 X Y";
    db.z_lift_mm = 2.5f;
    db.purge_gcode = "PURGE_LINE";
    db.resume_skip_fraction = 0.25f;
    db.macro_vars = {{"PRINT_START", {"bed", "chamber"}}, {"M600", {}}};
    db.reason = "firmware_recovery";
    CHECK(helix::plr_profile_json(
              helix::plr_resolve_profile(db, PlrUserOverride{}, kSafeHoming, true)) ==
          json{{"tier", 1},
               {"backend", "vendor"},
               {"storage_hint", "nand"},
               {"z_holds_unpowered", false},
               {"xy_home_gcode", "G28 X Y"},
               {"z_lift_mm", 2.5},
               {"purge_gcode", "PURGE_LINE"},
               {"resume_skip_fraction", 0.25},
               {"macro_vars", {{"PRINT_START", {"bed", "chamber"}}, {"M600", json::array()}}},
               {"listed", true},
               {"reason", "firmware_recovery"}});
    CHECK(helix::plr_user_json(false) == json{{"enabled", false}});
}

TEST_CASE("Printer database: each design's power-loss listing", "[plr][profile]") {
    struct Row {
        const char* name;
        bool listed;
        int tier;
        const char* reason;
        PlrBackendKind backend;
    };
    const auto vendor = PlrBackendKind::Vendor;
    const auto generic = PlrBackendKind::Generic;
    const char* drops = "gantry_drops";
    const char* delta = "delta_kinematics";
    const char* own = "firmware_recovery";
    const Row rows[] = {
        {"Qidi Q2", true, 2, nullptr, PlrBackendKind::QidiPrintState},
        // designs that cannot resume at tier 1
        {"Voron 2.4", true, 0, drops, generic},
        {"PFA Micron", true, 0, drops, generic},
        {"FLSUN V400", true, 0, delta, generic},
        {"FLSUN Super Racer", true, 0, delta, generic},
        {"FLSUN Delta", true, 0, delta, generic},
        {"FLSUN S1 / S1 Pro", true, 0, delta, generic},
        {"FLSUN T1 Pro", true, 0, delta, generic},
        {"Doron Velta", true, 0, delta, generic},
        {"Venture Delta", true, 0, delta, generic},
        // a firmware's own recovery keeps the plugin out
        {"Creality K1", true, 0, own, vendor},
        {"Creality K1C", true, 0, own, vendor},
        {"Creality K1 Max", true, 0, own, vendor},
        {"Creality K1 SE", true, 0, own, vendor},
        {"Creality K2 Plus", true, 0, own, vendor},
        {"Creality K2 Plus (Jacobean firmware)", true, 0, own, vendor},
        {"Creality K2 Pro (Jacobean firmware)", true, 0, own, vendor},
        {"Creality Hi", true, 0, own, vendor},
        {"Creality Ender-3 V3", true, 0, own, vendor},
        {"Creality Ender-3 V3 KE", true, 0, own, vendor},
        {"Snapmaker U1", true, 0, own, vendor},
        {"Qidi Plus 4", true, 0, own, vendor},
        {"Qidi Q1 Pro", true, 0, own, vendor},
        {"Qidi Max 4", true, 0, own, vendor},
        {"Qidi Plus 5", true, 0, own, vendor},
        {"Qidi X-Max 3", true, 0, own, vendor},
        // Lead screws hold the SV08's leveled gantry; the listing keeps the plugin's gantry
        // check for unlisted printers from refusing it.
        {"Sovol SV08", true, 1, nullptr, generic},
        {"Sovol SV08 Max", true, 1, nullptr, generic},
        // no block: the tier 1 default (#1863)
        {"Voron 0.2", false, 1, nullptr, generic},
        {"Voron Trident", false, 1, nullptr, generic},
        {"Creality Ender 3", false, 1, nullptr, generic},
        {"RatRig V-Core 3", false, 1, nullptr, generic},
        {"No Such Printer", false, 1, nullptr, generic},
    };
    for (const auto& row : rows) {
        CAPTURE(row.name);
        const auto db = PrinterDetector::get_plr_block(row.name);
        CHECK(db.has_value() == row.listed);
        const auto p = helix::plr_resolve_profile(db, PlrUserOverride{}, kSafeHoming, true);
        CHECK(p.tier == row.tier);
        CHECK(p.backend == row.backend);
        CHECK(p.listed == row.listed);
        if (row.backend == PlrBackendKind::QidiPrintState) {
            CHECK(p.storage_hint == StorageHint::Emmc);
        }
        if (db) {
            CHECK(db->reason.value_or("") == std::string(row.reason ? row.reason : ""));
        }
    }
}

TEST_CASE("plr_resolve_profile: a printer without a block gets the generic profile",
          "[plr][profile]") {
    const auto p = helix::plr_resolve_profile(std::nullopt, PlrUserOverride{}, kSafeHoming, true);
    CHECK(p.tier == helix::kPlrUnlistedTier);
    CHECK(p.backend == PlrBackendKind::Generic);
    CHECK_FALSE(p.z_holds_unpowered);
    CHECK(p.storage_hint == StorageHint::Unknown);
}
