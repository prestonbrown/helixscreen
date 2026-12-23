// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file test_filament_panel_op_slot.cpp
 * @brief A real FilamentPanel over a recording backend: Load, Unload, button gating and cooldown
 *        all act on the dropdown-selected slot, resolved once through selected_op_slot().
 */

#include "ui_modal.h"
#include "ui_panel_filament.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/filament_panel_test_access.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/modal_answer.h"
#include "../test_helpers/scoped_shared_resource.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "ams_types.h"
#include "config.h"
#include "core/update_queue.h"
#include "post_op_cooldown_manager.h"
#include "print_start_phase.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "safety_settings_manager.h"
#include "tool_state.h"

#include <lvgl.h>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::AmsAction;
using helix::AmsSystemInfo;
using helix::AmsType;
using helix::AmsUnit;
using helix::PathTopology;
using helix::SlotInfo;
using helix::SlotStatus;

using helix::ToolState;
using helix::ToolTopology;
using TA = helix::ui::FilamentPanelTestAccess;
// AmsState / AmsBackendMock / AmsSystemInfo / AmsType live in the global namespace.

namespace {

/// Returns a test-set snapshot and records what the panel dispatches.
class RecordingBackend : public helix::AmsBackendMock {
  public:
    RecordingBackend() : helix::AmsBackendMock(4) {}

    AmsSystemInfo sys_{};  ///< Snapshot returned to the panel (test sets fields)
    int loaded_slot_ = -1; ///< Which slot reports "loaded at toolhead"
    PathTopology topology_ = PathTopology::HUB; ///< Simulated path topology (test sets)
    /// Presence the gating reads for every non-loaded lane. AVAILABLE by default
    /// so the button gating's slot_has_filament term never masks what a test is
    /// actually asserting; a test that cares sets it explicitly.
    SlotStatus slot_status_ = SlotStatus::AVAILABLE;
    /// AmsBackend::filament_ops_self_home() — true only on AD5X IFS in
    /// production. Decides whether a PAUSED print still refuses filament ops.
    bool self_homes_ = false;

    // Observed dispatches
    int last_load_slot = -999;
    int load_calls = 0;
    int last_unload_slot = -999;
    int unload_calls = 0;
    int last_change_tool = -999; ///< Tool passed to change_tool()
    int change_tool_calls = 0;   ///< How many times change_tool() dispatched

    [[nodiscard]] AmsSystemInfo get_system_info() const override {
        return sys_;
    }
    [[nodiscard]] PathTopology get_topology() const override {
        return topology_;
    }
    [[nodiscard]] int get_current_slot() const override {
        return sys_.current_slot;
    }
    [[nodiscard]] AmsType get_type() const override {
        return sys_.type;
    }
    // Force the AMS load branch in execute_load() (never the raw-macro fallback).
    [[nodiscard]] bool requires_slot_selection_for_load() const override {
        return true;
    }
    [[nodiscard]] bool slot_is_actively_loaded(int slot) const override {
        return slot == loaded_slot_;
    }
    [[nodiscard]] bool slot_has_filament_at_toolhead(int slot) const override {
        return slot == loaded_slot_;
    }
    std::map<int, std::string> material_; ///< Per-slot material name (absent = none)
    int parked_slot_ = -1;                ///< Which slot reports filament parked in its toolhead
    [[nodiscard]] bool slot_filament_parked_in_toolhead(int slot) const override {
        return slot == parked_slot_;
    }
    // Deterministic per-lane presence for the button gating (the base mock owns
    // its own slot table, which this test does not populate).
    [[nodiscard]] SlotInfo get_slot_info(int slot) const override {
        SlotInfo info;
        info.slot_index = slot;
        info.global_index = slot;
        info.mapped_tool = slot;
        info.status = (slot == loaded_slot_) ? SlotStatus::LOADED : slot_status_;
        if (auto it = material_.find(slot); it != material_.end()) {
            info.material = it->second;
        }
        return info;
    }
    /// AmsBackend::toolhead_filament_unaccounted(): filament at the nozzle that
    /// no lane claims. nullopt = no observation, the base contract's default.
    std::optional<bool> unaccounted_;
    [[nodiscard]] std::optional<bool> toolhead_filament_unaccounted() const override {
        return unaccounted_;
    }
    [[nodiscard]] helix::BackendTraits traits() const override {
        helix::BackendTraits t = helix::AmsBackendMock::traits();
        t.filament_ops_self_home = self_homes_;
        // A seated swap goes through change_tool() here, the planner's swap arm
        // these cases drive; the mock's Happy Hare persona swaps inside its load.
        t.load_swaps_seated_lane = false;
        return t;
    }

    helix::AmsError load_filament(int slot) override {
        last_load_slot = slot;
        ++load_calls;
        return helix::AmsErrorHelper::success();
    }
    helix::AmsError unload_filament(int slot) override {
        last_unload_slot = slot;
        ++unload_calls;
        return helix::AmsErrorHelper::success();
    }
    helix::AmsError change_tool(int t) override {
        last_change_tool = t;
        ++change_tool_calls;
        return helix::AmsErrorHelper::success();
    }
};

/// A real FilamentPanel over an injected RecordingBackend and topology.
struct OpSlotHarness {
    LVGLUITestFixture& fx;
    RecordingBackend* mock = nullptr;
    std::unique_ptr<FilamentPanel> panel;
    lv_obj_t* root = nullptr;
    /// Tests that change "Confirm tool changes" leave it as they found it.
    bool saved_confirm =
        helix::SafetySettingsManager::instance().get_tool_change_require_confirmation();

    ToolTopology topology;

    OpSlotHarness(LVGLUITestFixture& f, const AmsSystemInfo& sys, int loaded_slot,
                  const ToolTopology& topo)
        : fx(f), topology(topo) {
        // The panel wires observers on ToolState + AmsState in its ctor, so their
        // subjects must exist first. ToolState starts empty: the topology below
        // is the whole tool list, with no tools, mount report or topology left
        // by an earlier case.
        ToolState::instance().deinit_subjects();
        ToolState::instance().init_subjects(true);
        helix::AmsState::instance().init_subjects(true);

        // Inject the recording backend + topology BEFORE constructing the panel.
        auto owned = std::make_unique<RecordingBackend>();
        owned->sys_ = sys;
        owned->loaded_slot_ = loaded_slot;
        mock = owned.get();
        helix::AmsState::instance().set_backend(std::move(owned));
        helix::AmsState::instance().sync_from_backend(); // publishes ams_type != NONE
        ToolState::instance().set_ams_topology(topo);

        panel = std::make_unique<FilamentPanel>(fx.state(), fx.api());
        panel->init_subjects();

        root = static_cast<lv_obj_t*>(lv_xml_create(fx.test_screen(), "filament_panel", nullptr));
        REQUIRE(root != nullptr);
        panel->setup(root, fx.test_screen());

        // Flush deferred observer callbacks (active-tool sync, gating recompute).
        fx.process_lvgl(30);
    }

    /// The tool the panel works on. Several heads: aim the panel at it, as a
    /// tap on its Operations card cell does. One head behind a hub: the panel has no
    /// chooser and follows the lane the hub has in the head, so mount it.
    void select_tool(int idx) {
        if (ToolState::instance().has_multiple_toolheads()) {
            TA::choose_target(idx);
            return;
        }
        topology.active_tool = idx;
        ToolState::instance().set_ams_topology(topology);
        fx.process_lvgl(10);
    }

    ~OpSlotHarness() {
        helix::SafetySettingsManager::instance().set_tool_change_require_confirmation(
            saved_confirm);
        ModalStack::instance().clear();
        if (root) {
            lv_obj_delete(root); // delete UI subtree while panel subjects live
        }
        fx.process_lvgl(10);
        panel.reset(); // dtor deinits subjects + removes observers (subjects valid)
        helix::AmsState::instance().set_backend(nullptr);
        ToolState::instance().clear_ams_topology();
        helix::AmsState::instance().deinit_subjects();
        ToolState::instance().deinit_subjects();
    }
};

// Identity BoxTurtle/AFC snapshot: tool i -> slot i, lane 4 (slot 3) loaded to the toolhead. The
// load-vs-swap rule reads per-slot mapped_tool off the unit.
AmsSystemInfo boxturtle_sys() {
    AmsSystemInfo sys;
    sys.type = AmsType::AFC;
    sys.total_slots = 4;
    sys.current_slot = 3;
    sys.filament_loaded = true;
    sys.tool_to_slot_map = {0, 1, 2, 3};

    AmsUnit unit;
    unit.slot_count = 4;
    unit.connected = true;
    for (int i = 0; i < 4; ++i) {
        SlotInfo slot;
        slot.slot_index = i;
        slot.mapped_tool = i;
        unit.slots.push_back(slot);
    }
    sys.units.push_back(std::move(unit));
    return sys;
}

ToolTopology identity_topo() {
    ToolTopology topo;
    topo.tool_count = 4;
    topo.active_tool = 0;
    topo.tool_to_slot = {0, 1, 2, 3};
    return topo;
}

/// identity_topo() with a head per tool: the panel aims at a tool there, where
/// one head behind a hub has no tool choice.
ToolTopology head_per_tool_topo() {
    ToolTopology topo = identity_topo();
    topo.tool_extruder = {"extruder", "extruder1", "extruder2", "extruder3"};
    return topo;
}

} // namespace

// Through update_from_status(), which publishes print_lifecycle beside print_state_enum.
static void set_wire_state(helix::PrinterState& st, const char* wire) {
    st.update_from_status(nlohmann::json{{"print_stats", {{"state", wire}}}});
}

TEST_CASE_METHOD(LVGLUITestFixture, "Load and Unload act on the SELECTED tool's lane",
                 "[filament][op_slot][panel]") {
    enum class Call { None, ChangeTool, Load, Unload };
    struct Row {
        const char* name;
        bool u1; ///< Snapmaker U1 with current_slot stuck at -1, else BoxTurtle with lane 3 loaded
        int tool;
        bool unload;
        Call call;
        int arg;
    };
    const Row row = GENERATE(values<Row>({
        // Filament is seated, so this is a swap to slot 0's tool, never to current_slot 3.
        {"load another lane", false, 0, false, Call::ChangeTool, 0},
        {"unload the loaded lane", false, 3, true, Call::Unload, 3},
        {"unload an empty lane", false, 0, true, Call::None, 0},
        {"U1, stuck current_slot", true, 3, false, Call::Load, 3},
    }));
    CAPTURE(row.name);
    AmsSystemInfo sys = boxturtle_sys();
    if (row.u1) {
        sys = AmsSystemInfo{};
        sys.type = AmsType::SNAPMAKER;
        sys.total_slots = 4;
        sys.current_slot = -1;
        sys.filament_loaded = false;
        sys.tool_to_slot_map = {0, 1, 2, 3};
    }
    OpSlotHarness h(*this, sys, /*loaded_slot=*/row.u1 ? -1 : 3, identity_topo());
    h.select_tool(row.tool);
    REQUIRE(TA::selected_op_slot(*h.panel) == row.tool);

    if (row.unload)
        TA::execute_unload(*h.panel);
    else
        TA::execute_load(*h.panel);

    CHECK(h.mock->change_tool_calls == (row.call == Call::ChangeTool ? 1 : 0));
    CHECK(h.mock->load_calls == (row.call == Call::Load ? 1 : 0));
    CHECK(h.mock->unload_calls == (row.call == Call::Unload ? 1 : 0));
    if (row.call == Call::ChangeTool)
        CHECK(h.mock->last_change_tool == row.arg);
    else if (row.call == Call::Load)
        CHECK(h.mock->last_load_slot == row.arg);
    else if (row.call == Call::Unload)
        CHECK(h.mock->last_unload_slot == row.arg);
}

// Choosing a tool aims the panel; Load or Pick up is the deliberate change.
TEST_CASE_METHOD(LVGLUITestFixture, "A tool choice issues NO physical tool change",
                 "[filament][op_slot][panel]") {
    const auto topology = GENERATE(PathTopology::HUB, PathTopology::LINEAR, PathTopology::PARALLEL);
    CAPTURE(static_cast<int>(topology));
    OpSlotHarness h(*this, boxturtle_sys(), /*loaded_slot=*/3, identity_topo());
    h.mock->topology_ = topology;
    helix::SafetySettingsManager::instance().set_tool_change_require_confirmation(false);
    h.select_tool(1); // != active T0

    CHECK(h.mock->change_tool_calls == 0);
    CHECK(ModalStack::instance().stack_empty());
    CHECK(TA::target_tool(*h.panel) == 1);
}

namespace {

/// Sets the active extruder's reading and target, in degrees.
void set_nozzle(helix::PrinterState& st, int temp_c, int target_c) {
    lv_subject_set_int(st.temperature_state().get_active_extruder_target_subject(), target_c * 10);
    lv_subject_set_int(st.temperature_state().get_active_extruder_temp_subject(), temp_c * 10);
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

/// A ticket @p heater heated for: an op requested on a cold nozzle, run once hot.
helix::ui::FilamentOpTicket heated_ticket(helix::ui::FilamentOpHeater& heater,
                                          helix::PrinterState& st) {
    set_nozzle(st, 25, 0);
    helix::ui::FilamentOpTicket ticket = 0;
    helix::ui::PreheatRequest req;
    req.op = helix::ui::FilamentHeatOp::Extrude;
    req.run = [&ticket](helix::ui::FilamentOpTicket t) { ticket = t; };
    REQUIRE(heater.run_after_preheat(std::move(req)) ==
            helix::ui::FilamentOpHeater::Outcome::Heating);
    set_nozzle(st, 220, 220);
    REQUIRE(ticket != 0);
    return ticket;
}

/// Sets a per-printer config key for the duration of a test, then puts back what
/// was there. Config has no key-erase, so an absent key restores to `fallback` —
/// pass the same default the production reader uses and the state is equivalent.
template <typename T> class ScopedConfigValue {
  public:
    ScopedConfigValue(std::string key, T value, T fallback) : key_(std::move(key)) {
        auto* cfg = helix::Config::get_instance();
        prev_ = cfg->get<T>(key_, fallback);
        cfg->set<T>(key_, value);
    }
    ~ScopedConfigValue() {
        helix::Config::get_instance()->set<T>(key_, prev_);
    }

  private:
    std::string key_;
    T prev_;
};

} // namespace

// AFC and other filament systems run their own post-operation cooldown, so ours switches off:
// by setting, or by a zero delay (never "fire immediately").
TEST_CASE_METHOD(LVGLUITestFixture,
                 "A finished filament op schedules a cooldown only on a free "
                 "machine with auto-cooldown on",
                 "[filament][op_slot][panel][print_guard]") {
    struct Row {
        const char* name;
        const char* wire;
        bool preparing; ///< a host-side pre-start block, during which print_stats reads standby
        bool enabled;
        int delay_s;
        bool scheduled;
    };
    const Row row = GENERATE(values<Row>({
        {"idle", "standby", false, true, 120, true},
        {"printing", "printing", false, true, 120, false},
        {"preparing", "standby", true, true, 120, false},
        {"disabled", "standby", false, false, 120, false},
        {"zero delay", "standby", false, true, 0, false},
    }));
    CAPTURE(row.name);
    OpSlotHarness h(*this, boxturtle_sys(), /*loaded_slot=*/3, identity_topo());
    helix_test::ScopedSharedResource<helix::ui::FilamentOpHeater> heater(
        std::make_shared<helix::ui::FilamentOpHeater>(state()));
    const auto ticket = heated_ticket(heater.get(), state());

    auto* cfg = helix::Config::get_instance();
    ScopedConfigValue<bool> enabled(cfg->df() + "filament/auto_cooldown", row.enabled, true);
    ScopedConfigValue<int> delay(cfg->df() + "filament/cooldown_delay_seconds", row.delay_s, 120);

    auto& cd = PostOpCooldownManager::instance();
    cd.init();
    cd.cancel();
    process_lvgl(10);
    REQUIRE_FALSE(cd.has_pending_timer());

    set_wire_state(state(), row.wire);
    if (row.preparing) {
        state().print_state().set_print_start_state(helix::PrintStartPhase::BED_MESH, "", 0);
        process_lvgl(10);
    }

    heater.get().op_succeeded(ticket);
    if (row.delay_s == 0) {
        // A 0 ms timer would fire and null itself inside one process_lvgl() sweep, so only
        // drain: the timer's mere existence is the failure.
        helix::ui::UpdateQueue::instance().drain_until_empty();
    } else {
        process_lvgl(30);
    }
    CHECK(cd.has_pending_timer() == row.scheduled);

    if (row.preparing) {
        // The block ending hands the behavior back.
        state().print_state().set_print_start_state(helix::PrintStartPhase::IDLE, "", 0);
        process_lvgl(10);
        const auto later_ticket = heated_ticket(heater.get(), state());
        cd.cancel();
        process_lvgl(10);
        heater.get().op_succeeded(later_ticket);
        process_lvgl(30);
        CHECK(cd.has_pending_timer());
    }

    cd.cancel();
    process_lvgl(10);
}

TEST_CASE_METHOD(LVGLUITestFixture, "An AFC backend load completion schedules the post-op cooldown",
                 "[filament][op_slot][panel]") {
    // End-to-end: the panel heats a cold nozzle, an AFC load is dispatched
    // fire-and-forget, then the AMS action returns to IDLE (backend finished).
    // The heater's completion watch, armed by the dispatch, must leave a
    // cooldown pending for the heat it sent.
    OpSlotHarness h(*this, boxturtle_sys(), /*loaded_slot=*/3, identity_topo());
    h.select_tool(0); // slot 0 is NOT loaded (only slot 3 is) -> load proceeds
    helix_test::ScopedSharedResource<helix::ui::FilamentOpHeater> heater(
        std::make_shared<helix::ui::FilamentOpHeater>(state()));
    set_nozzle(state(), 25, 0);

    set_wire_state(state(), "standby");

    auto& cd = PostOpCooldownManager::instance();
    cd.init();
    cd.cancel();
    process_lvgl(10);
    REQUIRE_FALSE(cd.has_pending_timer());

    // Fire-and-forget backend op; op guard now active. Lane 3 is seated, so the
    // dispatch is the swap arm — the completion path is the same either way.
    TA::execute_load(*h.panel);
    REQUIRE(heater.get().pending());
    REQUIRE(h.mock->change_tool_calls == 0);
    set_nozzle(state(), 250, 250);
    REQUIRE(h.mock->change_tool_calls == 1);

    // Backend signals progress, then completion, via the shared AMS action subject.
    lv_subject_t* action = helix::AmsState::instance().get_ams_action_subject();
    lv_subject_set_int(action, static_cast<int>(AmsAction::LOADING));
    process_lvgl(10);
    lv_subject_set_int(action, static_cast<int>(AmsAction::IDLE));
    process_lvgl(30); // deferred observer -> op_succeeded + restore -> schedule

    CHECK(cd.has_pending_timer());

    cd.cancel();
    process_lvgl(10);
}

// Filament at the nozzle that no lane claims: whatever tool the panel names, Unload acts on the
// active head, not that tool's lane.
TEST_CASE_METHOD(LVGLUITestFixture, "AD5X: an unaccounted toolhead unloads from the active head",
                 "[filament][op_slot][panel][1324]") {
    struct Row {
        const char* name;
        bool unaccounted;
        bool clear; ///< the extruder-only "Not sure" answer rather than the Unload button
        std::optional<int> unloaded;
    };
    const Row row = GENERATE(values<Row>({
        {"Unload", true, false, helix::ui::kActiveHeadSlot},
        {"clear", true, true, helix::kClearToolheadSlot},
        {"clear, toolhead accounted for", false, true, std::nullopt},
    }));
    CAPTURE(row.name);
    AmsSystemInfo sys = boxturtle_sys();
    sys.type = AmsType::AD5X_IFS;
    sys.current_slot = -1;
    ToolTopology topo = identity_topo();
    topo.active_tool = -1;

    OpSlotHarness h(*this, sys, /*loaded_slot=*/-1, topo);
    h.mock->unaccounted_ = row.unaccounted;
    h.select_tool(1);
    process_lvgl(10);

    if (row.clear) {
        TA::handle_unload_button(*h.panel, helix::kClearToolheadSlot);
    } else {
        CHECK(TA::selected_op_slot(*h.panel) == helix::ui::kActiveHeadSlot);
        lv_subject_t* unload_disabled = lv_xml_get_subject(nullptr, "filament_unload_disabled");
        REQUIRE(unload_disabled != nullptr);
        CHECK(lv_subject_get_int(unload_disabled) == 0);
        TA::execute_unload(*h.panel);
    }
    REQUIRE(h.mock->unload_calls == (row.unloaded ? 1 : 0));
    if (row.unloaded)
        CHECK(h.mock->last_unload_slot == *row.unloaded);
}

// Print state gates the panel that is already open. Preparing and Paused are edges the raw
// print_state_enum or print_active do not show.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "Filament panel greys Load/Unload when a print owns the toolhead",
                 "[filament][op_slot][panel][print_guard]") {
    auto read = [](const char* name) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, name);
        REQUIRE(s != nullptr);
        return lv_subject_get_int(s);
    };
    auto set_job_state = [this](helix::PrintJobState st) {
        const char* wire = "standby";
        switch (st) {
        case helix::PrintJobState::PRINTING:
            wire = "printing";
            break;
        case helix::PrintJobState::PAUSED:
            wire = "paused";
            break;
        default:
            break;
        }
        set_wire_state(state(), wire);
        process_lvgl(10);
    };

    // A host-side pre-print block: print_stats still reads standby while the
    // pre-start G-code homes and probes. Raising the phase is what makes the
    // lifecycle Preparing.
    auto set_preprint_phase = [this](helix::PrintStartPhase phase) {
        state().print_state().set_print_start_state(phase, "", 0);
        process_lvgl(10);
    };

    OpSlotHarness h(*this, boxturtle_sys(), /*loaded_slot=*/3, identity_topo());
    h.select_tool(3); // T3 == the loaded lane
    process_lvgl(10);

    // Baseline, no print: slot 3 is loaded, so Load is greyed and Unload is live.
    REQUIRE(read("filament_load_disabled") == 1);
    REQUIRE(read("filament_unload_disabled") == 0);

    // A print starts while the panel is open. Setting the state subject must
    // drive the observer and re-gate BOTH buttons with no other interaction.
    set_job_state(helix::PrintJobState::PRINTING);
    CHECK(read("filament_load_disabled") == 1);
    CHECK(read("filament_unload_disabled") == 1);

    // The runout pause. AFC does not self-home, so refuse_if_printing() now
    // ALLOWS the unload here — pause-then-swap is the recovery Klipper asks for,
    // and the panel must hand the button back or the recovery is unreachable.
    set_job_state(helix::PrintJobState::PAUSED);
    CHECK(read("filament_load_disabled") == 1);   // slot 3 already loaded
    CHECK(read("filament_unload_disabled") == 0); // pause-then-swap

    // Same pause on a backend whose filament macro homes itself (AD5X IFS):
    // still refused, because the buried _G28 would probe into the part.
    h.mock->self_homes_ = true;
    set_job_state(helix::PrintJobState::PRINTING); // force an observed edge
    set_job_state(helix::PrintJobState::PAUSED);
    CHECK(read("filament_load_disabled") == 1);
    CHECK(read("filament_unload_disabled") == 1);
    h.mock->self_homes_ = false;

    // A host-side pre-print block owns the toolhead just as a running print does,
    // and print_stats cannot say so — this is the window the migration to the
    // lifecycle exists to cover. Unload must be refused here even though the wire
    // still reads standby.
    set_job_state(helix::PrintJobState::STANDBY);
    set_preprint_phase(helix::PrintStartPhase::BED_MESH);
    CHECK(read("filament_load_disabled") == 1);
    CHECK(read("filament_unload_disabled") == 1);
    set_preprint_phase(helix::PrintStartPhase::IDLE);

    // Cancelling/finishing the print hands the buttons back.
    set_job_state(helix::PrintJobState::STANDBY);
    CHECK(read("filament_load_disabled") == 1); // still loaded
    CHECK(read("filament_unload_disabled") == 0);
}

// Filament parked short of the nozzle, or a bypass strand at the sensor above the gears, is not
// loaded, so Load stays lit. UNKNOWN presence is not empty. A busy AMS greys both.
TEST_CASE_METHOD(LVGLUITestFixture, "Filament panel greys Load and Unload from the lane it aims at",
                 "[filament][op_slot][panel][op_gating][bypass]") {
    struct Row {
        const char* name;
        bool bypass; ///< the external strand is at the toolhead
        int loaded_slot;
        SlotStatus status; ///< the other lanes
        int parked_slot;
        int tool; ///< -1: no tool chosen
        int load_off, unload_off;
    };
    constexpr auto kAvailable = SlotStatus::AVAILABLE;
    const Row row = GENERATE_COPY(values<Row>({
        {"nothing parked", false, -1, kAvailable, -1, 2, 0, 1},
        {"parked in the toolhead", false, -1, kAvailable, 2, 2, 0, 0},
        {"empty lane", false, 3, SlotStatus::EMPTY, -1, 0, 1, 1},
        {"lane with filament", false, 3, kAvailable, -1, 0, 0, 1},
        {"unknown presence", false, 3, SlotStatus::UNKNOWN, -1, 0, 0, 1},
        {"the loaded lane", false, 3, kAvailable, -1, 3, 1, 0},
        {"bypass strand", true, -1, kAvailable, -1, -1, 0, 0},
    }));
    CAPTURE(row.name);
    auto read = [](const char* name) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, name);
        REQUIRE(s != nullptr);
        return lv_subject_get_int(s);
    };
    AmsSystemInfo sys = boxturtle_sys();
    if (row.bypass) {
        sys.supports_bypass = true;
        sys.current_slot = helix::ui::kExternalSpoolSlot;
        sys.filament_loaded = true;
    }
    OpSlotHarness h(*this, sys, row.loaded_slot,
                    row.bypass ? identity_topo() : head_per_tool_topo());
    h.mock->slot_status_ = row.status;
    h.mock->parked_slot_ = row.parked_slot;
    if (row.tool >= 0)
        h.select_tool(row.tool);
    process_lvgl(10);
    CHECK(read("filament_load_disabled") == row.load_off);
    CHECK(read("filament_unload_disabled") == row.unload_off);

    // An unload started elsewhere (the AMS panel, the printer) greys both until it ends.
    auto publish = [&](AmsAction action) {
        h.mock->sys_.action = action;
        lv_subject_set_int(helix::AmsState::instance().get_ams_action_subject(),
                           static_cast<int>(action));
        process_lvgl(10);
    };
    if (row.tool == row.loaded_slot && row.tool >= 0) {
        publish(AmsAction::UNLOADING);
        CHECK(read("filament_load_disabled") == 1);
        CHECK(read("filament_unload_disabled") == 1);
        publish(AmsAction::IDLE);
        CHECK(read("filament_unload_disabled") == 0);
    }
}

// Load and Unload preheat for the chosen lane; Purge, Extrude and Retract for the loaded one. One
// warning serves all five, so it hides only when both lanes name a material.
TEST_CASE_METHOD(LVGLUITestFixture, "Filament panel heat-first warning needs both lanes' material",
                 "[filament][op_slot][panel][op_gating]") {
    struct Row {
        const char* name;
        int loaded; ///< lane at the toolhead, -1 for none
        std::map<int, std::string> materials;
        int warning; ///< with T0 chosen
    };
    const Row row = GENERATE(values<Row>({
        {"nothing loaded, chosen lane named", -1, {{0, "PETG"}}, 0},
        {"only the loaded lane named", 3, {{3, "PETG"}}, 1},
        {"loaded lane unnamed", 2, {{0, "PETG"}}, 1},
        {"both named", 2, {{0, "PETG"}, {2, "PLA"}}, 0},
    }));
    CAPTURE(row.name);
    AmsSystemInfo sys = boxturtle_sys();
    sys.current_slot = row.loaded;
    sys.filament_loaded = row.loaded >= 0;
    for (const auto& [slot, material] : row.materials)
        sys.units[0].slots[static_cast<size_t>(slot)].material = material;
    OpSlotHarness h(*this, sys, row.loaded, identity_topo());
    h.mock->material_ = row.materials;
    REQUIRE_FALSE(helix::AmsState::instance().get_external_spool_info().has_value());
    lv_subject_t* warning = lv_xml_get_subject(nullptr, "filament_safety_warning_visible");
    REQUIRE(warning != nullptr);

    // Cold nozzle with T3 (no material of its own) chosen, then only the choice moves: that
    // alone re-evaluates the warning.
    h.select_tool(3);
    h.panel->set_temp(20, 0);
    process_lvgl(10);
    if (row.loaded != 3)
        CHECK(lv_subject_get_int(warning) == 1);
    h.select_tool(0);
    process_lvgl(10);
    REQUIRE(TA::selected_op_slot(*h.panel) == 0);
    CHECK(lv_subject_get_int(warning) == row.warning);
}
