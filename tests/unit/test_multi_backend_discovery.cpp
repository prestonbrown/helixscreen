// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../helix_test_fixture.h"
#include "../ui_test_utils.h"
#include "ams_backend.h"
#include "ams_state.h"
#include "core/update_queue.h"
#include "printer_discovery.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::AmsBackend;
using helix::AmsState;

/// AmsState defers its subject writes. The drain sits in the derived destructor
/// body so it runs while the subjects are alive, before HelixTestFixture's own
/// teardown (prestonbrown/helixscreen#1169).
struct MultiBackendFixture : public HelixTestFixture {
    ~MultiBackendFixture() override {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
};

TEST_CASE_METHOD(MultiBackendFixture, "PrinterDiscovery: an object list names one filament system",
                 "[ams][ace][afc][snapmaker][toolchanger][ad5x][multi-backend][2033]") {
    using helix::AmsType;
    enum : unsigned {
        kMmu = 1,
        kSnapmaker = 2,
        kAfcLite = 4,
        kZmodLite = 8,
        kZmodAfc = 16,
        kToolChanger = 32,
    };
    const struct {
        const char* name;
        std::vector<std::string> objects;
        AmsType type; // NONE: no system registered
        unsigned facts;
        std::vector<std::string> ace_objects;
        const char* system_name; // nullptr: not checked
    } rows[] = {
        {"Happy Hare",
         {"mmu", "mmu_encoder mmu_encoder", "extruder", "heater_bed"},
         AmsType::HAPPY_HARE,
         kMmu,
         {},
         "Happy Hare"},
        {"AFC", {"AFC", "AFC_stepper lane1", "extruder"}, AmsType::AFC, kMmu, {}, "AFC"},
        {"tool changer",
         {"toolchanger", "tool T0", "tool T1", "extruder", "extruder1", "heater_bed"},
         AmsType::TOOL_CHANGER,
         kToolChanger,
         {},
         "Tool Changer"},
        {"tool changer under Happy Hare",
         {"toolchanger", "tool T0", "tool T1", "extruder", "extruder1", "heater_bed", "mmu",
          "mmu_encoder mmu_encoder"},
         AmsType::HAPPY_HARE,
         kMmu | kToolChanger,
         {},
         nullptr},
        {"tool changer under AFC",
         {"toolchanger", "tool T0", "tool T1", "extruder", "extruder1", "heater_bed", "AFC",
          "AFC_stepper lane1", "AFC_stepper lane2"},
         AmsType::AFC,
         kMmu | kToolChanger,
         {},
         nullptr},
        {"nothing", {"extruder", "heater_bed", "gcode_move"}, AmsType::NONE, 0, {}, nullptr},
        // ACEPRO registers each unit as ace_instance_N (#1107)
        {"ACEPRO unit",
         {"ace_instance_0", "extruder", "heater_bed"},
         AmsType::ACE,
         kMmu,
         {"ace_instance_0"},
         nullptr},
        {"two ACEPRO units",
         {"ace_instance_0", "ace_instance_1", "extruder", "heater_bed"},
         AmsType::ACE,
         kMmu,
         {"ace_instance_0", "ace_instance_1"},
         nullptr},
        {"not an ACE unit name",
         {"ace_instances", "ace_instance", "extruder", "heater_bed"},
         AmsType::NONE,
         0,
         {},
         nullptr},
        {"Anycubic hub", {"ace", "extruder", "heater_bed"}, AmsType::ACE, kMmu, {"ace"}, nullptr},
        // multiACE's slot shape is unreadable: the U1 keeps the printer (#1426)
        {"multiACE on a U1",
         {"ace", "print_task_config", "toolhead", "filament_detect", "toolchanger", "tool T0",
          "tool T1", "tool T2", "tool T3", "extruder", "extruder1", "extruder2", "extruder3"},
         AmsType::SNAPMAKER,
         kSnapmaker | kToolChanger,
         {"ace"},
         nullptr},
        {"stock U1",
         {"filament_detect", "toolchanger", "tool T0", "tool T1", "tool T2", "tool T3", "extruder",
          "extruder1", "extruder2", "extruder3"},
         AmsType::SNAPMAKER,
         kSnapmaker | kToolChanger,
         {},
         nullptr},
        // PAXX's status-only stub publishes a bare AFC_unit; real AFC units register their own type
        {"AFC-Lite on a U1",
         {"AFC", "AFC_unit U1", "AFC_lane E0", "AFC_lane E1", "AFC_lane E2", "AFC_lane E3",
          "print_task_config", "toolhead", "filament_detect", "toolchanger", "tool T0", "tool T1",
          "tool T2", "tool T3", "extruder", "extruder1", "extruder2", "extruder3"},
         AmsType::SNAPMAKER,
         kSnapmaker | kAfcLite | kToolChanger,
         {},
         nullptr},
        {"real AFC on a U1",
         {"AFC", "AFC_BoxTurtle Turtle_1", "AFC_stepper lane1", "AFC_stepper lane2",
          "AFC_hub Turtle_1", "filament_detect", "extruder", "extruder1"},
         AmsType::AFC,
         kMmu | kSnapmaker,
         {},
         nullptr},
        {"AFC_unit, no U1",
         {"AFC", "AFC_unit U1", "AFC_lane E0", "extruder", "heater_bed"},
         AmsType::AFC,
         kMmu | kAfcLite,
         {},
         nullptr},
        // Z-Mod's AFC-shaped objects yield to the machine underneath. The carriage grab
        // buttons with zmod_color name the Creator 5 (bundle 5WSPTZBL, #2033).
        {"Z-Mod AFC shim on a Creator 5",
         {"AFC",
          "AFC_unit C5",
          "AFC_lane E0",
          "AFC_lane E1",
          "AFC_lane E2",
          "AFC_lane E3",
          "zmod_afclite",
          "zmod_color",
          "gcode_button extruder_pos1",
          "gcode_button extruder_grab1",
          "gcode_button extruder_pos2",
          "gcode_button extruder_grab2",
          "gcode_button extruder_pos3",
          "gcode_button extruder_grab3",
          "gcode_button extruder_pos4",
          "gcode_button extruder_grab4",
          "extruder",
          "extruder1",
          "extruder2",
          "extruder3",
          "heater_bed"},
         AmsType::TOOL_CHANGER,
         kAfcLite | kZmodLite,
         {},
         nullptr},
        {"Z-Mod shim without the grab buttons",
         {"AFC", "AFC_unit C5", "AFC_lane E0", "zmod_afclite", "extruder", "heater_bed"},
         AmsType::AFC,
         kMmu | kAfcLite | kZmodLite,
         {},
         nullptr},
        {"built-in AFC on a Creator 5",
         {"AFC",
          "AFC_IFS IFS",
          "AFC_lane lane1",
          "AFC_lane lane2",
          "AFC_lane lane3",
          "AFC_lane lane4",
          "zmod_color",
          "zmod",
          "extruder",
          "heater_bed",
          "gcode_button extruder_pos1",
          "gcode_button extruder_grab1",
          "gcode_button extruder_pos2",
          "gcode_button extruder_grab2",
          "gcode_button extruder_pos3",
          "gcode_button extruder_grab3",
          "gcode_button extruder_pos4",
          "gcode_button extruder_grab4",
          "extruder1",
          "extruder2",
          "extruder3"},
         AmsType::TOOL_CHANGER,
         kZmodAfc,
         {},
         nullptr},
        {"built-in AFC on an AD5X",
         {"AFC", "AFC_IFS IFS", "AFC_lane lane1", "AFC_lane lane2", "AFC_lane lane3",
          "AFC_lane lane4", "zmod_color", "zmod", "extruder", "heater_bed",
          "filament_motion_sensor ifs_motion_sensor"},
         AmsType::AD5X_IFS,
         kMmu | kZmodAfc,
         {},
         nullptr},
        {"full AFC add-on on Z-Mod",
         {"AFC", "AFC_IFS IFS", "AFC_lane lane1", "AFC_lane lane2", "AFC_lane lane3",
          "AFC_lane lane4", "zmod_color", "zmod", "extruder", "heater_bed",
          "filament_motion_sensor ifs_motion_sensor", "AFC_extruder extruder", "AFC_hub IFS",
          "zmod_afc_full"},
         AmsType::AFC,
         kMmu,
         {},
         nullptr},
        {"AFC lanes without zmod_color",
         {"AFC", "AFC_BoxTurtle Turtle_1", "AFC_lane lane1", "AFC_lane lane2", "extruder"},
         AmsType::AFC,
         kMmu,
         {},
         nullptr},
        // Only ACE and the AFC stubs yield to the U1
        {"readable MMU on a U1",
         {"mmu", "mmu_encoder mmu_encoder", "filament_detect", "extruder", "heater_bed"},
         AmsType::HAPPY_HARE,
         kMmu | kSnapmaker,
         {},
         nullptr},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        helix::PrinterDiscovery hw;
        hw.parse_objects(nlohmann::json(r.objects));

        const auto& systems = hw.detected_ams_systems();
        REQUIRE(systems.size() == (r.type == AmsType::NONE ? 0u : 1u));
        CHECK(hw.mmu_type() == r.type);
        if (!systems.empty()) {
            CHECK(systems[0].type == r.type);
            if (r.system_name) {
                CHECK(systems[0].name == r.system_name);
            }
        }
        CHECK(hw.has_mmu() == static_cast<bool>(r.facts & kMmu));
        CHECK(hw.has_snapmaker() == static_cast<bool>(r.facts & kSnapmaker));
        CHECK(hw.has_afc_lite() == static_cast<bool>(r.facts & kAfcLite));
        CHECK(hw.has_zmod_afclite() == static_cast<bool>(r.facts & kZmodLite));
        CHECK(hw.has_zmod_afc() == static_cast<bool>(r.facts & kZmodAfc));
        CHECK(hw.has_tool_changer() == static_cast<bool>(r.facts & kToolChanger));
        CHECK(hw.ace_object_names() == r.ace_objects);
    }
}

TEST_CASE_METHOD(MultiBackendFixture,
                 "PrinterDiscovery: a toolchanger beside AFC is a coexisting filament system",
                 "[ams][multi-backend]") {
    helix::PrinterDiscovery hw;
    hw.parse_objects(nlohmann::json::array({"toolchanger", "tool T0", "tool T1", "AFC",
                                            "AFC_stepper lane1", "AFC_stepper lane2", "extruder",
                                            "extruder1", "heater_bed", "gcode_move"}));

    REQUIRE(hw.mmu_type() == helix::AmsType::AFC);
    CHECK(hw.has_filament_system(helix::AmsType::AFC));
    CHECK(hw.has_filament_system(helix::AmsType::TOOL_CHANGER));
    CHECK_FALSE(hw.has_filament_system(helix::AmsType::HAPPY_HARE));
    CHECK_FALSE(hw.has_filament_system(helix::AmsType::NONE));

    // A re-parse of a printer without the toolchanger drops it again.
    hw.parse_objects(nlohmann::json::array(
        {"AFC", "AFC_stepper lane1", "extruder", "heater_bed", "gcode_move"}));
    REQUIRE(hw.mmu_type() == helix::AmsType::AFC);
    CHECK(hw.has_filament_system(helix::AmsType::AFC));
    CHECK_FALSE(hw.has_filament_system(helix::AmsType::TOOL_CHANGER));
}

TEST_CASE_METHOD(MultiBackendFixture,
                 "AmsState: the backend is set, replaced, synced, torn down and set again",
                 "[ams][multi-backend]") {
    lv_init_safe();
    AmsState& ams = AmsState::instance();
    ams.clear_backends();
    ams.deinit_subjects();
    ams.init_subjects(false);

    ams.add_backend(AmsBackend::create_mock(3));
    REQUIRE(ams.get_backend() != nullptr);

    auto replacement = AmsBackend::create_mock(4);
    const AmsBackend* second = replacement.get();
    ams.set_backend(std::move(replacement));
    REQUIRE(ams.get_backend() == second);
    REQUIRE(lv_subject_get_int(ams.get_backend_count_subject()) == 1);

    ams.sync_from_backend();
    REQUIRE(lv_subject_get_int(ams.get_slot_count_subject()) == 4);
    REQUIRE(ams.get_slot_color_subject(3) != nullptr);

    ams.clear_backends();
    REQUIRE(ams.get_backend() == nullptr);

    ams.add_backend(AmsBackend::create_mock(4));
    ams.deinit_subjects();
    REQUIRE(ams.get_backend() == nullptr);
    REQUIRE(lv_subject_get_int(ams.get_backend_count_subject()) == 0);

    ams.init_subjects(false);
    REQUIRE(ams.get_backend() == nullptr);
    ams.add_backend(AmsBackend::create_mock(2));
    REQUIRE(ams.get_backend() != nullptr);
    ams.deinit_subjects();
}

TEST_CASE_METHOD(MultiBackendFixture, "AmsState: token'd slot accessors hand out the flat subjects",
                 "[ams][multi-backend]") {
    lv_init_safe();
    AmsState& ams = AmsState::instance();
    ams.deinit_subjects();
    ams.init_subjects(false);

    ams.set_backend(AmsBackend::create_mock(4));

    SubjectLifetime lt;
    REQUIRE(ams.get_slot_color_subject(3, lt) == ams.get_slot_color_subject(3));
    REQUIRE(lt);
    REQUIRE(ams.get_slot_status_subject(0, lt) == ams.get_slot_status_subject(0));
    REQUIRE(lt);
    REQUIRE(ams.get_slot_color_subject(AmsState::kMaxSlots, lt) == nullptr);
    REQUIRE_FALSE(lt);

    ams.deinit_subjects();
}

TEST_CASE_METHOD(MultiBackendFixture, "AmsState: update_slot refreshes a slot from the backend",
                 "[ams][multi-backend]") {
    lv_init_safe();
    AmsState& ams = AmsState::instance();
    ams.deinit_subjects();
    ams.init_subjects(false);

    ams.add_backend(AmsBackend::create_mock(4));

    lv_subject_t* color = ams.get_slot_color_subject(0);
    REQUIRE(color != nullptr);
    const auto expected = static_cast<int>(ams.get_backend()->get_slot_info(0).color_rgb);
    REQUIRE(expected != 0x123456);
    lv_subject_set_int(color, 0x123456);
    ams.update_slot(0);
    REQUIRE(lv_subject_get_int(color) == expected);

    ams.deinit_subjects();
}

TEST_CASE_METHOD(MultiBackendFixture,
                 "AmsState: a backend registered after the first reaches no subject",
                 "[ams][multi-backend]") {
    lv_init_safe();
    AmsState& ams = AmsState::instance();
    ams.clear_backends();
    ams.deinit_subjects();
    ams.init_subjects(false);

    ams.add_backend(AmsBackend::create_mock(4));
    auto owned = AmsBackend::create_mock(2);
    AmsBackend* second = owned.get();
    REQUIRE(ams.add_backend(std::move(owned)) == 1);
    ams.sync_from_backend();
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(lv_subject_get_int(ams.get_slot_count_subject()) == 4);

    // A sync would repaint the color from backend 0 and tick the revision.
    lv_subject_t* color = ams.get_slot_color_subject(0);
    lv_subject_set_int(color, 0x123456);
    const int revision = lv_subject_get_int(ams.get_ams_data_revision_subject());

    REQUIRE(second->start().success()); // raises STATE_CHANGED
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(lv_subject_get_int(color) == 0x123456);
    CHECK(lv_subject_get_int(ams.get_slot_count_subject()) == 4);
    CHECK(lv_subject_get_int(ams.get_ams_data_revision_subject()) == revision);

    second->stop();
    ams.clear_backends();
    ams.deinit_subjects();
}
