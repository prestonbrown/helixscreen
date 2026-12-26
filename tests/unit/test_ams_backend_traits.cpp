// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Capability questions the real backends answer from constants, and the optional
// interfaces each one implements.

#include "ui_ams_slot.h"
#include "ui_filament_path_canvas.h"

#include "../helix_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/ams_backend_probes.h"
#include "../test_helpers/backend_user_edit.h"
#include "ams_backend.h"
#include "ams_backend_ace.h"
#include "ams_backend_ad5x_ifs.h"
#include "ams_backend_afc.h"
#include "ams_backend_cfs.h"
#include "ams_backend_happy_hare.h"
#include "ams_backend_indx.h"
#include "ams_backend_lane_status.h"
#include "ams_backend_mock.h"
#include "ams_backend_multiace.h"
#include "ams_backend_openams.h"
#include "ams_backend_qidi.h"
#include "ams_backend_row.h"
#include "ams_backend_snapmaker.h"
#include "ams_backend_toolchanger.h"
#include "ams_error.h"
#include "ams_state.h"
#include "ams_types.h"
#include "macro_param_cache.h"
#include "printer_discovery.h"
#include "src/ui/filament/ui_filament_path_internal.h"
#include "test_helpers/backend_harness.h"
#include "tool_state.h"

#include <algorithm>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

TEST_CASE("Each optional interface answers only on the backends that implement it",
          "[ams][traits][cfs][happy_hare][afc][toolchanger]") {
    helix::printer::AmsBackendCfs cfs(nullptr, nullptr);
    AmsBackendAce ace(nullptr, nullptr);
    AmsBackendAd5xIfs ad5x(nullptr, nullptr);
    AmsBackendAfc afc(nullptr, nullptr);
    AmsBackendHappyHare happy_hare(nullptr, nullptr);
    AmsBackendIndx indx(nullptr, nullptr);
    AmsBackendMultiAce multi_ace(nullptr, nullptr);
    AmsBackendOpenAms openams(nullptr, nullptr);
    AmsBackendQidi qidi(nullptr, nullptr);
    AmsBackendSnapmaker snapmaker(nullptr, nullptr);
    AmsBackendToolChanger tool_changer(nullptr, nullptr);
    AmsBackendMock mock(4);

    struct Row {
        const AmsBackend* backend;
        const ICfsCalibration* calibration = nullptr;
        const IGateSelector* gates = nullptr;
        const ILaneRecovery* recovery = nullptr;
        const INarrationMatcher* narration = nullptr;
        const IFeederControl* feeder = nullptr;
        const IStepOperation* steps = nullptr;
        const IInsertSignals* insert = nullptr;
        const IDryer* dryer = nullptr;
        const IPrintRouting* routing = nullptr;
        const ISpoolRetention* retention = nullptr;
        const IClogDetectionConfig* clog = nullptr;
        const IFirmwarePromptDedup* prompt_dedup = nullptr;
        const ISharedSpoolLanes* shared_spools = nullptr;
        const ILaneFaults* lane_faults = nullptr;
        const IRunoutOtherHead* runout_other_head = nullptr;
        const IRunoutReload* runout_reload = nullptr;
        const IPrintAreaIntrusion* print_area = nullptr;
        const ISpoolmanTagLinks* tag_links = nullptr;
        const IEditFollowUp* edit_follow_up = nullptr;
        const IToolPark* park = nullptr;
    };
    // An engine backend's dryer is a member of it, not the backend itself.
    const AmsBackend& openams_backend = openams;
    const IDryer* const openams_dryer = openams_backend.as<IDryer>();
    const AmsBackend& ace_backend = ace;
    const IDryer* const ace_dryer = ace_backend.as<IDryer>();
    const AmsBackend& qidi_backend = qidi;
    const IDryer* const qidi_dryer = qidi_backend.as<IDryer>();
    REQUIRE((openams_dryer != nullptr && ace_dryer != nullptr && qidi_dryer != nullptr));
    const Row rows[] = {
        {.backend = &ace, .dryer = ace_dryer},
        {.backend = &ad5x, .steps = &ad5x, .insert = &ad5x, .routing = &ad5x},
        {.backend = &multi_ace,
         .steps = &multi_ace,
         .insert = &multi_ace,
         .dryer = multi_ace.as<IDryer>(),
         .routing = &multi_ace,
         .shared_spools = &multi_ace,
         .runout_other_head = &multi_ace,
         .runout_reload = &multi_ace,
         .edit_follow_up = &multi_ace,
         .park = &multi_ace},
        {.backend = &openams, .dryer = openams_dryer},
        {.backend = &qidi, .dryer = qidi_dryer},
        {.backend = &snapmaker,
         .steps = &snapmaker,
         .insert = &snapmaker,
         .routing = &snapmaker,
         .runout_other_head = &snapmaker,
         .runout_reload = &snapmaker,
         .edit_follow_up = &snapmaker,
         .park = &snapmaker},
        {.backend = &indx, .feeder = &indx, .steps = &indx, .edit_follow_up = &indx, .park = &indx},
        {.backend = &tool_changer,
         .feeder = &tool_changer,
         .steps = &tool_changer,
         .park = &tool_changer},
        {.backend = &afc,
         .recovery = &afc,
         .narration = &afc,
         .insert = &afc,
         .dryer = afc.as<IDryer>(),
         .retention = &afc,
         .lane_faults = &afc,
         .park = &afc},
        {.backend = &cfs,
         .calibration = &cfs,
         .routing = &cfs,
         .print_area = &cfs,
         .tag_links = &cfs},
        {.backend = &happy_hare,
         .gates = &happy_hare,
         .dryer = happy_hare.as<IDryer>(),
         .clog = &happy_hare,
         .prompt_dedup = &happy_hare},
        {.backend = &mock, .gates = &mock, .dryer = &mock, .routing = &mock},
    };
    struct NothingImplementsThis {};
    for (const Row& row : rows) {
        INFO(ams_type_to_string(row.backend->get_type()));
        CHECK(row.backend->as<ICfsCalibration>() == row.calibration);
        CHECK(row.backend->as<IGateSelector>() == row.gates);
        CHECK(row.backend->as<ILaneRecovery>() == row.recovery);
        CHECK(row.backend->as<INarrationMatcher>() == row.narration);
        CHECK(row.backend->as<IFeederControl>() == row.feeder);
        CHECK(row.backend->as<IStepOperation>() == row.steps);
        CHECK(row.backend->as<IInsertSignals>() == row.insert);
        CHECK(row.backend->as<IDryer>() == row.dryer);
        CHECK(row.backend->as<IPrintRouting>() == row.routing);
        CHECK(row.backend->as<ISpoolRetention>() == row.retention);
        CHECK(row.backend->as<IClogDetectionConfig>() == row.clog);
        CHECK(row.backend->as<IFirmwarePromptDedup>() == row.prompt_dedup);
        CHECK(row.backend->as<ISharedSpoolLanes>() == row.shared_spools);
        CHECK(row.backend->as<ILaneFaults>() == row.lane_faults);
        CHECK(row.backend->as<IRunoutOtherHead>() == row.runout_other_head);
        CHECK(row.backend->as<IRunoutReload>() == row.runout_reload);
        CHECK(row.backend->as<IPrintAreaIntrusion>() == row.print_area);
        CHECK(row.backend->as<ISpoolmanTagLinks>() == row.tag_links);
        CHECK(row.backend->as<IEditFollowUp>() == row.edit_follow_up);
        CHECK(row.backend->as<IToolPark>() == row.park);
        // A start that promises a pre-print step needs something to build it.
        CHECK((!row.backend->requires_preprint_send() || row.routing != nullptr));
        CHECK(row.backend->as<NothingImplementsThis>() == nullptr);
        if (row.dryer == nullptr) {
            // Asked about a unit index that does not exist either.
            const DryerInfo dryer = dryer_info(*row.backend, 3);
            CHECK_FALSE(dryer.supported);
            CHECK_FALSE(dryer.active);
        }
    }
    // No capability and no narration template: the sidebar's coarse fallback.
    CHECK(operation_step_model(mock, StepOperationType::LOAD_SWAP).steps.empty());
    CHECK(operation_step_index_subject(mock, StepOperationType::LOAD_SWAP) == nullptr);
    CHECK_FALSE(dryer_info(afc, 0).supported);
}

// Runout ownership

// The traits that change what moves or what is saved: whether the bypass toggle
// may chain an unload, who raises a runout, and who owns a lane's identity.
TEST_CASE("chaining, runout and identity traits match the table",
          "[ams][traits][runout_traits][box_wins]") {
    struct Row {
        const char* name;
        BackendTraits traits;
        bool allows_implicit_chaining;
        bool raises_runout_fault;
        bool raises_runout_fault_during_job;
        bool parks_off_toolhead_when_idle;
        bool owns_lane_identity;
    };
    const Row rows[] = {
        {"Happy Hare", AmsBackendHappyHare::kTraits, false, true, true, false, false},
        {"AFC", AmsBackendAfc::kTraits, false, true, true, false, false},
        {"AD5X IFS", AmsBackendAd5xIfs::kTraits, true, true, false, true, false},
        {"CFS", helix::printer::AmsBackendCfs::kTraits, true, true, true, true, true},
        {"ACE", AmsBackendAce::kTraits, true, false, false, false, false},
        {"QIDI Box", AmsBackendQidi::kTraits, true, false, false, false, false},
        {"OpenAMS", AmsBackendOpenAms::kTraits, true, false, false, false, false},
        {"Tool changer", AmsBackendToolChanger::kTraits, true, false, false, false, false},
        {"Snapmaker", AmsBackendSnapmaker::kTraits, true, false, false, false, false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(row.traits.allows_implicit_chaining == row.allows_implicit_chaining);
        CHECK(row.traits.raises_runout_fault == row.raises_runout_fault);
        CHECK(row.traits.raises_runout_fault_during_job == row.raises_runout_fault_during_job);
        CHECK(row.traits.parks_filament_off_toolhead_when_idle == row.parks_off_toolhead_when_idle);
        CHECK(row.traits.firmware_owns_lane_identity == row.owns_lane_identity);
    }
}

// Every DeviceAction must name a section its own backend declares.
//
// AmsDeviceOperationsOverlay::populate_section_list() renders a row only for
// actions whose `section` string equals a declared section id. A backend that returns
// actions with an empty or undeclared section therefore returns actions the
// UI can never reach. This pins the pairing for every backend at once, so a
// new backend (or a conditionally-hidden section whose actions survive)
// cannot ship the mismatch.

namespace {

void require_actions_in_declared_sections(const char* backend_name,
                                          const helix::AmsBackend& backend) {
    auto sections = backend.get_device_sections();
    auto actions = backend.get_device_actions();

    std::vector<std::string> declared_ids;
    for (const auto& s : sections) {
        declared_ids.push_back(s.id);
    }

    // Every action must land in a declared section: an undeclared one renders
    // nowhere, and so does an empty section string once any section exists.
    for (const auto& a : actions) {
        INFO(backend_name << " action '" << a.id << "' names section '" << a.section << "'");
        CHECK(std::find(declared_ids.begin(), declared_ids.end(), a.section) != declared_ids.end());
    }
}

/// An INDX with every optional macro, discovered and fed one frame with a
/// mounted tool, so every section it can declare is declared.
class IndxProbe : public helix::AmsBackendIndx {
  public:
    IndxProbe() : helix::AmsBackendIndx(nullptr, nullptr) {
        using json = nlohmann::json;
        json objects = json::array(
            {"indx", "save_variables", "extruder", "toolhead", "gcode_macro TOOL_POSITIONS",
             "gcode_macro _TOOLCHANGE_VARS", "gcode_macro CHANGE_TOOL", "gcode_macro PARK_TOOL",
             "gcode_macro LOAD_FILAMENT", "gcode_macro T0", "gcode_macro T1"});
        for (const char* m : {"MODE_STEALTH", "MODE_NORMAL", "MODE_SPORT", "TC_CYCLE_ALL",
                              "MANUAL_TOOL_SEAT", "MANUAL_TOOL_REMOVE", "SET_TOOL_FILAMENT"}) {
            objects.push_back(std::string("gcode_macro ") + m);
        }
        helix::PrinterDiscovery hw;
        hw.parse_objects(objects);
        set_discovery(hw);
        size_tools(2);
        handle_status(json{{"save_variables", {{"variables", {{"active_tool", 0}}}}},
                           {"gcode_macro _TOOLCHANGE_VARS", {{"mode", "normal"}}}});
    }
};

} // namespace

TEST_CASE("AMS backends declare a section for every device action", "[ams][sections]") {
    AceProbe ace;
    require_actions_in_declared_sections("AmsBackendAce", ace);

    Ad5xIfsProbe ad5x_ifs;
    require_actions_in_declared_sections("AmsBackendAd5xIfs", ad5x_ifs);

    AfcProbe afc;
    require_actions_in_declared_sections("AmsBackendAfc", afc);

    CfsProbe cfs;
    require_actions_in_declared_sections("AmsBackendCfs", cfs);

    HappyHareProbe happy_hare;
    require_actions_in_declared_sections("AmsBackendHappyHare", happy_hare);

    QidiProbe qidi;
    require_actions_in_declared_sections("AmsBackendQidi", qidi);

    SnapmakerProbe snapmaker;
    require_actions_in_declared_sections("AmsBackendSnapmaker", snapmaker);

    ToolChangerProbe toolchanger;
    require_actions_in_declared_sections("AmsBackendToolChanger", toolchanger);

    helix::AmsBackendMock mock;
    require_actions_in_declared_sections("AmsBackendMock", mock);

    IndxProbe indx;
    REQUIRE_FALSE(indx.get_device_actions().empty());
    require_actions_in_declared_sections("AmsBackendIndx", indx);
}

using helix::AmsBackend;
using helix::AmsBackendMock;
using helix::AmsBackendToolChanger;

namespace {
/// Stands where runout_backup_for() answered nullopt, which is not a slot.
constexpr int kNoAnswer = -99;
} // namespace

TEST_CASE("An editable endless-spool lane answers -1 with no backup set and its backup once set",
          "[ams][endless_spool][runout_backup][2044]") {
    AmsBackendMock mock(4);
    REQUIRE(mock.get_endless_spool_capabilities().editable());
    REQUIRE(mock.get_system_info().total_slots == 4);
    for (int slot = 0; slot < mock.get_system_info().total_slots; ++slot) {
        REQUIRE(mock.set_endless_spool_backup(slot, -1).success());
    }
    REQUIRE(mock.get_endless_spool_config().groups.empty());

    // -1, not nullopt: the relation is the UI's to edit, so the lane's page
    // offers the other lanes to pick from. Nullopt would mean the firmware
    // picks a spool at runout and says nothing in advance.
    CHECK(mock.runout_backup_for(1).value_or(kNoAnswer) == -1);
    CHECK(mock.runout_backup_for(3).value_or(kNoAnswer) == -1);

    REQUIRE(mock.set_endless_spool_backup(1, 2).success());
    CHECK(mock.runout_backup_for(1).value_or(kNoAnswer) == 2);
    CHECK(mock.runout_backup_for(0).value_or(kNoAnswer) == -1);

    // Firmware-managed once it is published: still answered, only not editable.
    mock.set_endless_spool_editable(false);
    REQUIRE_FALSE(mock.get_endless_spool_capabilities().editable());
    CHECK(mock.runout_backup_for(1).value_or(kNoAnswer) == 2);
}

// A large multi-unit setup binds every lane up to kAmsMaxSlots.
//
// The 23-lane backend is the shape of a seven-unit AFC rig: twenty-two unit
// lanes plus a direct-drive extruder.

using helix::AmsState;
using helix::kAmsMaxSlots;
using helix::PathSegment;
using helix::SlotInfo;

namespace {

constexpr int kLargeRigLanes = 23;
constexpr int kLastLane = kLargeRigLanes - 1;

/// Give @p slot a colour and material no sample filament carries, so a match
/// proves the value came from this slot.
void paint_slot(AmsBackendMock& mock, int slot, uint32_t color, const char* material) {
    SlotInfo info = mock.get_slot_info(slot);
    info.color_rgb = color;
    info.material = material;
    REQUIRE(helix::test::apply_edit(mock, slot, info).success());
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "ams_slot: lane 23 shows its material, not the unbound dash",
                 "[ams][slot_ceiling][ui]") {
    ui_ams_slot_register();
    auto& ams = AmsState::instance();
    ams.init_subjects(true);
    auto owned = std::make_unique<AmsBackendMock>(kLargeRigLanes);
    paint_slot(*owned, kLastLane, 0x2266AA, "PETG");
    ams.set_backend(std::move(owned));
    ams.sync_from_backend();

    const std::string index = std::to_string(kLastLane);
    const char* attrs[] = {"slot_index", index.c_str(), nullptr};
    auto* slot = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "ams_slot", attrs));
    REQUIRE(slot != nullptr);
    lv_obj_t* material = lv_obj_find_by_name(slot, "material_label");
    REQUIRE(material != nullptr);
    CHECK(std::string(lv_label_get_text(material)) == "PETG");

    lv_obj_delete(slot);
    ams.clear_backends();
}

TEST_CASE_METHOD(LVGLUITestFixture, "FilamentPath: the canvas takes every lane up to the ceiling",
                 "[ams][slot_ceiling][filament_path]") {
    lv_obj_t* path = ui_filament_path_canvas_create(test_screen());
    REQUIRE(path != nullptr);
    ui_filament_path_canvas_set_slot_count(path, kLargeRigLanes);
    ui_filament_path_canvas_set_slot_filament(path, kLastLane, static_cast<int>(PathSegment::HUB),
                                              0x2266AA);
    CHECK(ui_filament_path_canvas_get_slot_filament(path, kLastLane) ==
          static_cast<int>(PathSegment::HUB));
    ui_filament_path_canvas_set_slot_count(path, kAmsMaxSlots + 1);
    CHECK(helix::ui::fpath::get_data(path)->slot_count == kAmsMaxSlots);
    lv_obj_delete(path);
}

namespace {

/// ToolState's subjects for one case, as test_tool_state_ams_topology.cpp sets them up.
struct ScopedToolState {
    ScopedToolState() {
        helix::ToolState::instance().init_subjects(/*register_xml=*/false);
    }
    ~ScopedToolState() {
        helix::ToolState::instance().clear_ams_topology();
        helix::ToolState::instance().deinit_subjects();
    }
};

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "AmsState: a tool wired to no lane is fed by the lane mapped to it",
                 "[ams][tool-state][lane_truth]") {
    // No topology has reached ToolState, so no tool names a backend lane: the
    // lane whose mapped_tool names the tool feeds it.
    ScopedToolState tool_state;
    auto& ams = AmsState::instance();
    ams.init_subjects(true);
    auto owned = std::make_unique<AmsBackendMock>(4);
    SlotInfo info = owned->get_slot_info(2);
    info.spoolman_id = 5150;
    REQUIRE(helix::test::apply_edit(*owned, 2, info).success());
    const int tool = owned->get_slot_info(2).mapped_tool;
    REQUIRE(tool >= 0);
    ams.set_backend(std::move(owned));
    for (const auto& wired : helix::ToolState::instance().tools()) {
        REQUIRE(wired.backend_index < 0);
    }

    const auto lane = ams.lane_feeding_tool(tool);
    REQUIRE(lane.has_value());
    CHECK(lane->slot == 2);
    CHECK(lane->info.spoolman_id == 5150);
    CHECK_FALSE(ams.lane_feeding_tool(-1).has_value());

    ams.clear_backends();
}

// Every subscription backend answers "is this slot index valid" through
// AmsSubscriptionBackend::validate_slot_index (#1624). Driving each concrete
// backend through the base's name proves none of them shadows it with a copy of
// its own, and driving the edit entry points proves none of them skips it.

namespace {

/// Reaches the base's protected validator and slot count through the concrete
/// backend's scope, so a backend-local validate_slot_index would be the one
/// called here.
template <class B> class SlotIndexProbe : public B {
  public:
    SlotIndexProbe() : B(nullptr, nullptr) {}

    AmsError check(int slot_index) const {
        return this->validate_slot_index(slot_index);
    }
    void set_total_slots(int n) {
        std::lock_guard<std::mutex> lock(this->mutex_);
        this->system_info_.total_slots = n;
    }
    void mark_running() {
        this->running_.store(true);
    }
};

} // namespace

TEMPLATE_TEST_CASE("Every subscription backend bounds slot indices through the base validator",
                   "[ams][slot_index]", AmsBackendAce, AmsBackendAd5xIfs, AmsBackendAfc,
                   AmsBackendHappyHare, AmsBackendQidi, AmsBackendSnapmaker, AmsBackendToolChanger,
                   printer::AmsBackendCfs) {
    HelixTestFixture fixture;
    SlotIndexProbe<TestType> backend;
    // 3 matches no backend's hardware constant, so a copy bounded by kNumTools
    // or kNumPorts answers differently from the base.
    backend.set_total_slots(3);

    CHECK(backend.check(0).success());
    CHECK(backend.check(2).success());
    CHECK(backend.check(-2).result == AmsResult::INVALID_SLOT);
    CHECK(backend.check(3).result == AmsResult::INVALID_SLOT);

    SECTION("every slot entry point refuses an index outside the range") {
        // A fresh backend per call, so one refusal's leftover state (a busy
        // action, a claim) cannot answer for the next. Where a backend checks
        // something else first (nothing loaded, operation unsupported, tool not
        // in the map) the refusal is that answer; elsewhere it is the validator's.
        auto fresh = [] {
            auto b = std::make_unique<SlotIndexProbe<TestType>>();
            b->set_total_slots(3);
            b->mark_running();
            return b;
        };
        auto refused_as_bad_slot = [](const AmsError& err, bool validator_answers) {
            CHECK_FALSE(err.success());
            if (validator_answers) {
                CHECK(err.result == AmsResult::INVALID_SLOT);
            }
        };
        constexpr bool is_cfs = std::is_same_v<TestType, printer::AmsBackendCfs>;
        constexpr bool is_ad5x = std::is_same_v<TestType, AmsBackendAd5xIfs>;
        constexpr bool is_qidi = std::is_same_v<TestType, AmsBackendQidi>;
        constexpr bool eject_validates = is_ad5x || is_qidi ||
                                         std::is_same_v<TestType, AmsBackendAfc> ||
                                         std::is_same_v<TestType, AmsBackendHappyHare>;
        constexpr bool mapping_validates = is_qidi || is_cfs;

        for (int bad : {-2, 3}) {
            CAPTURE(bad);
            // -2 is CFS's external-spool target, not a bay.
            refused_as_bad_slot(fresh()->load_filament(bad), !is_cfs || bad != -2);
            refused_as_bad_slot(fresh()->eject_lane(bad), eject_validates);
            if (!is_ad5x) {
                // AD5X's plugin tool table reads an out-of-range slot as "unmap".
                refused_as_bad_slot(fresh()->set_tool_mapping(0, bad), mapping_validates);
            }
        }
        // -1, -2 and -3 are unload sentinels, so a bad unload index is past
        // the end or below them; the base refuses both on every backend.
        refused_as_bad_slot(fresh()->unload_filament(3), true);
        refused_as_bad_slot(fresh()->unload_filament(-4), true);
    }

    SECTION("an edit to an index outside the range is refused as a bad slot") {
        CHECK(test::apply_edit(backend, -2, SlotInfo{}).result == AmsResult::INVALID_SLOT);
        CHECK(test::apply_edit(backend, 3, SlotInfo{}).result == AmsResult::INVALID_SLOT);
    }
}

TEST_CASE("the mock backend reports a bad index without deadlocking", "[ams][numbering]") {
    // AmsBackendMock is the one backend whose noun comes from state mutex_
    // protects, and every operation already holds mutex_ when it rejects an
    // index. mutex_ is not recursive, so this call returning at all is half the
    // assertion.
    AmsBackendMock mock(4);
    REQUIRE(mock.get_type() == AmsType::HAPPY_HARE); // the mock's default persona
    const auto err = helix::test::apply_edit(mock, 9, helix::SlotInfo{});
    CHECK(err.result == AmsResult::INVALID_SLOT);
    CHECK(err.user_msg == "Gate: Invalid number");
}

using helix::AmsType;

// Telemetry's ams.type and features are a published schema the dashboard groups by:
// an existing value must never change.
TEST_CASE("Each backend row keeps its classification, spellings and telemetry names",
          "[ams][traits][telemetry]") {
    struct Expected {
        AmsType type;
        const char* slug;
        bool http_poll, tool_changer, filament_system, names_sensors;
        const char* telemetry_feature;
        std::vector<std::string> aliases;
    };
    using helix::ams_backend_row;
    using helix::ams_type_from_string;
    // clang-format off
    const Expected rows[] = {
        {AmsType::NONE, "unknown", false, false, false, false, nullptr, {}},
        {AmsType::HAPPY_HARE, "happy_hare", false, false, true, true, "mmu_happy_hare", {"mmu", "happy_hare", "Happy Hare"}},
        {AmsType::AFC, "afc", false, false, true, true, "mmu_afc", {"afc", "AFC"}},
        {AmsType::ACE, "ace", true, false, true, false, nullptr, {"valgace", "ValgACE", "bunnyace", "BunnyACE", "duckace", "DuckACE", "ace", "ACE Pro"}},
        {AmsType::TOOL_CHANGER, "tool_changer", false, true, false, false, "tool_changer", {"toolchanger", "tool_changer", "Tool Changer"}},
        {AmsType::AD5X_IFS, "ifs", true, false, true, true, nullptr, {"ad5x_ifs", "ad5x ifs", "ad5x", "ifs"}},
        {AmsType::CFS, "cfs", false, false, true, true, nullptr, {"cfs", "CFS", "box"}},
        {AmsType::SNAPMAKER, "snapmaker", false, true, true, false, nullptr, {"snapmaker", "Snapmaker", "snapswap", "SnapSwap"}},
        {AmsType::QIDI_BOX, "qidi_box", false, false, true, false, nullptr, {"qidi_box", "QIDI Box", "qidibox"}},
        {AmsType::OPENAMS, "openams", false, false, true, false, nullptr, {"openams", "OpenAMS", "oams_manager"}},
        {AmsType::INDX, "indx", false, true, false, false, nullptr, {"indx", "INDX"}},
        {AmsType::LANE_STATUS, "lane_status", false, false, true, false, nullptr, {"lane_status", "Lane Status"}},
    };
    // clang-format on
    REQUIRE(std::size(rows) == std::size(helix::kAmsTypeTraits));
    for (const Expected& want : rows) {
        const helix::AmsBackendRow& row = ams_backend_row(want.type);
        CAPTURE(helix::ams_type_to_string(want.type));
        CHECK(row.type == want.type);
        CHECK(std::string(helix::ams_type_telemetry_slug(want.type)) == want.slug);
        CHECK(row.needs_http_poll == want.http_poll);
        CHECK(helix::is_tool_changer(want.type) == want.tool_changer);
        CHECK(helix::is_filament_system(want.type) == want.filament_system);
        CHECK((row.owns_filament_sensor != nullptr) == (row.construct && want.names_sensors));
        CHECK(std::string(row.telemetry_feature ? row.telemetry_feature : "") ==
              (want.telemetry_feature ? want.telemetry_feature : ""));
        for (const std::string& alias : want.aliases) {
            CAPTURE(alias);
            CHECK(ams_type_from_string(alias) == want.type);
        }
    }
    // A value with no row answers as NONE, and a spelling matches exactly.
    CHECK(ams_backend_row(static_cast<AmsType>(64)).type == AmsType::NONE);
    for (const char* unknown : {"", "ACE", "Mmu", "cfs ", "AD5X IFS"}) {
        CHECK(ams_type_from_string(unknown) == AmsType::NONE);
    }
}
