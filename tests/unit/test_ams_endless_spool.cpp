// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_endless_spool.cpp
 * @brief The shared endless-spool abstraction: types, projection, base-class
 *        validation/reset, per-backend capability states and eligibility.
 *
 * The pure model (helix::printer::EndlessSpool*) is tested without any backend;
 * the backend sections then pin the ONE capability state each backend reports and
 * the ONE place its guards now live (AmsBackend::set_endless_spool_backup).
 */

#include "ui_endless_spool_arrows.h"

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

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::printer;

// Capability type - the three axes must be independently expressible

TEST_CASE("EndlessSpoolCapabilities separates availability, enablement and editability",
          "[ams][endless_spool][types]") {
    SECTION("default construction is 'no such feature'") {
        EndlessSpoolCapabilities caps;

        CHECK(caps.availability == EndlessSpoolAvailability::Unsupported);
        CHECK(caps.enabled == EndlessSpoolEnabled::Unknown);
        CHECK(caps.editability == EndlessSpoolEditability::ReadOnly);
        CHECK(caps.restriction == EndlessSpoolRestriction::None);
        CHECK(caps.provider.empty());
        CHECK_FALSE(caps.available());
        CHECK_FALSE(caps.editable());
    }

    SECTION("available-but-off is distinguishable from available-and-on") {
        // The state CFS could not express: the old struct hardcoded
        // supported=true and buried on/off in a free-text description.
        EndlessSpoolCapabilities off{.availability = EndlessSpoolAvailability::Available,
                                     .enabled = EndlessSpoolEnabled::Off,
                                     .editability = EndlessSpoolEditability::ReadOnly,
                                     .restriction = EndlessSpoolRestriction::FirmwareManaged};
        EndlessSpoolCapabilities on = off;
        on.enabled = EndlessSpoolEnabled::On;

        CHECK(off.available());
        CHECK(on.available());
        CHECK(off.enabled != on.enabled);
    }

    SECTION("unknown enablement is not off") {
        EndlessSpoolCapabilities caps{.availability = EndlessSpoolAvailability::Available,
                                      .enabled = EndlessSpoolEnabled::Unknown};
        CHECK(caps.enabled != EndlessSpoolEnabled::Off);
        CHECK(static_cast<int>(EndlessSpoolEnabled::Unknown) < 0);
    }

    SECTION("requires-plugin is available()==false but not Unsupported") {
        EndlessSpoolCapabilities caps{.availability = EndlessSpoolAvailability::RequiresPlugin,
                                      .enabled = EndlessSpoolEnabled::Off,
                                      .editability = EndlessSpoolEditability::ReadOnly,
                                      .restriction = EndlessSpoolRestriction::PluginMissing};
        CHECK_FALSE(caps.available());
        CHECK(caps.availability != EndlessSpoolAvailability::Unsupported);
    }

    SECTION("editable() requires both availability and a writable shape") {
        EndlessSpoolCapabilities per_slot{.availability = EndlessSpoolAvailability::Available,
                                          .enabled = EndlessSpoolEnabled::On,
                                          .editability = EndlessSpoolEditability::PerSlot};
        CHECK(per_slot.editable());

        EndlessSpoolCapabilities group = per_slot;
        group.editability = EndlessSpoolEditability::Group;
        CHECK(group.editable());

        // Editable shape but the feature is not there: still not editable.
        EndlessSpoolCapabilities absent = per_slot;
        absent.availability = EndlessSpoolAvailability::RequiresPlugin;
        CHECK_FALSE(absent.editable());
    }
}

TEST_CASE("Every restriction reason yields display text", "[ams][endless_spool][types][i18n]") {
    // No raw English may live in the capability struct; the reason is an enum and
    // this function is the single translation point. A missing case here would
    // ship a blank explanation to the user.
    for (auto restriction :
         {EndlessSpoolRestriction::FirmwareManaged, EndlessSpoolRestriction::NotReady,
          EndlessSpoolRestriction::PluginMissing, EndlessSpoolRestriction::PluginReadOnly,
          EndlessSpoolRestriction::GroupsFollowSlots}) {
        CHECK_FALSE(endless_spool_restriction_text(restriction).empty());
    }
    CHECK(endless_spool_restriction_text(EndlessSpoolRestriction::None).empty());
}

// Group model + the single group-to-edge projection

TEST_CASE("Endless spool config models groups, not single successors",
          "[ams][endless_spool][types][projection]") {
    SECTION("directed edges become ordered two-member groups") {
        // AFC's shape: lane 0 -> lane 2, lane 1 has none, lane 3 -> lane 0.
        auto cfg = endless_spool_config_from_edges({2, -1, -1, 0});

        REQUIRE(cfg.groups.size() == 2);
        CHECK(cfg.groups[0].ordered);
        CHECK(cfg.groups[0].members == std::vector<int>{0, 2});
        CHECK(cfg.groups[1].members == std::vector<int>{3, 0});
    }

    SECTION("a self-edge is not a group") {
        auto cfg = endless_spool_config_from_edges({0, -1});
        CHECK(cfg.empty());
    }

    SECTION("two lanes pointing at the same backup stay two groups") {
        // AFC permits 0->2 and 1->2. An 'ordered chain' model would lose one.
        auto cfg = endless_spool_config_from_edges({2, 2, -1});
        REQUIRE(cfg.groups.size() == 2);
        auto edges = endless_spool_backup_edges(cfg, 3);
        CHECK(edges == std::vector<int>{2, 2, -1});
    }

    SECTION("group ids become one unordered group each") {
        // Happy Hare's shape: gates 0,1 in group 0; gates 2,3 in group 1.
        auto cfg = endless_spool_config_from_groups({0, 0, 1, 1});

        REQUIRE(cfg.groups.size() == 2);
        CHECK_FALSE(cfg.groups[0].ordered);
        CHECK(cfg.groups[0].id == 0);
        CHECK(cfg.groups[0].members == std::vector<int>{0, 1});
        CHECK(cfg.groups[1].id == 1);
        CHECK(cfg.groups[1].members == std::vector<int>{2, 3});
    }

    SECTION("a group of one is dropped - it backs nothing up") {
        // This is the shape Happy Hare hands us for an ungrouped MMU: every gate
        // gets its own standalone id.
        auto cfg = endless_spool_config_from_groups({0, 1, 2, 3});
        CHECK(cfg.empty());
        CHECK(endless_spool_backup_edges(cfg, 4) == std::vector<int>{-1, -1, -1, -1});
    }

    SECTION("ungrouped gates (-1) are excluded") {
        auto cfg = endless_spool_config_from_groups({-1, -1, 5, 5});
        REQUIRE(cfg.groups.size() == 1);
        CHECK(cfg.groups[0].members == std::vector<int>{2, 3});
        CHECK(endless_spool_backup_edges(cfg, 4) == std::vector<int>{-1, -1, 3, 2});
    }

    SECTION("a 3+ member group survives as ONE group") {
        // The whole point of decision (a): a 4-gate Happy Hare group must not be
        // stored as four arbitrary arrows. It is one group; the arrows are a
        // projection of it.
        auto cfg = endless_spool_config_from_groups({7, 7, 7, 7});

        REQUIRE(cfg.groups.size() == 1);
        CHECK(cfg.groups[0].members == std::vector<int>{0, 1, 2, 3});

        // Projection: a ring. Every member gets exactly one successor and
        // following the arrows visits all four gates, which is as close as a
        // one-target-per-source edge view gets to "any gate substitutes for any
        // other". The pre-Phase-2 shape was {1, 0, 0, 0} - which draws "gate 1
        // is everyone's backup", a thing a clique does not say.
        CHECK(endless_spool_backup_edges(cfg, 4) == std::vector<int>{1, 2, 3, 0});
        CHECK(endless_spool_backup_for(cfg, 0) == 1);
        CHECK(endless_spool_backup_for(cfg, 3) == 0);

        // Every member is a successor of exactly one other member: no gate is
        // privileged, and no gate is left out of the relation.
        const auto edges = endless_spool_backup_edges(cfg, 4);
        std::vector<int> targets = edges;
        std::sort(targets.begin(), targets.end());
        CHECK(targets == std::vector<int>{0, 1, 2, 3});
    }

    SECTION("a 3-member ordered group projects as a chain, tail terminates") {
        EndlessSpoolConfig cfg;
        cfg.groups.push_back({.id = -1, .members = {0, 1, 2}, .ordered = true});

        CHECK(endless_spool_backup_edges(cfg, 3) == std::vector<int>{1, 2, -1});
        CHECK(endless_spool_backup_for(cfg, 0) == 1);
        CHECK(endless_spool_backup_for(cfg, 1) == 2);
        CHECK(endless_spool_backup_for(cfg, 2) == -1);
    }

    SECTION("backup_for and backup_edges never disagree") {
        // Both entry points, one rule. Includes an overlapping-ordered-group case
        // (slot 1 is a tail in one group and a head in another).
        EndlessSpoolConfig cfg;
        cfg.groups.push_back({.id = -1, .members = {0, 1}, .ordered = true});
        cfg.groups.push_back({.id = -1, .members = {1, 2}, .ordered = true});
        cfg.groups.push_back({.id = 9, .members = {3, 4, 5}, .ordered = false});

        const auto edges = endless_spool_backup_edges(cfg, 6);
        for (int slot = 0; slot < 6; ++slot) {
            CHECK(edges[static_cast<size_t>(slot)] == endless_spool_backup_for(cfg, slot));
        }
        CHECK(edges == std::vector<int>{1, 2, -1, 4, 5, 3});
    }

    SECTION("out-of-range members are ignored, not written out of bounds") {
        EndlessSpoolConfig cfg;
        cfg.groups.push_back({.id = -1, .members = {9, 10}, .ordered = true});
        CHECK(endless_spool_backup_edges(cfg, 2) == std::vector<int>{-1, -1});
        CHECK(endless_spool_backup_for(cfg, -1) == -1);
        CHECK(endless_spool_backup_edges(cfg, 0).empty());
    }
}

// Base class: one set of guards, one reset loop, one eligibility default

TEST_CASE("Base class owns endless spool validation", "[ams][endless_spool][interface]") {
    AmsBackendMock backend(4);
    backend.set_operation_delay(0);
    REQUIRE(backend.start());

    SECTION("mock defaults to available, on, per-slot editable") {
        auto caps = backend.get_endless_spool_capabilities();

        CHECK(caps.availability == EndlessSpoolAvailability::Available);
        CHECK(caps.enabled == EndlessSpoolEnabled::On);
        CHECK(caps.editability == EndlessSpoolEditability::PerSlot);
        CHECK(caps.editable());
    }

    SECTION("a successful write yields a relation") {
        auto result = backend.set_endless_spool_backup(0, 2);
        REQUIRE(result);
        CHECK(result.technical_msg.empty());

        auto cfg = backend.get_endless_spool_config();
        CHECK(endless_spool_backup_for(cfg, 0) == 2);
        CHECK(endless_spool_backup_for(cfg, 1) == -1);
    }

    SECTION("rejection 1 of 3: source slot out of range") {
        for (int bad : {99, -1, -2}) {
            auto result = backend.set_endless_spool_backup(bad, 2);
            CHECK_FALSE(result);
            CHECK(result.result == AmsResult::INVALID_SLOT);
        }
    }

    SECTION("rejection 2 of 3: backup slot out of range (but -1 is legal)") {
        auto too_high = backend.set_endless_spool_backup(0, 99);
        CHECK_FALSE(too_high);
        CHECK(too_high.result == AmsResult::INVALID_SLOT);

        auto negative = backend.set_endless_spool_backup(0, -2);
        CHECK_FALSE(negative);
        CHECK(negative.result == AmsResult::INVALID_SLOT);

        CHECK(backend.set_endless_spool_backup(0, -1));
    }

    SECTION("rejection 3 of 3: a slot cannot back itself up") {
        auto result = backend.set_endless_spool_backup(2, 2);
        CHECK_FALSE(result);
        CHECK(result.result == AmsResult::INVALID_SLOT);
        // One wording, from AmsBackend, shared by every backend.
        CHECK(result.technical_msg.find("its own endless spool backup") != std::string::npos);
    }

    SECTION("the hook is never reached for a rejected write") {
        REQUIRE(backend.set_endless_spool_backup(1, 3));
        REQUIRE_FALSE(backend.set_endless_spool_backup(1, 1));
        // Still the accepted value: a rejected write must not mutate anything.
        CHECK(endless_spool_backup_for(backend.get_endless_spool_config(), 1) == 3);
    }

    SECTION("read-only backends are refused with the restriction reason") {
        backend.set_endless_spool_editable(false);
        auto caps = backend.get_endless_spool_capabilities();
        REQUIRE(caps.available());
        REQUIRE_FALSE(caps.editable());

        auto result = backend.set_endless_spool_backup(0, 2);
        CHECK_FALSE(result);
        CHECK(result.result == AmsResult::NOT_SUPPORTED);
        CHECK(result.user_msg == endless_spool_restriction_text(caps.restriction));
    }

    SECTION("unavailable backends are refused") {
        backend.set_endless_spool_supported(false);
        auto caps = backend.get_endless_spool_capabilities();
        CHECK(caps.availability == EndlessSpoolAvailability::Unsupported);
        CHECK_FALSE(caps.editable());

        auto result = backend.set_endless_spool_backup(0, 2);
        CHECK_FALSE(result);
        CHECK(result.result == AmsResult::NOT_SUPPORTED);
    }

    backend.stop();
}

TEST_CASE("Base reset loop clears every slot", "[ams][endless_spool][interface]") {
    AmsBackendMock backend(4);
    backend.set_operation_delay(0);
    REQUIRE(backend.start());

    SECTION("clears all backups") {
        REQUIRE(backend.set_endless_spool_backup(0, 1));
        REQUIRE(backend.set_endless_spool_backup(2, 3));
        REQUIRE_FALSE(backend.get_endless_spool_config().empty());

        // The mock advertises editable=true, so it must implement reset rather
        // than return NOT_SUPPORTED.
        auto result = backend.reset_endless_spool();
        CHECK(result);
        CHECK(backend.get_endless_spool_config().empty());
    }

    SECTION("read-only backends refuse reset instead of half-clearing") {
        REQUIRE(backend.set_endless_spool_backup(0, 1));
        backend.set_endless_spool_editable(false);

        auto result = backend.reset_endless_spool();
        CHECK_FALSE(result);
        CHECK(result.result == AmsResult::NOT_SUPPORTED);
        // Nothing was cleared.
        CHECK(endless_spool_backup_for(backend.get_endless_spool_config(), 0) == 1);
    }

    SECTION("unavailable backends refuse reset") {
        backend.set_endless_spool_supported(false);
        auto result = backend.reset_endless_spool();
        CHECK_FALSE(result);
        CHECK(result.result == AmsResult::NOT_SUPPORTED);
    }

    backend.stop();
}

TEST_CASE("Default backup eligibility is material compatibility",
          "[ams][endless_spool][eligibility]") {
    AmsBackendMock backend(4);
    backend.set_operation_delay(0);
    REQUIRE(backend.start());

    // The mock's default slots carry materials; find a same-material pair and a
    // cross-material pair from what the backend actually reports rather than
    // hardcoding the fixture's data.
    const std::string m0 = backend.get_slot_info(0).material;
    REQUIRE_FALSE(m0.empty());

    SECTION("a slot is never its own backup, whatever the material") {
        CHECK(backend.endless_spool_backup_eligibility(0, 0) == BackupEligibility::Incompatible);
    }

    SECTION("out-of-range indices are not eligible") {
        CHECK(backend.endless_spool_backup_eligibility(-1, 0) == BackupEligibility::Incompatible);
        CHECK(backend.endless_spool_backup_eligibility(0, -1) == BackupEligibility::Incompatible);
    }

    SECTION("identical materials are eligible") {
        // Same slot's material against a sibling, cross-checked against the
        // compatibility helper directly, so this asserts the wiring rather than
        // the fixture's colour choices.
        for (int other = 1; other < 4; ++other) {
            const std::string mo = backend.get_slot_info(other).material;
            if (mo.empty()) {
                continue;
            }
            const bool usable = backend.endless_spool_backup_eligibility(0, other) !=
                                BackupEligibility::Incompatible;
            CHECK(usable == filament::materials_compatible(m0, mo));
        }
    }

    backend.stop();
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
        // Happy Hare's endless spool must be ON for GROUPS= to be honoured; the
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

    SECTION("groups arrive as groups, and project to the same arrows as before") {
        helper.set_endless_spool_groups({0, 0, 1, 1});
        auto cfg = helper.get_endless_spool_config();

        REQUIRE(cfg.groups.size() == 2);
        CHECK(cfg.groups[0].members == std::vector<int>{0, 1});
        CHECK(cfg.groups[1].members == std::vector<int>{2, 3});
        CHECK(endless_spool_backup_edges(cfg, 4) == std::vector<int>{1, 0, 3, 2});
    }

    SECTION("ungrouped gates have no backup") {
        helper.set_endless_spool_groups({-1, -1, 0, 0});
        auto cfg = helper.get_endless_spool_config();
        CHECK(endless_spool_backup_edges(cfg, 4) == std::vector<int>{-1, -1, 3, 2});
    }

    SECTION("a gate alone in its group has no backup") {
        helper.set_endless_spool_groups({0, 1, 2, 3});
        CHECK(helper.get_endless_spool_config().empty());
    }

    SECTION("one 4-gate group is ONE group, not four arrows in the model") {
        helper.set_endless_spool_groups({2, 2, 2, 2});
        auto cfg = helper.get_endless_spool_config();

        REQUIRE(cfg.groups.size() == 1);
        CHECK(cfg.groups[0].id == 2);
        CHECK(cfg.groups[0].members.size() == 4);
        CHECK_FALSE(cfg.groups[0].ordered);
    }

    SECTION("set sends GROUPS without ENABLE=") {
        // Gates start ungrouped -> standalone ids 0,1,2,3; joining gate 0 to gate
        // 2's group yields 2,1,2,3.
        auto result = helper.set_endless_spool_backup(0, 2);

        CHECK(result.success());
        CHECK(helper.has_gcode("MMU_ENDLESS_SPOOL QUIET=1 GROUPS=2,1,2,3"));
        // ENABLE=1 on an edit persisted mmu_state_enable_endless_spool, turning
        // the feature on as a side effect of setting one backup gate.
        CHECK_FALSE(helper.has_gcode("MMU_ENDLESS_SPOOL ENABLE=1 QUIET=1 GROUPS=2,1,2,3"));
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
        // early-returns before honouring RESET while disabled, and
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

// Chains, cycles, and the retired flag

TEST_CASE("Endless spool edge cases", "[ams][endless_spool][edge]") {
    AmsBackendMock backend(4);
    backend.set_operation_delay(0);
    REQUIRE(backend.start());

    SECTION("circular backup is allowed (A->B, B->A)") {
        CHECK(backend.set_endless_spool_backup(0, 1));
        CHECK(backend.set_endless_spool_backup(1, 0));

        auto cfg = backend.get_endless_spool_config();
        CHECK(endless_spool_backup_for(cfg, 0) == 1);
        CHECK(endless_spool_backup_for(cfg, 1) == 0);
    }

    SECTION("chain backup is allowed (A->B->C)") {
        backend.set_endless_spool_backup(0, 1);
        backend.set_endless_spool_backup(1, 2);

        auto cfg = backend.get_endless_spool_config();
        CHECK(endless_spool_backup_for(cfg, 0) == 1);
        CHECK(endless_spool_backup_for(cfg, 1) == 2);
        CHECK(endless_spool_backup_for(cfg, 2) == -1);
    }

    backend.stop();
}

TEST_CASE("Availability has exactly one source of truth",
          "[ams][endless_spool][integration][1250]") {
    AmsBackendMock backend(4);
    backend.set_operation_delay(0);
    REQUIRE(backend.start());

    SECTION("AmsSystemInfo carries the ENABLE bit only, and caps derive from it") {
        // AmsSystemInfo holds only the enable bit; availability is answered once,
        // by get_endless_spool_capabilities(), which reads that bit.
        auto info = backend.get_system_info();
        auto caps = backend.get_endless_spool_capabilities();

        CHECK((caps.enabled == EndlessSpoolEnabled::On) == info.endless_spool_enabled);
    }

    SECTION("turning support off cannot leave a stale 'available' anywhere") {
        backend.set_endless_spool_supported(false);

        auto info = backend.get_system_info();
        auto caps = backend.get_endless_spool_capabilities();

        CHECK_FALSE(caps.available());
        CHECK_FALSE(info.endless_spool_enabled);
        CHECK((caps.enabled == EndlessSpoolEnabled::On) == info.endless_spool_enabled);
    }

    backend.stop();
}

// The status line: capability enums -> one bindable code + one sentence
//
// This is what the status line puts on screen, so it is pinned hard. The strings are the
// English source strings: lv_tr() is identity when no translation pack is loaded,
// which is the state a unit-test binary runs in.

TEST_CASE("endless_spool_status turns capabilities into a status line",
          "[ams][endless_spool][status][1250]") {
    SECTION("Unsupported says nothing at all") {
        // Not "off". A printer with no such mechanism is not a printer with the
        // mechanism switched off, and the row must disappear rather than assert
        // something about a feature that does not exist.
        EndlessSpoolCapabilities caps; // default = Unsupported
        const auto status = endless_spool_status(caps);

        CHECK(status.kind == EndlessSpoolStatusKind::Hidden);
        CHECK(static_cast<int>(status.kind) == 0); // 0 is what the XML hides on
        CHECK(status.text.empty());
    }

    SECTION("Unsupported wins over a stale enable bit") {
        // Belt and braces: a backend that reports Unsupported while its transport
        // carrier still says enabled must not render "will switch".
        EndlessSpoolCapabilities caps;
        caps.enabled = EndlessSpoolEnabled::On;

        CHECK(endless_spool_status(caps).kind == EndlessSpoolStatusKind::Hidden);
        CHECK(endless_spool_status(caps).text.empty());
    }

    SECTION("On reads as 'it will switch'") {
        EndlessSpoolCapabilities caps;
        caps.availability = EndlessSpoolAvailability::Available;
        caps.enabled = EndlessSpoolEnabled::On;
        const auto status = endless_spool_status(caps);

        CHECK(status.kind == EndlessSpoolStatusKind::On);
        CHECK(status.text == "Switches to another spool on runout");
    }

    SECTION("Off reads as 'it will not switch' and never as unknown") {
        EndlessSpoolCapabilities caps;
        caps.availability = EndlessSpoolAvailability::Available;
        caps.enabled = EndlessSpoolEnabled::Off;
        const auto status = endless_spool_status(caps);

        CHECK(status.kind == EndlessSpoolStatusKind::Off);
        CHECK(status.text == "Will not switch spools on runout");
    }

    SECTION("Unknown is phrased as unknown, NOT as off") {
        // The distinction the whole tri-state exists for. Saying "off" here is a
        // promise we cannot keep: we simply never read the setting.
        EndlessSpoolCapabilities caps;
        caps.availability = EndlessSpoolAvailability::Available;
        caps.enabled = EndlessSpoolEnabled::Unknown;
        const auto status = endless_spool_status(caps);

        CHECK(status.kind == EndlessSpoolStatusKind::Unknown);
        CHECK(status.text == "Endless Spool state unknown");
        CHECK(status.text.find("not switch") == std::string::npos);
        CHECK(status.kind != EndlessSpoolStatusKind::Off);
    }

    SECTION("OnWithoutBackup says the setting is on but nothing would switch") {
        // CFS with auto-refill on and no two lanes grouping (#1391). Not the
        // On sentence (a false promise), not Off (the setting IS on), and
        // critically not kind On: the AMS panel hides On when healthy, and
        // this state is the warning that panel exists to surface.
        EndlessSpoolCapabilities caps;
        caps.availability = EndlessSpoolAvailability::Available;
        caps.enabled = EndlessSpoolEnabled::OnWithoutBackup;
        caps.editability = EndlessSpoolEditability::ReadOnly;
        caps.restriction = EndlessSpoolRestriction::FirmwareManaged;
        const auto status = endless_spool_status(caps);

        CHECK(status.kind == EndlessSpoolStatusKind::OnWithoutBackup);
        CHECK(status.kind != EndlessSpoolStatusKind::On);
        CHECK(static_cast<int>(status.kind) != 0); // 0 is what the XML hides on
        CHECK(status.kind != EndlessSpoolStatusKind::Off);
        CHECK(status.text ==
              "Endless Spool is on but no two slots hold matching filament, so nothing "
              "will switch on runout\nThe printer's firmware chooses where to switch on runout");
        // The first line must not be the plain-On or plain-Off sentence.
        CHECK(status.text.find("Switches to another spool") == std::string::npos);
        CHECK(status.text.find("Will not switch spools") == std::string::npos);
    }

    SECTION("OnWithoutBackup for the loaded lane only does not claim that no slots match") {
        // The firmware names a backup for the loaded spool alone, so an empty
        // answer says nothing about the other lanes.
        EndlessSpoolCapabilities caps;
        caps.availability = EndlessSpoolAvailability::Available;
        caps.enabled = EndlessSpoolEnabled::OnWithoutBackup;
        caps.backup_loaded_only = true;
        const auto status = endless_spool_status(caps);

        CHECK(status.kind == EndlessSpoolStatusKind::OnWithoutBackup);
        CHECK(status.text.find("no two slots") == std::string::npos);
        CHECK(status.text.find("loaded") != std::string::npos);
    }

    SECTION("the headline is the sentence without the restriction reason") {
        EndlessSpoolCapabilities caps;
        caps.availability = EndlessSpoolAvailability::Available;
        caps.enabled = EndlessSpoolEnabled::Off;
        caps.restriction = EndlessSpoolRestriction::FirmwareManaged;
        const auto status = endless_spool_status(caps);

        const auto newline = status.text.find('\n');
        REQUIRE(newline != std::string::npos);
        CHECK(status.headline == status.text.substr(0, newline));
        CHECK(status.headline.find('\n') == std::string::npos);
    }

    SECTION("a restriction reason is appended on its own line") {
        // CFS with auto-refill ON: it will switch, and the firmware owns which
        // spool. Both facts, one line each.
        EndlessSpoolCapabilities caps;
        caps.availability = EndlessSpoolAvailability::Available;
        caps.enabled = EndlessSpoolEnabled::On;
        caps.editability = EndlessSpoolEditability::ReadOnly;
        caps.restriction = EndlessSpoolRestriction::FirmwareManaged;
        const auto status = endless_spool_status(caps);

        CHECK(status.kind == EndlessSpoolStatusKind::On);
        CHECK(status.text == "Switches to another spool on runout\n"
                             "The printer's firmware chooses where to switch on runout");
        // The reason is exactly endless_spool_restriction_text(), never a second
        // copy of the same prose.
        CHECK(status.text.find(endless_spool_restriction_text(
                  EndlessSpoolRestriction::FirmwareManaged)) != std::string::npos);
    }

    SECTION("CFS with auto-refill OFF is visibly different from CFS with it on") {
        // An enabled box and a disabled one must not render identically.
        EndlessSpoolCapabilities on;
        on.availability = EndlessSpoolAvailability::Available;
        on.enabled = EndlessSpoolEnabled::On;
        on.restriction = EndlessSpoolRestriction::FirmwareManaged;

        EndlessSpoolCapabilities off = on;
        off.enabled = EndlessSpoolEnabled::Off;

        CHECK(endless_spool_status(on).text != endless_spool_status(off).text);
        CHECK(endless_spool_status(on).kind != endless_spool_status(off).kind);
    }

    SECTION("RequiresPlugin with a provider names the package to install") {
        EndlessSpoolCapabilities caps;
        caps.availability = EndlessSpoolAvailability::RequiresPlugin;
        caps.enabled = EndlessSpoolEnabled::Off;
        caps.restriction = EndlessSpoolRestriction::PluginMissing;
        caps.provider = "lessWaste";
        const auto status = endless_spool_status(caps);

        CHECK(status.kind == EndlessSpoolStatusKind::NeedsPlugin);
        CHECK(status.text == "Needs the lessWaste package to switch spools");
    }

    SECTION("RequiresPlugin with no provider falls back to the restriction text") {
        // This is the AD5X-on-stock-zMod shape: the backend genuinely cannot know
        // whether the user would install lessWaste or bambufy, so `provider` is
        // empty and the generic sentence is what renders.
        EndlessSpoolCapabilities caps;
        caps.availability = EndlessSpoolAvailability::RequiresPlugin;
        caps.enabled = EndlessSpoolEnabled::Off;
        caps.restriction = EndlessSpoolRestriction::PluginMissing;
        const auto status = endless_spool_status(caps);

        CHECK(status.kind == EndlessSpoolStatusKind::NeedsPlugin);
        CHECK(status.text == "No Endless Spool package is installed");
        CHECK(status.text.find("{}") == std::string::npos); // no unfilled placeholder
    }

    SECTION("a provider is attributed parenthetically when the feature is live") {
        EndlessSpoolCapabilities caps;
        caps.availability = EndlessSpoolAvailability::Available;
        caps.enabled = EndlessSpoolEnabled::On;
        caps.editability = EndlessSpoolEditability::ReadOnly;
        caps.restriction = EndlessSpoolRestriction::PluginReadOnly;
        caps.provider = "bambufy";
        const auto status = endless_spool_status(caps);

        CHECK(status.text == "Switches to another spool on runout (bambufy)\n"
                             "Endless Spool is configured in its package, not from here");
    }

    SECTION("every capability corner produces text iff it produces a visible kind") {
        // No state may render an empty label while claiming to be visible, and no
        // state may render text while claiming to be hidden.
        for (auto avail :
             {EndlessSpoolAvailability::Unsupported, EndlessSpoolAvailability::RequiresPlugin,
              EndlessSpoolAvailability::Available}) {
            for (auto en : {EndlessSpoolEnabled::Unknown, EndlessSpoolEnabled::Off,
                            EndlessSpoolEnabled::On, EndlessSpoolEnabled::OnWithoutBackup}) {
                for (auto restr :
                     {EndlessSpoolRestriction::None, EndlessSpoolRestriction::GroupsFollowSlots,
                      EndlessSpoolRestriction::FirmwareManaged, EndlessSpoolRestriction::NotReady,
                      EndlessSpoolRestriction::PluginMissing,
                      EndlessSpoolRestriction::PluginReadOnly}) {
                    for (const char* prov : {"", "lessWaste"}) {
                        EndlessSpoolCapabilities caps;
                        caps.availability = avail;
                        caps.enabled = en;
                        caps.restriction = restr;
                        caps.provider = prov;
                        const auto status = endless_spool_status(caps);

                        const bool hidden = status.kind == EndlessSpoolStatusKind::Hidden;
                        CHECK(hidden == status.text.empty());
                        CHECK(status.text.find("{}") == std::string::npos);
                        CHECK(status.text.size() < 384); // AmsState's buffer
                    }
                }
            }
        }
    }
}

TEST_CASE("Every backend's real capabilities produce a sane status line",
          "[ams][endless_spool][status][integration][1250]") {
    // A pure function is only as good as whether its inputs match what it gets at
    // runtime. These assert against the values the LIVE backends hold, not
    // hand-built structs.
    SECTION("Mock, editable and enabled") {
        AmsBackendMock backend(4);
        backend.set_operation_delay(0);
        REQUIRE(backend.start());

        const auto caps = backend.get_endless_spool_capabilities();
        const auto status = endless_spool_status(caps);
        REQUIRE(caps.available());
        CHECK(status.kind == (caps.enabled == EndlessSpoolEnabled::On
                                  ? EndlessSpoolStatusKind::On
                                  : EndlessSpoolStatusKind::Off));
        CHECK_FALSE(status.text.empty());
        backend.stop();
    }

    SECTION("Mock with support switched off renders nothing") {
        AmsBackendMock backend(4);
        backend.set_operation_delay(0);
        REQUIRE(backend.start());
        backend.set_endless_spool_supported(false);

        const auto status = endless_spool_status(backend.get_endless_spool_capabilities());
        CHECK(status.kind == EndlessSpoolStatusKind::Hidden);
        CHECK(status.text.empty());
        backend.stop();
    }

    SECTION("Mock read-only reports the firmware-managed reason on its own line") {
        AmsBackendMock backend(4);
        backend.set_operation_delay(0);
        REQUIRE(backend.start());
        backend.set_endless_spool_editable(false);

        const auto caps = backend.get_endless_spool_capabilities();
        REQUIRE(caps.available());
        REQUIRE_FALSE(caps.editable());
        const auto status = endless_spool_status(caps);
        CHECK(status.text.find('\n') != std::string::npos);
        CHECK(status.text.find("firmware chooses") != std::string::npos);
        backend.stop();
    }

    SECTION("AFC: available, on, no restriction, so exactly one line") {
        AmsBackendAfc backend(nullptr, nullptr);
        const auto caps = backend.get_endless_spool_capabilities();
        REQUIRE(caps.enabled == EndlessSpoolEnabled::On);
        REQUIRE(caps.restriction == EndlessSpoolRestriction::None);

        const auto status = endless_spool_status(caps);
        CHECK(status.kind == EndlessSpoolStatusKind::On);
        CHECK(status.text == "Switches to another spool on runout");
        CHECK(status.text.find('\n') == std::string::npos);
    }

    SECTION("Happy Hare before its registry initialises: Unknown, not Off") {
        AmsBackendHappyHareEndlessSpoolHelper backend;
        const auto caps = backend.get_endless_spool_capabilities();
        REQUIRE(caps.restriction == EndlessSpoolRestriction::NotReady);
        REQUIRE(caps.enabled == EndlessSpoolEnabled::Unknown);

        const auto status = endless_spool_status(caps);
        CHECK(status.kind == EndlessSpoolStatusKind::Unknown);
        CHECK(status.text == "Endless Spool state unknown\n"
                             "Waiting for the filament system to report its state");
    }
}

// Rendering geometry - which marks the slot row draws for a relation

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

size_t count_kind(const std::vector<helix::ui::EndlessSpoolMark>& marks,
                  helix::ui::EndlessSpoolMarkKind kind) {
    return static_cast<size_t>(std::count_if(marks.begin(), marks.end(),
                                             [kind](const auto& m) { return m.kind == kind; }));
}

const helix::ui::EndlessSpoolMark* find_mark(const std::vector<helix::ui::EndlessSpoolMark>& marks,
                                             const std::vector<int>& slots) {
    for (const auto& m : marks) {
        if (m.slots == slots) {
            return &m;
        }
    }
    return nullptr;
}

// Every hop must read on its own: no two arrow ends in one column, and two
// arrows whose drawn extents meet or overlap never share a height level.
void check_hops_are_separable(const std::vector<helix::ui::EndlessSpoolMark>& marks) {
    // Lanes are far narrower than a slot, so (slot, lane) orders left to right.
    const auto pos = [](const helix::ui::EndlessSpoolColumn& c) { return c.slot * 64 + c.lane; };
    for (size_t i = 0; i < marks.size(); ++i) {
        for (size_t j = i + 1; j < marks.size(); ++j) {
            const auto& a = marks[i];
            const auto& b = marks[j];
            for (const auto& ca : a.columns) {
                for (const auto& cb : b.columns) {
                    INFO("marks " << i << " and " << j << " share column slot " << ca.slot
                                  << " lane " << ca.lane);
                    CHECK(ca != cb);
                }
            }
            const int a_lo = std::min(pos(a.columns.front()), pos(a.columns.back()));
            const int a_hi = std::max(pos(a.columns.front()), pos(a.columns.back()));
            const int b_lo = std::min(pos(b.columns.front()), pos(b.columns.back()));
            const int b_hi = std::max(pos(b.columns.front()), pos(b.columns.back()));
            if (std::max(a_lo, b_lo) <= std::min(a_hi, b_hi)) {
                INFO("marks " << i << " and " << j << " meet but share level " << a.height_level);
                CHECK(a.height_level != b.height_level);
            }
        }
    }
}

} // namespace

TEST_CASE("Endless spool marks: unordered groups are brackets, ordered groups are arrows",
          "[ams][endless_spool][marks]") {
    using helix::ui::endless_spool_marks;
    using helix::ui::EndlessSpoolMarkKind;

    SECTION("an unordered three-member group is one bracket over all three, no arrows") {
        EndlessSpoolConfig cfg;
        cfg.groups.push_back(unordered_group({1, 2, 3}));

        const auto marks = endless_spool_marks(cfg, 4);

        REQUIRE(marks.size() == 1);
        CHECK(marks[0].kind == EndlessSpoolMarkKind::Bracket);
        CHECK(marks[0].slots == std::vector<int>{1, 2, 3});
        CHECK(marks[0].min_slot == 1);
        CHECK(marks[0].max_slot == 3);
        CHECK(marks[0].bar_gaps.empty());
        // Bracket ticks drop at the slot centres.
        CHECK(marks[0].columns ==
              std::vector<helix::ui::EndlessSpoolColumn>{{1, 0}, {2, 0}, {3, 0}});
        CHECK(count_kind(marks, EndlessSpoolMarkKind::Arrow) == 0);
    }

    SECTION("an unordered group's members are drawn ascending whatever order they arrive in") {
        EndlessSpoolConfig cfg;
        cfg.groups.push_back(unordered_group({3, 0, 2}));

        const auto marks = endless_spool_marks(cfg, 4);

        REQUIRE(marks.size() == 1);
        CHECK(marks[0].slots == std::vector<int>{0, 2, 3});
    }

    SECTION("an ordered pair is one arrow from source to target") {
        EndlessSpoolConfig cfg;
        cfg.groups.push_back(ordered_group({2, 0}));

        const auto marks = endless_spool_marks(cfg, 4);

        REQUIRE(marks.size() == 1);
        CHECK(marks[0].kind == EndlessSpoolMarkKind::Arrow);
        CHECK(marks[0].slots == std::vector<int>{2, 0});
        // The source leaves left of its slot centre, the arrowhead lands right of it.
        REQUIRE(marks[0].columns.size() == 2);
        CHECK(marks[0].columns[0].slot == 2);
        CHECK(marks[0].columns[0].lane < 0);
        CHECK(marks[0].columns[1].slot == 0);
        CHECK(marks[0].columns[1].lane > 0);
        CHECK(marks[0].min_slot == 0);
        CHECK(marks[0].max_slot == 2);
    }

    SECTION("an ordered chain is one arrow per hand-off") {
        EndlessSpoolConfig cfg;
        cfg.groups.push_back(ordered_group({0, 1, 3}));

        const auto marks = endless_spool_marks(cfg, 4);

        CHECK(count_kind(marks, EndlessSpoolMarkKind::Arrow) == 2);
        CHECK(find_mark(marks, {0, 1}) != nullptr);
        CHECK(find_mark(marks, {1, 3}) != nullptr);
    }

    SECTION("AFC's overlapping ordered edges 0->2 and 1->2 stay two arrows") {
        const auto cfg = endless_spool_config_from_edges({2, 2, -1});

        const auto marks = endless_spool_marks(cfg, 3);

        REQUIRE(marks.size() == 2);
        CHECK(count_kind(marks, EndlessSpoolMarkKind::Arrow) == 2);
        const auto* a = find_mark(marks, {0, 2});
        const auto* b = find_mark(marks, {1, 2});
        REQUIRE(a != nullptr);
        REQUIRE(b != nullptr);
        // They overlap horizontally, so they cannot share a height.
        CHECK(a->height_level != b->height_level);
    }

    SECTION("disjoint unordered groups share the top height level") {
        const auto cfg = endless_spool_config_from_groups({0, 0, 1, 1});

        const auto marks = endless_spool_marks(cfg, 4);

        REQUIRE(marks.size() == 2);
        CHECK(count_kind(marks, EndlessSpoolMarkKind::Bracket) == 2);
        CHECK(marks[0].height_level == 0);
        CHECK(marks[1].height_level == 0);
        CHECK(marks[0].bar_gaps.empty());
        CHECK(marks[1].bar_gaps.empty());
    }

    SECTION("interleaved unordered groups stack, and the lower bar breaks where a tick crosses") {
        // {1,3} and {2,4}: each bar spans a member of the other group.
        const auto cfg = endless_spool_config_from_groups({-1, 0, 1, 0, 1});

        const auto marks = endless_spool_marks(cfg, 5);

        REQUIRE(marks.size() == 2);
        const auto* first = find_mark(marks, {1, 3});
        const auto* second = find_mark(marks, {2, 4});
        REQUIRE(first != nullptr);
        REQUIRE(second != nullptr);
        REQUIRE(first->height_level != second->height_level);

        const auto* upper = first->height_level < second->height_level ? first : second;
        const auto* lower = upper == first ? second : first;
        // The upper bracket's tick drops through the lower bar at the one
        // member of the upper group lying strictly inside the lower span.
        const int crossing = upper == first ? 3 : 2;
        REQUIRE(lower->bar_gaps.size() == 1);
        CHECK(lower->bar_gaps[0] == helix::ui::EndlessSpoolColumn{crossing, 0});
        // Nothing drops through the upper bar.
        CHECK(upper->bar_gaps.empty());
    }

    SECTION("a nested group sits under the group that spans it, with no crossings") {
        // {0,3} spans {1,2}; the outer bar goes on top so no tick crosses a bar.
        const auto cfg = endless_spool_config_from_groups({0, 1, 1, 0});

        const auto marks = endless_spool_marks(cfg, 4);

        const auto* outer = find_mark(marks, {0, 3});
        const auto* inner = find_mark(marks, {1, 2});
        REQUIRE(outer != nullptr);
        REQUIRE(inner != nullptr);
        CHECK(outer->height_level < inner->height_level);
        CHECK(outer->bar_gaps.empty());
        CHECK(inner->bar_gaps.empty());
    }

    SECTION("an arrow's vertical breaks a bracket bar it crosses") {
        EndlessSpoolConfig cfg;
        cfg.groups.push_back(unordered_group({0, 2}));
        cfg.groups.push_back(ordered_group({1, 3}));

        const auto marks = endless_spool_marks(cfg, 4);

        const auto* bracket = find_mark(marks, {0, 2});
        const auto* arrow = find_mark(marks, {1, 3});
        REQUIRE(bracket != nullptr);
        REQUIRE(arrow != nullptr);
        REQUIRE(bracket->height_level != arrow->height_level);
        const auto* lower = bracket->height_level > arrow->height_level ? bracket : arrow;
        const auto* upper = lower == bracket ? arrow : bracket;
        // The upper mark's vertical inside the lower span is where the bar breaks.
        const size_t crossing_index = upper == arrow ? 0 : 1;
        REQUIRE(lower->bar_gaps.size() == 1);
        CHECK(lower->bar_gaps[0] == upper->columns[crossing_index]);
    }

    SECTION("a chain's hops never share a column or, where they meet, a height level") {
        // 0->1->2->3: slots 1 and 2 are each the target of one hop and the
        // source of the next.
        EndlessSpoolConfig cfg;
        cfg.groups.push_back(ordered_group({0, 1, 2, 3}));

        const auto marks = endless_spool_marks(cfg, 4);

        REQUIRE(count_kind(marks, EndlessSpoolMarkKind::Arrow) == 3);
        check_hops_are_separable(marks);
        // Neighbouring hops touch at a shared slot, so they cannot share a bar.
        const auto* a = find_mark(marks, {0, 1});
        const auto* b = find_mark(marks, {1, 2});
        const auto* c = find_mark(marks, {2, 3});
        REQUIRE((a && b && c));
        CHECK(a->height_level != b->height_level);
        CHECK(b->height_level != c->height_level);
    }

    SECTION("AFC's 0->2, 1->2, 3->0 keep every hop separable") {
        const auto cfg = endless_spool_config_from_edges({2, 2, -1, 0});

        const auto marks = endless_spool_marks(cfg, 4);

        REQUIRE(count_kind(marks, EndlessSpoolMarkKind::Arrow) == 3);
        check_hops_are_separable(marks);
        // Two arrowheads land on slot 2; each gets its own column.
        const auto* a = find_mark(marks, {0, 2});
        const auto* b = find_mark(marks, {1, 2});
        REQUIRE((a && b));
        CHECK(a->columns[1] != b->columns[1]);
        CHECK(a->columns[1].lane > 0);
        CHECK(b->columns[1].lane > 0);
    }

    SECTION("disjoint ordered pairs still share a level") {
        const auto cfg = endless_spool_config_from_edges({1, -1, 3, -1});

        const auto marks = endless_spool_marks(cfg, 4);

        REQUIRE(marks.size() == 2);
        CHECK(marks[0].height_level == marks[1].height_level);
    }

    SECTION("a group nested in another always sits below its container") {
        // {0,5}, {3,8}, {6,7}: {6,7} overlaps only {3,8}, so the first free
        // level alone would lift it above the group that spans it.
        const auto cfg = endless_spool_config_from_groups({0, -1, -1, 1, -1, 0, 2, 2, 1});

        const auto marks = endless_spool_marks(cfg, 9);

        REQUIRE(marks.size() == 3);
        const auto* outer = find_mark(marks, {3, 8});
        const auto* inner = find_mark(marks, {6, 7});
        REQUIRE(outer != nullptr);
        REQUIRE(inner != nullptr);
        CHECK(outer->height_level < inner->height_level);
        // Nothing drops through the nested bar.
        CHECK(inner->bar_gaps.empty());
    }

    SECTION("a slot that heads two ordered groups keeps only its first successor") {
        EndlessSpoolConfig cfg;
        cfg.groups.push_back(ordered_group({0, 1}));
        cfg.groups.push_back(ordered_group({0, 2}));

        const auto marks = endless_spool_marks(cfg, 3);

        REQUIRE(marks.size() == 1);
        CHECK(marks[0].slots == std::vector<int>{0, 1});
        CHECK(endless_spool_backup_for(cfg, 0) == 1);
    }

    SECTION("levels clamp to what the canvas holds, and gaps follow the clamped levels") {
        // {0,3}, {1,4}, {2,5}: each overlaps the other two.
        const auto cfg = endless_spool_config_from_groups({0, 1, 2, 0, 1, 2});

        const auto unclamped = endless_spool_marks(cfg, 6);
        const auto* deepest = find_mark(unclamped, {2, 5});
        REQUIRE(deepest != nullptr);
        CHECK(deepest->height_level == 2);
        // Ticks at 3 and 4 both drop through the deepest bar.
        CHECK(deepest->bar_gaps.size() == 2);

        helix::ui::EndlessSpoolMarkLimits limits;
        limits.max_height_level = 1;
        const auto marks = endless_spool_marks(cfg, 6, limits);

        REQUIRE(marks.size() == 3);
        for (const auto& m : marks) {
            CHECK(m.height_level <= 1);
        }
        const auto* shared_a = find_mark(marks, {1, 4});
        const auto* shared_b = find_mark(marks, {2, 5});
        REQUIRE((shared_a && shared_b));
        CHECK(shared_a->height_level == 1);
        CHECK(shared_b->height_level == 1);
        // Marks on one bar do not break each other: only {0,3}'s tick at 3
        // still crosses {2,5}.
        REQUIRE(shared_b->bar_gaps.size() == 1);
        CHECK(shared_b->bar_gaps[0] == helix::ui::EndlessSpoolColumn{3, 0});
    }

    SECTION("lanes become pixel offsets, narrowed to stay inside the slot") {
        const auto cfg = endless_spool_config_from_edges({2, 2, -1, 0});

        // No limits: lanes have no width.
        for (const auto& m : endless_spool_marks(cfg, 4)) {
            for (const auto& c : m.columns) {
                CHECK(c.offset_px == 0);
            }
        }

        helix::ui::EndlessSpoolMarkLimits limits;
        limits.lane_px = 10;
        limits.slot_spacing_px = 104;
        const auto roomy = endless_spool_marks(cfg, 4, limits);
        const auto* a = find_mark(roomy, {0, 2});
        REQUIRE(a != nullptr);
        CHECK(a->columns[0].offset_px == -10);
        CHECK(a->columns[1].offset_px == 10 * a->columns[1].lane);

        // Two lanes right of slot 2 must stay inside half of a 30px spacing.
        limits.slot_spacing_px = 30;
        for (const auto& m : endless_spool_marks(cfg, 4, limits)) {
            for (const auto& c : m.columns) {
                CHECK(std::abs(c.offset_px) < limits.slot_spacing_px / 2);
                if (c.lane != 0) {
                    CHECK(c.offset_px != 0);
                }
            }
        }
    }

    SECTION("arrowheads sharing a slot never overlap") {
        const auto cfg = endless_spool_config_from_edges({2, 2, -1, 0});
        for (const int32_t spacing : {104, 40, 20}) {
            helix::ui::EndlessSpoolMarkLimits limits;
            limits.lane_px = 10;
            limits.slot_spacing_px = spacing;

            const auto marks = endless_spool_marks(cfg, 4, limits);

            const auto* a = find_mark(marks, {0, 2});
            const auto* b = find_mark(marks, {1, 2});
            const auto* lone = find_mark(marks, {3, 0});
            REQUIRE((a && b && lone));
            INFO("slot spacing " << spacing);
            const int32_t apart = std::abs(a->columns[1].offset_px - b->columns[1].offset_px);
            // Each wing's 2px stroke reaches 1px past the half-width.
            CHECK((a->head_px + 1) + (b->head_px + 1) < apart);
            CHECK(a->head_px >= 1);
            // A slot with one arrowhead keeps the full-size head.
            CHECK(lone->head_px == 6);
        }
    }

    SECTION("an empty relation draws nothing") {
        CHECK(endless_spool_marks(EndlessSpoolConfig{}, 4).empty());
    }

    SECTION("members at or beyond the slot count are ignored") {
        EndlessSpoolConfig cfg;
        cfg.groups.push_back(unordered_group({0, 2, 5}));
        cfg.groups.push_back(unordered_group({1, 4}));  // one member left: no mark
        cfg.groups.push_back(ordered_group({3, 7}));    // target off the row: no arrow
        cfg.groups.push_back(unordered_group({-1, 3})); // negative member dropped too

        const auto marks = endless_spool_marks(cfg, 4);

        REQUIRE(marks.size() == 1);
        CHECK(marks[0].slots == std::vector<int>{0, 2});
        CHECK(marks[0].max_slot == 2);
    }

    SECTION("a slot count of zero draws nothing") {
        const auto cfg = endless_spool_config_from_groups({0, 0});
        CHECK(endless_spool_marks(cfg, 0).empty());
    }
}
