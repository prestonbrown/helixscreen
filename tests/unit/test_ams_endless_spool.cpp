// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_endless_spool.cpp
 * @brief The shared endless-spool abstraction: types, projection, base-class
 *        validation/reset, per-backend capability states and eligibility.
 */

#include "../test_helpers/backend_user_edit.h"
#include "ams_backend_afc.h"
#include "ams_backend_happy_hare.h"
#include "ams_backend_mock.h"
#include "ams_types.h"
#include "filament_database.h"
#include "filament_variants.h"
#include "test_helpers/afc_test_access.h"
#include "test_helpers/happy_hare_test_access.h"

#include <algorithm>
#include <cctype>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::printer;

// Group model + the single group-to-edge projection

TEST_CASE("Endless spool config models groups, not single successors",
          "[ams][endless_spool][types][projection]") {
    struct Group {
        std::vector<int> members;
        bool ordered;
    };
    struct Row {
        const char* name;
        EndlessSpoolConfig cfg;
        int slots;
        std::vector<Group> groups;
        std::vector<int> edges;
    };
    auto from_edges = endless_spool_config_from_edges;
    auto from_groups = endless_spool_config_from_groups;
    const EndlessSpoolConfig chain{{{.id = -1, .members = {0, 1, 2}, .ordered = true}}};
    const EndlessSpoolConfig overlapping{{{.id = -1, .members = {0, 1}, .ordered = true},
                                          {.id = -1, .members = {1, 2}, .ordered = true},
                                          {.id = 9, .members = {3, 4, 5}, .ordered = false}}};
    const EndlessSpoolConfig outside{{{.id = -1, .members = {9, 10}, .ordered = true}}};

    const Row rows[] = {
        {"AFC edges are ordered pairs",
         from_edges({2, -1, -1, 0}),
         4,
         {{{0, 2}, true}, {{3, 0}, true}},
         {2, -1, -1, 0}},
        {"a self-edge is not a group", from_edges({0, -1}), 2, {}, {-1, -1}},
        {"two lanes sharing a backup stay two groups",
         from_edges({2, 2, -1}),
         3,
         {{{0, 2}, true}, {{1, 2}, true}},
         {2, 2, -1}},
        {"one unordered group per group id",
         from_groups({0, 0, 1, 1}),
         4,
         {{{0, 1}, false}, {{2, 3}, false}},
         {1, 0, 3, 2}},
        // Happy Hare gives each gate of an ungrouped MMU its own id.
        {"a group of one backs nothing up", from_groups({0, 1, 2, 3}), 4, {}, {-1, -1, -1, -1}},
        {"ungrouped gates are left out",
         from_groups({-1, -1, 5, 5}),
         4,
         {{{2, 3}, false}},
         {-1, -1, 3, 2}},
        // One group, projected as a ring: no gate is everyone's backup.
        {"a four-gate group is one group",
         from_groups({7, 7, 7, 7}),
         4,
         {{{0, 1, 2, 3}, false}},
         {1, 2, 3, 0}},
        {"an ordered chain ends at its tail", chain, 3, {{{0, 1, 2}, true}}, {1, 2, -1}},
        {"overlapping groups",
         overlapping,
         6,
         {{{0, 1}, true}, {{1, 2}, true}, {{3, 4, 5}, false}},
         {1, 2, -1, 4, 5, 3}},
        {"members out of range are ignored", outside, 2, {{{9, 10}, true}}, {-1, -1}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        REQUIRE(row.cfg.groups.size() == row.groups.size());
        for (size_t i = 0; i < row.groups.size(); ++i) {
            CHECK(row.cfg.groups[i].members == row.groups[i].members);
            CHECK(row.cfg.groups[i].ordered == row.groups[i].ordered);
        }
        CHECK(endless_spool_backup_edges(row.cfg, row.slots) == row.edges);
        for (int slot = 0; slot < row.slots; ++slot) {
            CHECK(endless_spool_backup_for(row.cfg, slot) == row.edges[static_cast<size_t>(slot)]);
        }
        CHECK(endless_spool_backup_for(row.cfg, -1) == -1);
        CHECK(endless_spool_backup_edges(row.cfg, 0).empty());
    }
}

// Base class: one set of guards, one reset loop, one eligibility default

namespace {

/// Editable endless spool with no slot count yet: up, but its lanes not parsed.
class SlotlessEditableBackend : public AmsBackendMock {
  public:
    SlotlessEditableBackend() : AmsBackendMock(4) {}

    AmsSystemInfo get_system_info() const override {
        AmsSystemInfo info = AmsBackendMock::get_system_info();
        info.total_slots = 0;
        return info;
    }

    AmsError apply_endless_spool_backup(int slot_index, int backup_slot) override {
        ++writes;
        return AmsBackendMock::apply_endless_spool_backup(slot_index, backup_slot);
    }

    /// The protected accessor reset_endless_spool() loops over.
    int slot_count() const {
        return endless_spool_slot_count();
    }

    int writes = 0;
};

} // namespace

TEST_CASE("Base class owns endless spool validation", "[ams][endless_spool][interface]") {
    AmsBackendMock backend(4);
    backend.set_operation_delay(0);
    REQUIRE(backend.start());

    const auto caps = backend.get_endless_spool_capabilities();
    CHECK(caps.availability == EndlessSpoolAvailability::Available);
    CHECK(caps.enabled == EndlessSpoolEnabled::On);
    CHECK(caps.editability == EndlessSpoolEditability::PerSlot);
    CHECK(caps.editable());

    REQUIRE(backend.set_endless_spool_backup(1, 3));

    struct Row {
        const char* name;
        int slot;
        int backup;
    };
    const Row rejected[] = {
        {"source past the end", 99, 2}, {"source -1", -1, 2},
        {"source -2", -2, 2},           {"backup past the end", 0, 99},
        {"backup below -1", 0, -2},     {"a lane as its own backup", 1, 1},
    };
    for (const auto& row : rejected) {
        INFO(row.name);
        const auto result = backend.set_endless_spool_backup(row.slot, row.backup);
        CHECK_FALSE(result);
        CHECK(result.result == AmsResult::INVALID_SLOT);
    }
    // No rejected write moved what was accepted, and -1 (no backup) is legal.
    CHECK(endless_spool_backup_for(backend.get_endless_spool_config(), 1) == 3);
    CHECK(backend.set_endless_spool_backup(0, -1));

    backend.set_endless_spool_editable(false);
    const auto read_only = backend.get_endless_spool_capabilities();
    REQUIRE(read_only.available());
    REQUIRE_FALSE(read_only.editable());
    const auto refused = backend.set_endless_spool_backup(0, 2);
    CHECK(refused.result == AmsResult::NOT_SUPPORTED);
    CHECK(refused.user_msg == endless_spool_restriction_text(read_only.restriction));

    backend.set_endless_spool_supported(false);
    const auto unsupported = backend.get_endless_spool_capabilities();
    CHECK(unsupported.availability == EndlessSpoolAvailability::Unsupported);
    CHECK_FALSE(unsupported.editable());
    CHECK(backend.set_endless_spool_backup(0, 2).result == AmsResult::NOT_SUPPORTED);

    backend.stop();
}

TEST_CASE("Base reset loop clears every slot, or none when read-only",
          "[ams][endless_spool][interface][reset]") {
    AmsBackendMock backend(4);
    backend.set_operation_delay(0);
    REQUIRE(backend.start());

    REQUIRE(backend.set_endless_spool_backup(0, 1));
    REQUIRE(backend.set_endless_spool_backup(2, 3));
    REQUIRE_FALSE(backend.get_endless_spool_config().empty());
    CHECK(backend.reset_endless_spool());
    CHECK(backend.get_endless_spool_config().empty());

    REQUIRE(backend.set_endless_spool_backup(0, 1));
    backend.set_endless_spool_editable(false);
    const auto result = backend.reset_endless_spool();
    CHECK(result.result == AmsResult::NOT_SUPPORTED);
    CHECK(endless_spool_backup_for(backend.get_endless_spool_config(), 0) == 1);

    backend.stop();
}

// A silent success behind the destructive Reset confirmation would look like a
// working reset, so a backend with no slot count yet refuses.
TEST_CASE("reset_endless_spool refuses a backend with no slot count",
          "[ams][endless_spool][reset]") {
    SlotlessEditableBackend backend;
    REQUIRE(backend.get_endless_spool_capabilities().editable());
    REQUIRE(backend.slot_count() == 0);

    const auto result = backend.reset_endless_spool();
    CHECK_FALSE(result.success());
    CHECK(result.result == AmsResult::NOT_SUPPORTED);
    CHECK_FALSE(result.user_msg.empty());
    CHECK(backend.writes == 0);

    const auto sibling = backend.set_endless_spool_backup(0, -1);
    CHECK_FALSE(sibling.success());
    CHECK(sibling.result == result.result);
}

TEST_CASE("Backup eligibility separates a grade change from a material mismatch",
          "[ams][endless_spool][eligibility][grade]") {
    AmsBackendMock backend(4);
    backend.set_operation_delay(0);
    REQUIRE(backend.start());

    auto set_material = [&backend](int slot, const char* material) {
        SlotInfo info = backend.get_slot_info(slot);
        info.material = material;
        REQUIRE(helix::test::apply_edit(backend, slot, info));
    };

    set_material(0, "PLA");
    set_material(1, "PLA");
    set_material(2, "PLA-CF");
    set_material(3, "ABS");

    SECTION("same polymer, same grade is plainly eligible") {
        CHECK(backend.endless_spool_backup_eligibility(0, 1) == BackupEligibility::Eligible);
    }

    SECTION("same polymer, filled grade is its own verdict") {
        // Not Incompatible: an endless-spool swap exists to keep the print
        // alive, and PLA-CF behind PLA prints. Not Eligible either: it is
        // abrasive and slower, and the swap happens mid-print with nobody
        // watching. The UI tags it and lets the user decide.
        CHECK(backend.endless_spool_backup_eligibility(0, 2) == BackupEligibility::GradeDiffers);
        // Symmetric - the question is "do these differ", not which is filled.
        CHECK(backend.endless_spool_backup_eligibility(2, 0) == BackupEligibility::GradeDiffers);
    }

    SECTION("a different polymer is still incompatible") {
        CHECK(backend.endless_spool_backup_eligibility(0, 3) == BackupEligibility::Incompatible);
    }

    SECTION("an unlabelled lane stays eligible") {
        set_material(1, "");
        CHECK(backend.endless_spool_backup_eligibility(0, 1) == BackupEligibility::Eligible);
    }

    SECTION("a lane is never its own backup, and out-of-range is refused") {
        CHECK(backend.endless_spool_backup_eligibility(0, 0) == BackupEligibility::Incompatible);
        CHECK(backend.endless_spool_backup_eligibility(-1, 0) == BackupEligibility::Incompatible);
        CHECK(backend.endless_spool_backup_eligibility(0, -1) == BackupEligibility::Incompatible);
    }

    SECTION("a decorated product name is not a free pass") {
        // are_materials_compatible() would call this pair compatible, because
        // "PLA SnapSpeed" is not a row in the material-type table.
        set_material(0, "PLA SnapSpeed");
        CHECK(backend.endless_spool_backup_eligibility(0, 3) == BackupEligibility::Incompatible);
        CHECK(backend.endless_spool_backup_eligibility(0, 1) == BackupEligibility::Eligible);
    }

    backend.stop();
}

// AFC - PerSlot, always enabled, SET_RUNOUT transport

namespace helix {

class AmsBackendAfcEndlessSpoolHelper : public AmsBackendAfc {
  public:
    AmsBackendAfcEndlessSpoolHelper() : AmsBackendAfc(nullptr, nullptr) {}

    void initialize_test_lanes(int count) {
        system_info_.units.clear();
        system_info_.total_slots = count;
        std::vector<std::string> names;

        AmsUnit unit;
        unit.unit_index = 0;
        unit.name = "AFC Test Unit";
        unit.slot_count = count;
        unit.first_slot_global_index = 0;

        for (int i = 0; i < count; ++i) {
            std::string name = "lane" + std::to_string(i + 1);
            names.push_back(name);

            SlotInfo slot;
            slot.slot_index = i;
            slot.global_index = i;
            slot.status = SlotStatus::AVAILABLE;
            slot.mapped_tool = i;
            unit.slots.push_back(slot);
        }

        system_info_.units.push_back(unit);
        AfcTestAccess::slots(*this).initialize("AFC Test Unit", names);
    }

    // G-code capture for verification
    std::vector<std::string> captured_gcodes;
    AmsError gcode_result = AmsErrorHelper::success();

    AmsError execute_gcode(const std::string& gcode) override {
        captured_gcodes.push_back(gcode);
        return gcode_result;
    }

    bool has_gcode_containing(const std::string& substring) const {
        return std::any_of(
            captured_gcodes.begin(), captured_gcodes.end(),
            [&](const std::string& gc) { return gc.find(substring) != std::string::npos; });
    }

    void clear_gcodes() {
        captured_gcodes.clear();
    }
};
} // namespace helix

TEST_CASE("AFC endless spool - per-slot, always on", "[ams][endless_spool][afc]") {
    AmsBackendAfcEndlessSpoolHelper helper;
    helper.initialize_test_lanes(4);

    SECTION("capability state") {
        auto caps = helper.get_endless_spool_capabilities();

        CHECK(caps.availability == EndlessSpoolAvailability::Available);
        // AFC has no on/off switch - a lane names a runout lane or it does not.
        CHECK(caps.enabled == EndlessSpoolEnabled::On);
        CHECK(caps.editability == EndlessSpoolEditability::PerSlot);
        CHECK(caps.restriction == EndlessSpoolRestriction::None);
        CHECK(caps.editable());
    }

    SECTION("no lanes configured means an empty relation") {
        CHECK(helper.get_endless_spool_config().empty());
    }

    SECTION("set sends SET_RUNOUT and records the edge") {
        auto result = helper.set_endless_spool_backup(0, 2);

        REQUIRE(result);
        CHECK(helper.has_gcode_containing("SET_RUNOUT"));
        CHECK(helper.has_gcode_containing("LANE=lane1"));
        CHECK(helper.has_gcode_containing("RUNOUT=lane3"));
        CHECK(endless_spool_backup_for(helper.get_endless_spool_config(), 0) == 2);
    }

    SECTION("clearing sends RUNOUT=NONE") {
        REQUIRE(helper.set_endless_spool_backup(0, 2));
        helper.clear_gcodes();

        auto result = helper.set_endless_spool_backup(0, -1);
        REQUIRE(result);
        CHECK(helper.has_gcode_containing("SET_RUNOUT LANE=lane1 RUNOUT=NONE"));
        CHECK(endless_spool_backup_for(helper.get_endless_spool_config(), 0) == -1);
    }

    SECTION("a rejected G-code leaves the registry alone") {
        // The registry is written only after the send succeeds: a printer that
        // refuses the command must not leave the UI drawing an arrow the hardware
        // never had.
        helper.gcode_result = AmsErrorHelper::command_failed("SET_RUNOUT", "unknown command");

        auto result = helper.set_endless_spool_backup(1, 3);
        CHECK_FALSE(result);
        CHECK(helper.get_endless_spool_config().empty());
        CHECK(endless_spool_backup_for(helper.get_endless_spool_config(), 1) == -1);
    }

    SECTION("reset comes from the base and clears every lane") {
        REQUIRE(helper.set_endless_spool_backup(0, 1));
        REQUIRE(helper.set_endless_spool_backup(2, 3));
        helper.clear_gcodes();

        auto result = helper.reset_endless_spool();
        CHECK(result);
        CHECK(helper.get_endless_spool_config().empty());
        // One SET_RUNOUT ... RUNOUT=NONE per lane.
        CHECK(helper.captured_gcodes.size() == 4);
        CHECK(std::all_of(
            helper.captured_gcodes.begin(), helper.captured_gcodes.end(),
            [](const std::string& gc) { return gc.find("RUNOUT=NONE") != std::string::npos; }));
    }
}

// Happy Hare - Group editing, gated on the ENABLE bit

namespace helix {

class AmsBackendHappyHareEndlessSpoolHelper : public AmsBackendHappyHare {
  public:
    AmsBackendHappyHareEndlessSpoolHelper() : AmsBackendHappyHare(nullptr, nullptr) {}

    void initialize_test_gates(int count) {
        system_info_.units.clear();
        system_info_.total_slots = count;
        // Happy Hare's endless spool must be ON for GROUPS= to be honored; the
        // real backend reads this from mmu.endless_spool_enabled.
        system_info_.endless_spool_enabled = true;

        AmsUnit unit;
        unit.unit_index = 0;
        unit.name = "Happy Hare MMU";
        unit.slot_count = count;
        unit.first_slot_global_index = 0;

        for (int i = 0; i < count; ++i) {
            SlotInfo slot;
            slot.slot_index = i;
            slot.global_index = i;
            slot.status = SlotStatus::AVAILABLE;
            slot.mapped_tool = i;
            slot.endless_spool_group = -1; // No group by default
            unit.slots.push_back(slot);
        }

        system_info_.units.push_back(unit);

        // Initialize SlotRegistry to match
        std::vector<std::string> slot_names;
        for (int i = 0; i < count; ++i) {
            slot_names.push_back(std::to_string(i));
        }
        HappyHareTestAccess::slots(*this).initialize("MMU", slot_names);
        for (int i = 0; i < count; ++i) {
            auto* entry = HappyHareTestAccess::slots(*this).get_mut(i);
            if (entry) {
                entry->info.status = SlotStatus::AVAILABLE;
                entry->info.endless_spool_group = -1;
            }
        }
    }

    void set_endless_spool_groups(const std::vector<int>& groups) {
        // Simulate data from printer.mmu.endless_spool_groups via registry
        for (size_t i = 0; i < groups.size(); ++i) {
            auto* entry = HappyHareTestAccess::slots(*this).get_mut(static_cast<int>(i));
            if (entry) {
                entry->info.endless_spool_group = groups[i];
            }
        }
    }

    void set_enabled(bool enabled) {
        system_info_.endless_spool_enabled = enabled;
    }

    void set_v4(bool v4) {
        HappyHareTestAccess::machine_layout(*this).v4 = v4;
    }

    void add_second_unit() {
        AmsUnit unit;
        unit.unit_index = 1;
        unit.name = "MMU Unit 2";
        unit.slot_count = 4;
        unit.first_slot_global_index = 4;
        system_info_.units.push_back(unit);
    }

    // Capture G-code instead of dispatching to a (null) Moonraker API.
    std::vector<std::string> captured_gcodes;
    AmsError execute_gcode(const std::string& gcode) override {
        captured_gcodes.push_back(gcode);
        return AmsErrorHelper::success();
    }
    bool has_gcode(const std::string& expected) const {
        return std::find(captured_gcodes.begin(), captured_gcodes.end(), expected) !=
               captured_gcodes.end();
    }
};
} // namespace helix

TEST_CASE("Happy Hare endless spool - group editing", "[ams][endless_spool][happy_hare]") {
    AmsBackendHappyHareEndlessSpoolHelper helper;
    helper.initialize_test_gates(4);

    SECTION("capability state on a single unit with the feature on") {
        auto caps = helper.get_endless_spool_capabilities();

        CHECK(caps.availability == EndlessSpoolAvailability::Available);
        CHECK(caps.enabled == EndlessSpoolEnabled::On);
        // A write rewrites the whole gate->group array, so this is Group, not
        // PerSlot: editing one gate can move another gate's relation.
        CHECK(caps.editability == EndlessSpoolEditability::Group);
        CHECK(caps.restriction == EndlessSpoolRestriction::None);
    }

    SECTION("the ENABLE bit is reported, not silently forced") {
        helper.set_enabled(false);
        auto caps = helper.get_endless_spool_capabilities();

        CHECK(caps.available());
        CHECK(caps.enabled == EndlessSpoolEnabled::Off);
        // Still Group-editable as a shape; the transport is what refuses.
        CHECK(caps.editability == EndlessSpoolEditability::Group);
    }

    SECTION("a second unit leaves the machine-wide groups editable") {
        helper.add_second_unit();
        auto caps = helper.get_endless_spool_capabilities();

        CHECK(caps.editability == EndlessSpoolEditability::Group);
        CHECK(caps.restriction == EndlessSpoolRestriction::None);
        CHECK(caps.switchable);
    }

    SECTION("groups arrive from the registry as groups") {
        helper.set_endless_spool_groups({0, 0, 1, 1});
        auto cfg = helper.get_endless_spool_config();

        REQUIRE(cfg.groups.size() == 2);
        CHECK(cfg.groups[0].members == std::vector<int>{0, 1});
        CHECK(cfg.groups[1].members == std::vector<int>{2, 3});
        CHECK_FALSE(cfg.groups[0].ordered);
    }

    SECTION("set sends GROUPS without ENABLE=") {
        // Gates start ungrouped -> standalone ids 0,1,2,3; joining gate 0 to gate
        // 2's group yields 2,1,2,3.
        auto result = helper.set_endless_spool_backup(0, 2);

        CHECK(result.success());
        CHECK(helper.has_gcode("MMU_ENDLESS_SPOOL QUIET=1 GROUPS=2,1,2,3"));
        // ENABLE=1 on an edit would turn the feature on as a side effect.
        for (const auto& gc : helper.captured_gcodes) {
            CHECK(gc.find("ENABLE=") == std::string::npos);
        }
    }

    SECTION("v3 with endless spool off refuses the edit, since v3 drops GROUPS then") {
        helper.set_enabled(false);

        auto result = helper.set_endless_spool_backup(0, 2);
        CHECK_FALSE(result);
        CHECK(result.result == AmsResult::WRONG_STATE);
        CHECK(helper.captured_gcodes.empty());
    }

    SECTION("v4 with endless spool off stores GROUPS without switching it on") {
        helper.set_v4(true);
        helper.set_enabled(false);

        auto result = helper.set_endless_spool_backup(0, 2);
        CHECK(result.success());
        REQUIRE(helper.captured_gcodes.size() == 1);
        CHECK(helper.captured_gcodes[0] == "MMU_ENDLESS_SPOOL QUIET=1 GROUPS=2,1,2,3");
    }

    SECTION("reset keeps the firmware primitive, including its required ENABLE=1") {
        // Required, and NOT a lasting side effect: cmd_MMU_ENDLESS_SPOOL
        // early-returns before honoring RESET while disabled, and
        // _reset_endless_spool() then persists default_endless_spool_enabled over
        // the momentary enable.
        auto result = helper.reset_endless_spool();
        CHECK(result);
        CHECK(helper.has_gcode("MMU_ENDLESS_SPOOL ENABLE=1 RESET=1 QUIET=1"));
        CHECK(helper.captured_gcodes.size() == 1);
    }

    SECTION("uninitialised registry is NotReady, not editable") {
        AmsBackendHappyHareEndlessSpoolHelper fresh;
        auto caps = fresh.get_endless_spool_capabilities();

        CHECK(caps.available());
        CHECK(caps.editability == EndlessSpoolEditability::ReadOnly);
        CHECK(caps.restriction == EndlessSpoolRestriction::NotReady);
        CHECK(caps.enabled == EndlessSpoolEnabled::Unknown);
        CHECK(fresh.get_endless_spool_config().empty());
    }
}

// The status line: capability enums to one bindable code and one sentence. The
// unit-test binary loads no translation pack, so the text is the English source.

TEST_CASE("endless_spool_status turns capabilities into a status line",
          "[ams][endless_spool][status][1250]") {
    using A = EndlessSpoolAvailability;
    using E = EndlessSpoolEnabled;
    using R = EndlessSpoolRestriction;
    using K = EndlessSpoolStatusKind;
    static_assert(static_cast<int>(K::Hidden) == 0, "the XML hides the row on 0");

    struct Row {
        const char* name;
        A availability;
        E enabled;
        R restriction;
        const char* provider;
        bool loaded_only;
        K kind;
        const char* has;   ///< "" for no requirement
        const char* lacks; ///< "" for no requirement
    };
    const Row rows[] = {
        {"unsupported", A::Unsupported, E::Unknown, R::None, "", false, K::Hidden, "", ""},
        {"unsupported beats a stale enable bit", A::Unsupported, E::On, R::None, "", false,
         K::Hidden, "", ""},
        {"on", A::Available, E::On, R::None, "", false, K::On, "Switches", ""},
        {"off", A::Available, E::Off, R::None, "", false, K::Off, "Will not switch", ""},
        // Never read is not the same promise as off.
        {"unknown", A::Available, E::Unknown, R::None, "", false, K::Unknown, "unknown",
         "not switch"},
        {"on with no backup", A::Available, E::OnWithoutBackup, R::FirmwareManaged, "", false,
         K::OnWithoutBackup, "firmware chooses", "Switches to another spool"},
        {"no backup for the loaded lane only", A::Available, E::OnWithoutBackup, R::None, "", true,
         K::OnWithoutBackup, "loaded", "no two slots"},
        {"firmware chooses", A::Available, E::On, R::FirmwareManaged, "", false, K::On,
         "\nThe printer's firmware chooses", ""},
        {"needs a named package", A::RequiresPlugin, E::Off, R::PluginMissing, "lessWaste", false,
         K::NeedsPlugin, "lessWaste", "{}"},
        {"needs a package, unnamed", A::RequiresPlugin, E::Off, R::PluginMissing, "", false,
         K::NeedsPlugin, "package", "{}"},
        {"a live package is named", A::Available, E::On, R::PluginReadOnly, "bambufy", false, K::On,
         "(bambufy)", ""},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        EndlessSpoolCapabilities caps;
        caps.availability = row.availability;
        caps.enabled = row.enabled;
        caps.restriction = row.restriction;
        caps.provider = row.provider;
        caps.backup_loaded_only = row.loaded_only;
        const auto status = endless_spool_status(caps);

        CHECK(status.kind == row.kind);
        CHECK(status.text.empty() == (row.kind == K::Hidden));
        if (*row.has) {
            CHECK(status.text.find(row.has) != std::string::npos);
        }
        if (*row.lacks) {
            CHECK(status.text.find(row.lacks) == std::string::npos);
        }
    }

    // Every corner has text exactly when it has a visible kind.
    for (auto avail : {A::Unsupported, A::RequiresPlugin, A::Available}) {
        for (auto en : {E::Unknown, E::Off, E::On, E::OnWithoutBackup}) {
            for (auto restr : {R::None, R::GroupsFollowSlots, R::FirmwareManaged, R::NotReady,
                               R::PluginMissing, R::PluginReadOnly}) {
                for (const char* prov : {"", "lessWaste"}) {
                    EndlessSpoolCapabilities caps;
                    caps.availability = avail;
                    caps.enabled = en;
                    caps.restriction = restr;
                    caps.provider = prov;
                    const auto status = endless_spool_status(caps);

                    CHECK((status.kind == K::Hidden) == status.text.empty());
                    CHECK(status.text.find("{}") == std::string::npos);
                    CHECK(status.text.size() < 384); // AmsState's buffer
                }
            }
        }
    }
}

// The AMS panel's chip - which lanes pair, or why none will switch

namespace {

EndlessSpoolGroup unordered_group(std::vector<int> members) {
    EndlessSpoolGroup g;
    g.members = std::move(members);
    g.ordered = false;
    return g;
}

EndlessSpoolGroup ordered_group(std::vector<int> members) {
    EndlessSpoolGroup g;
    g.members = std::move(members);
    g.ordered = true;
    return g;
}

/// Lanes named as a CFS badges them: 1-based.
std::string badge(int slot) {
    return std::to_string(slot + 1);
}

EndlessSpoolChip chip_for(const EndlessSpoolConfig& cfg, int slot_count = 4,
                          EndlessSpoolStatusKind kind = EndlessSpoolStatusKind::On) {
    return endless_spool_chip(kind, cfg, slot_count, badge);
}

} // namespace

TEST_CASE("Endless spool chip: names which lanes back each other up",
          "[ams][endless_spool][endless_chip]") {
    SECTION("an unordered group lists its lanes ascending, whatever order they arrive in") {
        EndlessSpoolConfig cfg;
        cfg.groups.push_back(unordered_group({3, 0, 2}));
        const auto chip = chip_for(cfg);
        CHECK(chip.shown);
        CHECK(chip.text == "1\xC2\xB7"
                           "3\xC2\xB7"
                           "4");
        CHECK(chip.tone == EndlessSpoolChipTone::Normal);
    }

    SECTION("an ordered chain names one hand-off per link") {
        EndlessSpoolConfig cfg;
        cfg.groups.push_back(ordered_group({0, 1, 3}));
        CHECK(chip_for(cfg).text == "1\xC2\xBB"
                                    "2 2\xC2\xBB"
                                    "4");
    }

    SECTION("a lane that heads two ordered groups keeps only its first successor") {
        EndlessSpoolConfig cfg;
        cfg.groups.push_back(ordered_group({0, 1}));
        cfg.groups.push_back(ordered_group({0, 2}));
        CHECK(chip_for(cfg, 3).text == "1\xC2\xBB"
                                       "2");
        CHECK(endless_spool_backup_for(cfg, 0) == 1);
    }

    SECTION("lanes outside the row are left out, and a group left with one lane says nothing") {
        EndlessSpoolConfig cfg;
        cfg.groups.push_back(unordered_group({0, 2, 5}));
        cfg.groups.push_back(unordered_group({1, 4}));
        cfg.groups.push_back(ordered_group({3, 7}));
        cfg.groups.push_back(unordered_group({-1, 3}));
        CHECK(chip_for(cfg).text == "1\xC2\xB7"
                                    "3");
    }

    SECTION("a list longer than the chip holds ends at a whole lane") {
        // Sixty-four lanes: every separator is two bytes, so the text runs far past the cap.
        std::vector<int> all(64);
        for (int i = 0; i < 64; ++i) {
            all[static_cast<size_t>(i)] = i;
        }
        const bool ordered = GENERATE(false, true);
        CAPTURE(ordered);
        EndlessSpoolConfig cfg;
        cfg.groups.push_back(ordered ? ordered_group(all) : unordered_group(all));
        const std::string text = chip_for(cfg, 64).text;
        CHECK(text.size() <= kEndlessChipTextMax);
        REQUIRE(text.size() > 3);
        CHECK(text.substr(text.size() - 3) == "...");
        // A lane's number ends the list: no cut separator, and no hand-off missing its target.
        const std::string kept = text.substr(0, text.size() - 3);
        CHECK(std::isdigit(static_cast<unsigned char>(kept.back())));
        if (ordered) {
            CHECK(kept.substr(kept.rfind(' ') + 1).find("\xC2\xBB") != std::string::npos);
        }
        // Kept as written, up to the cut.
        const std::string full = ordered ? "1\xC2\xBB"
                                           "2 2\xC2\xBB"
                                           "3"
                                         : "1\xC2\xB7"
                                           "2\xC2\xB7"
                                           "3";
        CHECK(kept.substr(0, full.size()) == full);
    }

    SECTION("with nothing paired, a working Endless Spool shows no chip") {
        CHECK_FALSE(chip_for(EndlessSpoolConfig{}).shown);
        CHECK_FALSE(chip_for(endless_spool_config_from_groups({0, 0}), 0).shown);
    }
}

TEST_CASE("Endless spool chip: says why nothing will switch",
          "[ams][endless_spool][endless_chip]") {
    EndlessSpoolConfig paired;
    paired.groups.push_back(unordered_group({0, 1}));

    SECTION("on, but the loaded spool has no backup: a warning") {
        const auto chip = chip_for(paired, 4, EndlessSpoolStatusKind::OnWithoutBackup);
        CHECK(chip.shown);
        CHECK(chip.tone == EndlessSpoolChipTone::Warn);
        CHECK_FALSE(chip.text.empty());
        CHECK(chip.text != chip_for(paired).text);
    }

    SECTION("off, unknown and unavailable are dimmed, each its own word") {
        const auto off = chip_for(paired, 4, EndlessSpoolStatusKind::Off);
        const auto unknown = chip_for(paired, 4, EndlessSpoolStatusKind::Unknown);
        const auto missing = chip_for(paired, 4, EndlessSpoolStatusKind::NeedsPlugin);
        for (const auto* chip : {&off, &unknown, &missing}) {
            CHECK(chip->shown);
            CHECK(chip->tone == EndlessSpoolChipTone::Dim);
            CHECK_FALSE(chip->text.empty());
        }
        CHECK(off.text != unknown.text);
        CHECK(off.text != missing.text);
        CHECK(unknown.text != missing.text);
    }

    SECTION("a printer without the mechanism shows nothing") {
        CHECK_FALSE(chip_for(paired, 4, EndlessSpoolStatusKind::Hidden).shown);
    }
}
