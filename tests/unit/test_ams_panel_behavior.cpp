// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_edit_overlay.h"
#include "ui_ams_slot.h"
#include "ui_filament_path_canvas.h"
#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_panel_ams.h"
#include "ui_panel_ams_overview.h"
#include "ui_utils.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/ams_panel_test_access.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/mock_bypass.h"
#include "../test_helpers/mock_printer.h"
#include "../test_helpers/modal_answer.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "../test_helpers/tool_switcher_rig.h"
#include "ams_backend_afc.h"
#include "ams_backend_cfs.h"
#include "ams_backend_mock.h"
#include "ams_backend_toolchanger.h"
#include "ams_state.h"
#include "ams_types.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "filament_op_execute.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "safety_settings_manager.h"
#include "test_helpers/afc_wire.h"
#include "test_helpers/cfs_test_access.h"
#include "test_helpers/filament_panel_macro_harness.h"
#include "test_helpers/filament_panel_test_access.h"
#include "test_helpers/load_filament_expression_default.h"
#include "test_helpers/printer_state_test_access.h"
#include "test_helpers/toolchanger_test_access.h"
#include "test_helpers/toolchanger_test_helper.h"
#include "tool_change_request.h"
#include "tool_state.h"

#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

// A built AmsPanel follows a backend change the color observer does not see: a lane's
// material alone (#981, #1065), and an idle lane unloading under its path tube (#1045).

namespace {

// Read slot 0's material-label text: the first slot widget's own label, wherever
// the unit view has placed it.
std::string slot0_material_text(AmsPanel& panel) {
    lv_obj_t* slot_grid = lv_obj_find_by_name(panel.get_panel(), "slot_grid");
    REQUIRE(slot_grid != nullptr);
    REQUIRE(lv_obj_get_child_count(slot_grid) > 0);
    lv_obj_t* material_label = ui_ams_slot_get_material_label(lv_obj_get_child(slot_grid, 0));
    REQUIRE(material_label != nullptr);
    return std::string(lv_label_get_text(material_label));
}

/// AFC reports a new material for lane 1, its color unchanged.
template <typename Afc> void report_lane1_material(Afc& afc, const char* material) {
    afc.fire_status({{"AFC_stepper lane1", {{"material", material}}}});
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "AmsPanel redraws a material-only change and an unloaded lane",
                 "[ui_integration][ams][regression][981][1065]") {
    constexpr int kIdleSlot = 1;
    AmsState::instance().init_subjects(true); // before XML creation so bindings resolve
    // Lane 1 is in the toolhead and holds PLA; lanes 2 to 4 are loaded and idle.
    helix::test::RegisteredAfc<> afc;
    auto* backend = &*afc;
    AmsState::instance().sync_from_backend();

    ensure_ams_widgets_registered();
    AmsPanel panel(state(), &api());
    panel.init_subjects();
    lv_obj_t* panel_obj =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "ams_panel", nullptr));
    REQUIRE(panel_obj != nullptr);
    panel.setup(panel_obj, test_screen());
    panel.on_activate(); // a shown panel builds its slots
    lv_obj_update_layout(test_screen());
    process_lvgl(50);
    panel.refresh_slots();
    process_lvgl(20);
    REQUIRE(slot0_material_text(panel) == "PLA");

    // Shown: the sync alone redraws the label.
    report_lane1_material(*backend, "PETG");
    AmsState::instance().sync_from_backend();
    process_lvgl(20);
    CHECK(slot0_material_text(panel) == "PETG");

    // Hidden, then reopened.
    panel.on_deactivate(DeactivateReason::NavigateAway);
    report_lane1_material(*backend, "ABS");
    AmsState::instance().sync_from_backend();
    process_lvgl(20);
    panel.on_activate();
    process_lvgl(20);
    CHECK(slot0_material_text(panel) == "ABS");

    lv_obj_t* canvas = lv_obj_find_by_name(panel.get_panel(), "path_canvas");
    REQUIRE(canvas != nullptr);
    REQUIRE(ui_filament_path_canvas_get_slot_filament(canvas, kIdleSlot) !=
            static_cast<int>(PathSegment::NONE));
    backend->fire_status({{"AFC_stepper lane2",
                           {{"load", false},
                            {"prep", false},
                            {"status", "None"},
                            {"filament_status", "Not Ready"}}}});
    AmsState::instance().sync_from_backend();
    AmsState::instance().bump_slots_version();
    REQUIRE(backend->get_slot_filament_segment(kIdleSlot) == PathSegment::NONE);
    panel.refresh_slots();
    process_lvgl(20);
    CHECK(ui_filament_path_canvas_get_slot_filament(canvas, kIdleSlot) ==
          static_cast<int>(PathSegment::NONE));

    panel.on_deactivate(DeactivateReason::NavigateAway);
    panel.clear_panel_reference();
    lv_obj_delete(panel_obj);
    process_lvgl(10);
}

TEST_CASE_METHOD(XMLTestFixture, "AmsPanel activation builds its slots once",
                 "[ui_integration][ams]") {
    AmsState::instance().init_subjects(true);
    helix::test::RegisteredAfc<> afc;
    AmsState::instance().sync_from_backend();

    ensure_ams_widgets_registered();

    AmsPanel panel(state(), &api());
    panel.init_subjects();
    lv_obj_t* panel_obj =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "ams_panel", nullptr));
    REQUIRE(panel_obj != nullptr);
    // Activated before the queue drains, as a push activates a freshly built panel.
    panel.setup(panel_obj, test_screen());
    panel.on_activate();
    lv_obj_t* slot_grid = lv_obj_find_by_name(panel.get_panel(), "slot_grid");
    REQUIRE(slot_grid != nullptr);
    lv_obj_t* first_slot = lv_obj_get_child(slot_grid, 0);
    REQUIRE(first_slot != nullptr);
    bool rebuilt = false;
    lv_obj_add_event_cb(
        first_slot, [](lv_event_t* e) { *static_cast<bool*>(lv_event_get_user_data(e)) = true; },
        LV_EVENT_DELETE, &rebuilt);

    // The slot-count observer's first notification is still queued, and carries
    // the count on_activate() just built for.
    process_lvgl(50);
    CHECK_FALSE(rebuilt);

    // A count that bounces back before the queued rebuild runs leaves the slots alone.
    lv_subject_t* count = AmsState::instance().get_slot_count_subject();
    lv_subject_set_int(count, 5);
    lv_subject_set_int(count, 4);
    process_lvgl(50);
    CHECK_FALSE(rebuilt);

    panel.on_deactivate(DeactivateReason::NavigateAway);
    panel.clear_panel_reference();
    lv_obj_delete(panel_obj);
    process_lvgl(10);
}

// AmsPanel: what each tap does

namespace {

struct ToolheadTapFixture : public XMLTestFixture {
    ToolheadTapFixture() {
        test::set_wire_state(state(), PrintJobState::STANDBY);
        ensure_ams_widgets_registered();
        panel = std::make_unique<AmsPanel>(state(), &api());
        panel->init_subjects();
        panel_obj = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "ams_panel", nullptr));
        REQUIRE(panel_obj != nullptr);
        panel->setup(panel_obj, test_screen());
        panel->on_activate();
        lv_obj_update_layout(test_screen());
        process_lvgl(50);
        REQUIRE(rig.backend->get_topology() == PathTopology::PARALLEL);
        REQUIRE(ToolState::instance().active_tool_index() == 0);
    }

    ~ToolheadTapFixture() override {
        ModalStack::instance().clear();
        panel->on_deactivate(DeactivateReason::NavigateAway);
        panel->clear_panel_reference();
        lv_obj_delete(panel_obj);
        process_lvgl(10);
        panel.reset();
    }

    void set_confirm(bool on) {
        SafetySettingsManager::instance().set_tool_change_require_confirmation(on);
    }

    ToolChangerRig rig{3};
    std::unique_ptr<AmsPanel> panel;
    lv_obj_t* panel_obj = nullptr;
};

} // namespace

TEST_CASE_METHOD(ToolheadTapFixture, "a tube tap never changes tool, whatever the setting",
                 "[ams][path][toolhead_tap]") {
    for (bool confirm : {false, true}) {
        CAPTURE(confirm);
        set_confirm(confirm);
        AmsPanelTestAccess::tap_lane(*panel, 1);
        CHECK(rig.backend->change_tool_calls == 0);
        CHECK(ModalStack::instance().stack_empty());
        CHECK(AmsPanelTestAccess::context_menu_open(*panel));
    }
}

TEST_CASE_METHOD(ToolheadTapFixture, "the mounted head's tap opens the slot menu",
                 "[ams][path][toolhead_tap]") {
    set_confirm(false);
    AmsPanelTestAccess::tap_toolhead(*panel, 0);
    CHECK(rig.backend->change_tool_calls == 0);
    CHECK(AmsPanelTestAccess::context_menu_open(*panel));
}

TEST_CASE_METHOD(ToolheadTapFixture, "a refused head tap says why and opens and sends nothing",
                 "[ams][path][toolhead_tap]") {
    struct Row {
        const char* name;
        AmsAction action;
        bool printing, spools_on_bed, confirm;
        std::string says;
    };
    const Row row = GENERATE(
        Row{"loading", AmsAction::LOADING, false, false, false, ui::busy_refusal().user_msg},
        Row{"checking", AmsAction::CHECKING, false, false, false, ui::busy_refusal().user_msg},
        Row{"waiting on the user", AmsAction::PAUSED, false, false, false,
            "The filament system needs attention"},
        Row{"printing", AmsAction::IDLE, true, false, true,
            "Cannot run filament operation while printing"},
        Row{"spools on the bed", AmsAction::IDLE, false, true, false, ""});
    CAPTURE(row.name);
    set_confirm(row.confirm);
    rig.backend->report_action = row.action;
    if (row.printing) {
        test::set_wire_state(state(), PrintJobState::PRINTING);
    }
    state().print_state().set_spool_latch(row.spools_on_bed);

    AmsPanelTestAccess::tap_toolhead(*panel, 1);

    CHECK(rig.backend->change_tool_calls == 0);
    CHECK(ModalStack::instance().stack_empty());
    CHECK_FALSE(AmsPanelTestAccess::context_menu_open(*panel));
    REQUIRE(rig.warnings.size() == 1);
    CHECK(rig.warnings[0].find(row.says) != std::string::npos);
    state().print_state().set_spool_latch(false);
}

namespace {

class LoadedCardTapFixture : public LVGLUITestFixture {
  public:
    LoadedCardTapFixture() {
        animations_were_enabled_ = DisplaySettingsManager::instance().get_animations_enabled();
        DisplaySettingsManager::instance().set_animations_enabled(false);
        helix::ui::destroy_static_panels();
        lv_obj_t* panels[kUiPanelCount] = {nullptr};
        panels[static_cast<int>(PanelId::Home)] = lv_obj_create(test_screen());
        panels[static_cast<int>(PanelId::Controls)] = lv_obj_create(test_screen());
        NavigationManager::instance().set_panels(panels);

        auto mock = std::make_unique<AmsBackendMock>(4);
        mock->set_operation_delay(0);
        REQUIRE(mock->start().success());
        backend_ = mock.get();
        AmsState::instance().set_backend(std::move(mock));
        AmsState::instance().init_subjects(true);
        spoolman_ = lv_xml_get_subject(nullptr, "printer_has_spoolman");
        REQUIRE(spoolman_ != nullptr);
        spoolman_was_ = lv_subject_get_int(spoolman_);
        lv_subject_set_int(spoolman_, 1);
    }

    ~LoadedCardTapFixture() override {
        lv_subject_set_int(spoolman_, spoolman_was_);
        helix::ui::destroy_static_panels();
        helix::ui::UpdateQueue::instance().drain();
        AmsState::instance().set_backend(nullptr);
        DisplaySettingsManager::instance().set_animations_enabled(animations_were_enabled_);
    }

    void settle() {
        backend_->wait_for_operation_thread();
        AmsState::instance().sync_from_backend();
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(50);
    }

    AmsBackendMock* backend_ = nullptr;
    lv_subject_t* spoolman_ = nullptr;
    int32_t spoolman_was_ = 0;
    bool animations_were_enabled_ = true;
};

} // namespace

TEST_CASE_METHOD(LoadedCardTapFixture, "a tap on the loaded card opens the loaded lane's spool",
                 "[ams][loaded_card][ui_integration]") {
    const int linked_id = GENERATE(0, 42);
    CAPTURE(linked_id);
    SlotInfo info = backend_->get_slot_info(1);
    info.spoolman_id = linked_id;
    REQUIRE(helix::test::apply_edit(*backend_, 1, info).success());
    if (backend_->is_filament_loaded()) {
        REQUIRE(backend_->unload_filament(backend_->get_current_slot()).success());
    }
    settle();

    navigate_to_ams_panel();
    settle();
    AmsPanel* panel = get_existing_ams_panel();
    REQUIRE(panel != nullptr);
    lv_obj_t* card = lv_obj_find_by_name(panel->get_panel(), "current_loaded_card");
    REQUIRE(card != nullptr);
    auto& overlay = helix::ui::get_ams_edit_overlay();

    // Nothing loaded: the card takes no taps, and a tap that lands anyway opens nothing.
    CHECK_FALSE(lv_obj_is_clickable(card));
    lv_obj_send_event(card, LV_EVENT_CLICKED, nullptr);
    settle();
    CHECK_FALSE(overlay.is_visible());

    REQUIRE(backend_->load_filament(1).success());
    settle();
    REQUIRE(backend_->get_current_slot() == 1);
    REQUIRE(lv_obj_is_clickable(card));

    // A press anywhere on the card lands on the card, not on a child that eats it. The buffer
    // meter is the one exception: it takes its own taps, for the buffer's detail.
    lv_obj_update_layout(card);
    std::vector<lv_obj_t*> pending{card};
    while (!pending.empty()) {
        lv_obj_t* obj = pending.back();
        pending.pop_back();
        for (uint32_t i = 0; i < lv_obj_get_child_count(obj); ++i) {
            lv_obj_t* child = lv_obj_get_child(obj, static_cast<int32_t>(i));
            if (lv_obj_is_hidden(child)) {
                continue;
            }
            lv_area_t a;
            lv_obj_get_coords(child, &a);
            lv_point_t centre{(a.x1 + a.x2) / 2, (a.y1 + a.y2) / 2};
            const char* name = lv_obj_get_name(child);
            INFO((name ? name : "(unnamed)"));
            if (name && std::string(name) == "buffer_mini") {
                CHECK(lv_indev_search_obj(card, &centre) == child);
                continue;
            }
            pending.push_back(child);
            CHECK(lv_indev_search_obj(card, &centre) == card);
        }
    }

    lv_obj_send_event(card, LV_EVENT_CLICKED, nullptr);
    settle();
    REQUIRE(overlay.is_visible());
    lv_subject_t* view = lv_xml_get_subject(nullptr, "ams_edit_view");
    REQUIRE(view != nullptr);
    CHECK(lv_subject_get_int(view) == helix::ui::AmsEditOverlay::kViewEditor);
    // A linked spool opens on Edit Spool; an unlinked lane on Assign Spool, to pick one.
    lv_subject_t* mode = lv_xml_get_subject(nullptr, "ams_edit_mode");
    REQUIRE(mode != nullptr);
    CHECK(lv_subject_get_int(mode) == (linked_id ? helix::ui::AmsEditOverlay::kModeEdit
                                                 : helix::ui::AmsEditOverlay::kModeAssign));

    NavigationManager::instance().go_back();
    settle();
}

// AmsState::any_bypass_active() — the signal the pre-print check reads.
//
// PreflightValidator reasons purely over AmsState::collect_available_slots(), and
// bypass is deliberately not a slot in that vector. So when the machine prints
// from its bypass / external spool, no mapping can satisfy the gcode's T0 and the
// validator would block every such print with "T0 has no filament loaded". The
// validator's escape hatch is a bypass flag supplied by the caller, and this is
// the accessor that supplies it.
//
// Pinned here separately from test_preflight_validator.cpp because the validator
// tests are pure and never touch AmsState: a correct validator wired to a signal
// that is always false would leave the bug fully intact and every one of those
// tests green.

namespace {

/// Install a started mock backend and hand back the raw pointer.
AmsBackendMock* install_mock(AmsState& ams, int slots) {
    auto mock = std::make_unique<AmsBackendMock>(slots);
    auto* raw = mock.get();
    ams.set_backend(std::move(mock));
    raw->start();
    REQUIRE(helix::test::unload_for_bypass(*raw));
    return raw;
}

/// Clear AmsState's backends on scope exit. AmsState is a singleton, so a test
/// that installs a backend and walks away leaves it live for every test that
/// runs afterwards.
struct ScopedBackends {
    ~ScopedBackends() {
        AmsState::instance().set_backend(nullptr);
    }
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "AmsState bypass check covers every backend, not just the first",
                 "[ams][ams_state][bypass]") {
    ScopedBackends cleanup;
    auto& ams = AmsState::instance();
    ams.init_subjects(false);

    // set_backend() clears and installs backend 0; add_backend() appends backend 1.
    auto* primary = install_mock(ams, 4);
    auto secondary_owned = std::make_unique<AmsBackendMock>(4);
    auto* secondary = secondary_owned.get();
    REQUIRE(ams.add_backend(std::move(secondary_owned)) == 1);
    secondary->start();
    REQUIRE(helix::test::unload_for_bypass(*secondary));

    REQUIRE_FALSE(ams.any_bypass_active());

    // Bypass on the SECOND backend only. A get_backend()-based implementation
    // (backend 0 alone) reports false here and the false block returns.
    REQUIRE(secondary->enable_bypass().success());
    REQUIRE_FALSE(primary->is_bypass_active());
    REQUIRE(secondary->is_bypass_active());
    CHECK(ams.any_bypass_active());
}

namespace {

/// Captures dispatched gcode and lets a test drive the homed answer. With no api_, a failed send
/// reaches ensure_homed_then() only through the returned AmsError.
class HomingProbeBackend : public helix::AmsBackendAfc {
  public:
    HomingProbeBackend() : helix::AmsBackendAfc(nullptr, nullptr) {}

    helix::AmsError execute_gcode(const std::string& gcode) override {
        if (fail_next_gcode) {
            return helix::AmsError(helix::AmsResult::COMMAND_FAILED, "boom", "boom");
        }
        captured.push_back(gcode);
        return helix::AmsErrorHelper::success();
    }
    helix::AmsError execute_gcode(const std::string& gcode,
                                  helix::SharedCallback<void()> on_complete) override {
        if (fail_next_gcode) {
            return helix::AmsError(helix::AmsResult::COMMAND_FAILED, "boom", "boom");
        }
        captured.push_back(gcode);
        if (on_complete) {
            on_complete();
        }
        return helix::AmsErrorHelper::success();
    }
    bool toolhead_homed() const override {
        return homed;
    }

    bool homed = true;
    bool fail_next_gcode = false;
    std::vector<std::string> captured;
};

} // namespace

TEST_CASE("ensure_homed_then reports G28 failure through on_error", "[ams][homing]") {
    LVGLTestFixture fixture;
    HomingProbeBackend backend;
    backend.homed = false;
    backend.fail_next_gcode = true;

    std::string seen;
    backend.ensure_homed_then("CHANGE_TOOL LANE=lane1", nullptr,
                              [&seen](const MoonrakerError& e) { seen = e.message; });

    CHECK(seen == "boom");
    CHECK(backend.captured.empty());
}

// FilamentPanel: an unhomed macro-tier load homes only when its profile says so

namespace {

using PanelAccess = helix::ui::FilamentPanelTestAccess;

/// A FilamentPanel whose load reaches the configured-macro tier on an unhomed
/// printer with a hot nozzle.
struct UnhomedMacroLoad {
    UnhomedMacroLoad() {
        // helix::ensure_homed_then() reads the process-wide printer state; the
        // panel reads its own.
        helix::PrinterStateTestAccess::reset(get_printer_state());
        get_printer_state().init_subjects(false);
        get_printer_state().update_from_status({{"toolhead", {{"homed_axes", ""}}}});
        h.state.update_from_status({{"toolhead", {{"homed_axes", ""}}},
                                    {"extruder", {{"temperature", 240.0}, {"target", 240.0}}}});
        h.cache_macros({{"LOAD_FILAMENT", helix::test::kLoadFilamentExpressionDefault}});
    }

    void press_load() {
        PanelAccess::handle_load_button(*h.panel);
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    void execute_load_needing_home() {
        PanelAccess::set_home_before_load_macro(*h.panel, true);
        PanelAccess::execute_load(*h.panel);
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    /// How many sent scripts start with @p word.
    [[nodiscard]] long count_sent(const std::string& word) const {
        long n = 0;
        for (const auto& line : h.client.gcode_script_history()) {
            if (line == word || line.rfind(word + " ", 0) == 0) {
                ++n;
            }
        }
        return n;
    }

    /// Position of the first sent script starting with @p word, or -1.
    [[nodiscard]] long first_sent(const std::string& word) const {
        const auto& sent = h.client.gcode_script_history();
        for (size_t i = 0; i < sent.size(); ++i) {
            if (sent[i] == word || sent[i].rfind(word + " ", 0) == 0) {
                return static_cast<long>(i);
            }
        }
        return -1;
    }

    helix::test::FilamentPanelMacroHarness h;
};

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "An unhomed macro-tier load homes only when its profile says so",
                 "[filament][homing]") {
    UnhomedMacroLoad t;

    SECTION("an unrecognized macro is sent with no G28") {
        t.press_load();
        CHECK(t.first_sent("LOAD_FILAMENT") >= 0);
        CHECK(t.first_sent("G28") < 0);
    }

    SECTION("a macro that needs a home gets G28, then itself, with no prompt") {
        t.execute_load_needing_home();
        const long home = t.first_sent("G28");
        const long load = t.first_sent("LOAD_FILAMENT");
        REQUIRE(home >= 0);
        REQUIRE(load >= 0);
        CHECK(home < load);
        CHECK(t.count_sent("LOAD_FILAMENT") == 1);
    }

    SECTION("a home that fails sends no macro") {
        t.h.client.force_next_gcode_error(MoonrakerErrorType::UNKNOWN, "Homing failed", "G28");
        t.execute_load_needing_home();
        CHECK(t.first_sent("G28") >= 0);
        CHECK(t.first_sent("LOAD_FILAMENT") < 0);
        // The op's own failure path ran: nothing is left waiting on the guard.
        CHECK(PanelAccess::operation_timer(*t.h.panel) == nullptr);
    }
}
