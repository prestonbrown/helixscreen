// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "config.h"
#include "hardware_role_registry.h"
#include "hardware_validator.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_fan_state.h"
#include "wizard_config_paths.h"

#include <algorithm>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

// Saves the guided role keys of the process-wide Config and restores them on scope exit.
namespace {
struct GuidedKeyStash {
    Config* cfg;
    std::vector<std::pair<std::string, std::string>> saved;
    explicit GuidedKeyStash(Config* c) : cfg(c) {
        for (const char* suffix :
             {helix::wizard::PART_FAN, helix::wizard::HOTEND_FAN, helix::wizard::CHAMBER_FAN,
              helix::wizard::EXHAUST_FAN, helix::wizard::kAuxFan, helix::wizard::HOTEND_HEATER,
              helix::wizard::BED_HEATER}) {
            std::string k = cfg->df() + suffix;
            saved.push_back({k, cfg->get<std::string>(k, "")});
        }
    }
    void clear_all() {
        for (const auto& kv : saved)
            cfg->set<std::string>(kv.first, std::string(""));
    }
    void set(const char* suffix, const std::string& v) {
        cfg->set<std::string>(cfg->df() + suffix, v);
    }
    ~GuidedKeyStash() {
        for (const auto& kv : saved)
            cfg->set<std::string>(kv.first, kv.second);
    }
};
} // namespace

TEST_CASE("resolve_role keeps a live choice, heals a stale one and never invents one",
          "[hwrole][resolve]") {
    using Id = HardwareRoleId;
    constexpr auto Resolved = RoleResolutionStatus::Resolved;
    constexpr auto Healed = RoleResolutionStatus::AutoHealed;
    constexpr auto Unresolved = RoleResolutionStatus::Unresolved;
    const struct {
        const char* name;
        Id id;
        const char* saved;
        std::vector<std::string> live;
        RoleResolutionStatus status;
        const char* object;
    } rows[] = {
        {"live saved value",
         Id::PartFan,
         "fan_generic Aux_Cooling_Fan",
         {"fan", "fan_generic Aux_Cooling_Fan"},
         Resolved,
         "fan_generic Aux_Cooling_Fan"},
        // Candidacy is not checked on a saved value that is live: it is the user's choice.
        {"saved wrong-category fan",
         Id::PartFan,
         "controller_fan Case_Fan",
         {"controller_fan Case_Fan", "heater_fan hotend_fan"},
         Resolved,
         "controller_fan Case_Fan"},
        {"stale output_pin, canonical fan",
         Id::PartFan,
         "output_pin fan0",
         {"fan", "heater_fan hotend_fan", "fan_generic Aux_Cooling_Fan"},
         Healed,
         "fan"},
        {"healed by guess",
         Id::PartFan,
         "output_pin fan0",
         {"fan_generic Aux_Cooling_Fan"},
         Healed,
         "fan_generic Aux_Cooling_Fan"},
        {"only wrong-category candidates",
         Id::PartFan,
         "output_pin fan0",
         {"controller_fan Case_Fan", "heater_fan hotend_fan"},
         Unresolved,
         ""},
        {"nothing live", Id::PartFan, "output_pin fan0", {}, Unresolved, ""},
        {"no bed-like heater", Id::BedHeater, "heater_bed", {"extruder"}, Unresolved, ""},
        {"canonical bed heater",
         Id::BedHeater,
         "heater_bed",
         {"extruder", "heater_bed"},
         Resolved,
         "heater_bed"},
        {"stale aux fan",
         Id::AuxFan,
         "fan_generic gone",
         {"fan_generic internal_fan"},
         Healed,
         "fan_generic internal_fan"},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const auto r = resolve_role(*role_descriptor(row.id), row.saved, row.live);
        CHECK(r.status == row.status);
        CHECK(r.object == row.object);
    }
}

TEST_CASE("resolve_role_from_config fills only configured roles and saves a heal when asked",
          "[hwrole][config]") {
    const auto* aux = role_descriptor(HardwareRoleId::AuxFan);
    REQUIRE(aux != nullptr);
    CHECK(std::string(aux->config_key) == "fans/aux");
    CHECK(std::string(aux->canonical_default).empty());

    Config* cfg = Config::get_instance();
    GuidedKeyStash stash(cfg);
    const std::vector<std::string> live = {"fan", "fan_generic internal_fan",
                                           "fan_generic chamber_fan"};
    const struct {
        const char* name;
        HardwareRoleId id;
        const char* key;
        const char* saved;
        bool persist;
        const char* result;
        const char* stored;
    } rows[] = {
        {"live aux fan", HardwareRoleId::AuxFan, helix::wizard::kAuxFan, "fan_generic internal_fan",
         false, "fan_generic internal_fan", "fan_generic internal_fan"},
        {"unconfigured aux fan", HardwareRoleId::AuxFan, helix::wizard::kAuxFan, "", false, "", ""},
        {"unconfigured chamber fan", HardwareRoleId::ChamberFan, helix::wizard::CHAMBER_FAN, "",
         false, "", ""},
        {"healed and saved", HardwareRoleId::PartFan, helix::wizard::PART_FAN, "output_pin fan0",
         true, "fan", "fan"},
        {"healed, not saved", HardwareRoleId::PartFan, helix::wizard::PART_FAN, "output_pin fan0",
         false, "fan", "output_pin fan0"},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        stash.clear_all();
        stash.set(row.key, row.saved);
        CHECK(resolve_role_from_config(row.id, cfg, live, row.persist) == row.result);
        CHECK(cfg->get<std::string>(cfg->df() + row.key, "") == row.stored);
    }

    // from_config is the batch discovery calls: a role it never asks for stays unresolved.
    stash.clear_all();
    stash.set(helix::wizard::kAuxFan, "fan_generic internal_fan");
    CHECK(FanRoleConfig::from_config(cfg, live).aux_fan == "fan_generic internal_fan");
}

namespace {

/// Saves the two heater role keys, restores them on scope exit.
struct HeaterRoleKeys {
    Config* cfg = Config::get_instance();
    std::string hotend_key = cfg->df() + helix::wizard::HOTEND_HEATER;
    std::string bed_key = cfg->df() + helix::wizard::BED_HEATER;
    std::string hotend_orig = cfg->get<std::string>(hotend_key, "");
    std::string bed_orig = cfg->get<std::string>(bed_key, "");
    ~HeaterRoleKeys() {
        cfg->set<std::string>(hotend_key, hotend_orig);
        cfg->set<std::string>(bed_key, bed_orig);
    }
    void set(const std::string& hotend, const std::string& bed) {
        cfg->set<std::string>(hotend_key, hotend);
        cfg->set<std::string>(bed_key, bed);
    }
};

} // namespace

TEST_CASE("heal_heater_roles replaces a stale saved role and nothing else", "[hwrole][config]") {
    HeaterRoleKeys keys;
    const struct {
        const char* name;
        const char* hotend;
        std::vector<std::string> live;
        bool healed;
    } rows[] = {
        {"stale hotend", "extruder9", {"extruder", "heater_bed"}, true},
        {"both resolve", "extruder", {"extruder", "heater_bed"}, false},
        {"bed-less printer keeps its bed role", "extruder", {"extruder"}, false},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        keys.set(row.hotend, "heater_bed");
        CHECK(helix::heal_heater_roles(keys.cfg, row.live) == row.healed);
        CHECK(keys.cfg->get<std::string>(keys.hotend_key, "") == "extruder");
        CHECK(keys.cfg->get<std::string>(keys.bed_key, "") == "heater_bed");
    }
    CHECK_FALSE(helix::heal_heater_roles(nullptr, {"extruder"}));
}

TEST_CASE("guess never returns a non-candidate", "[hwrole][guess]") {
    SECTION("a bed_fans fan is not a chamber fan") {
        const auto* desc = role_descriptor(HardwareRoleId::ChamberFan);
        CHECK(desc->guess({"fan", "fan_generic bed_fans"}).empty());
    }
    SECTION("a heat_fan fan_generic is not a hotend fan") {
        const auto* desc = role_descriptor(HardwareRoleId::HotendFan);
        CHECK(desc->guess({"fan", "fan_generic heat_fan"}).empty());
    }
    SECTION("a heater_generic named for e0 is not the hotend heater") {
        const auto* desc = role_descriptor(HardwareRoleId::HotendHeater);
        CHECK(desc->guess({"heater_bed", "heater_generic e0_block"}).empty());
    }
    SECTION("the part fan fallback skips auto-controlled fans") {
        const auto* desc = role_descriptor(HardwareRoleId::PartFan);
        CHECK(desc->guess({"controller_fan board", "temperature_fan chamber",
                           "fan_generic blower"}) == "fan_generic blower");
    }
    SECTION("every guess over a mixed list is accepted by its own predicate") {
        const std::vector<std::string> mixed = {
            "heater_fan hotend_fan", "controller_fan mcu_fan", "temperature_fan chamber",
            "fan_generic bed_fans",  "fan_generic heat_fan",   "fan_generic exhaust",
            "fan_generic aux",       "fan_generic nevermore",  "output_pin fan0"};
        for (const auto id :
             {HardwareRoleId::PartFan, HardwareRoleId::HotendFan, HardwareRoleId::ChamberFan,
              HardwareRoleId::ExhaustFan, HardwareRoleId::AuxFan}) {
            const auto* desc = role_descriptor(id);
            const std::string g = desc->guess(mixed);
            CHECK((g.empty() || desc->is_candidate(g)));
        }
    }
}

// A K1C on a modded Klipper config keeps the k1c preset's stock exhaust name,
// output_pin fan1, which this printer never had. Every boot() validates as
// discovery does, which records the hardware into the inventory.
TEST_CASE("settle_unreported_roles: settles only hardware this printer never reported",
          "[hwrole][settle]") {
    Config* cfg = Config::get_instance();
    const std::string hw_key = cfg->df() + "hardware";
    const nlohmann::json* hw_node = cfg->try_get_json(hw_key);
    const nlohmann::json saved_hw = hw_node ? *hw_node : nlohmann::json::object();
    cfg->set<nlohmann::json>(hw_key, nlohmann::json::object());
    GuidedKeyStash stash(cfg);
    stash.clear_all();
    stash.set(helix::wizard::EXHAUST_FAN, "output_pin fan1");
    stash.set(helix::wizard::PART_FAN, "fan");
    stash.set(helix::wizard::HOTEND_HEATER, "extruder");
    stash.set(helix::wizard::BED_HEATER, "heater_bed");
    const std::vector<std::string> fans = {"fan", "fan_generic chamber", "heater_fan hotend"};
    MoonrakerClientMock client;
    client.set_fans(fans);
    client.set_heaters({"extruder", "heater_bed"});
    const auto boot = [&] { return HardwareValidator().validate(cfg, client.hardware()); };
    const auto role = [&](const char* suffix) {
        return cfg->get<std::string>(cfg->df() + suffix, "?");
    };
    const auto reports_missing = [](const HardwareValidationResult& r, const std::string& name) {
        return std::any_of(r.expected_missing.begin(), r.expected_missing.end(),
                           [&](const HardwareIssue& i) { return i.hardware_name == name; });
    };

    SECTION("a preset fan the printer never had is settled") {
        boot(); // records the fans: the inventory now knows this printer's fans
        boot();
        CHECK(role(helix::wizard::EXHAUST_FAN).empty());
    }
    SECTION("a fan that went away keeps its role and is reported") {
        client.set_fans({"fan", "output_pin fan1"});
        boot();
        client.set_fans(fans);
        CHECK(reports_missing(boot(), "output_pin fan1"));
        CHECK(role(helix::wizard::EXHAUST_FAN) == "output_pin fan1");
    }
    SECTION("a bed heater that went away keeps its role and is reported") {
        boot();
        client.set_heaters({"extruder"});
        CHECK(reports_missing(boot(), "heater_bed"));
        CHECK(role(helix::wizard::BED_HEATER) == "heater_bed");
    }
    SECTION("with no record of this printer's fans nothing is settled") {
        client.set_fans({"fan"});
        CHECK_FALSE(helix::settle_unreported_roles(cfg, client.hardware(),
                                                   HardwareValidator::load_seen_hardware(cfg)));
        CHECK(role(helix::wizard::EXHAUST_FAN) == "output_pin fan1");
    }
    cfg->set<nlohmann::json>(hw_key, saved_hw);
}
