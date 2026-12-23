// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @brief The AMS sidebar's action buttons take their gates from the print, the backend
 * and the unit's state.
 */

#include "ui_ams_recover_state_modal.h"
#include "ui_ams_selector_menu.h"
#include "ui_ams_sidebar.h"
#include "ui_modal.h"

#include "../helix_test_fixture.h"
#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/ace_backend_test_helper.h"
#include "../test_helpers/ams_backend_openams_fixtures.h"
#include "../test_helpers/widget_in_tree.h"
#include "ams_backend_ad5x_ifs.h"
#include "ams_backend_happy_hare.h"
#include "ams_backend_mock.h"
#include "ams_backend_snapmaker.h"
#include "ams_error.h"
#include "ams_state.h"
#include "ams_types.h"
#include "config.h"
#include "core/static_subject_registry.h"
#include "core/update_queue.h"
#include "filament_op_execute.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "macro_param_cache.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "standard_macros.h"
#include "test_helpers/afc_wire.h"
#include "test_helpers/ams_sidebar_xml.h"
#include "test_helpers/happy_hare_test_fixtures.h"
#include "test_helpers/print_state_test_drivers.h"
#include "test_helpers/scoped_moonraker_api.h"
#include "test_helpers/toolchanger_test_helper.h"
#include "tool_state.h"

#include <lvgl.h>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

namespace {
/// A batch-capable backend whose per-head state the test fixes: the picker's
/// rows and the sidebar's Load/Unload gating both read
/// can_unload_from_toolhead() and get_slot_info(), so this is the seam they
/// share. Lane presence defaults to UNKNOWN (the backend publishes none),
/// which the load rule reads as permissive.
class FixedHeadsBackend : public helix::AmsBackendSnapmaker {
  public:
    explicit FixedHeadsBackend(std::vector<bool> unloadable,
                               std::vector<helix::SlotStatus> presence = {})
        : helix::AmsBackendSnapmaker(nullptr, nullptr), unloadable_(std::move(unloadable)),
          presence_(std::move(presence)) {}

    helix::AmsSystemInfo get_system_info() const override {
        helix::AmsSystemInfo info;
        info.total_slots = static_cast<int>(unloadable_.size());
        return info;
    }
    helix::SlotInfo get_slot_info(int slot_index) const override {
        helix::SlotInfo slot;
        slot.slot_index = slot_index;
        if (slot_index >= 0 && slot_index < static_cast<int>(presence_.size())) {
            slot.status = presence_[slot_index];
        }
        return slot;
    }
    bool can_unload_from_toolhead(int slot_index) const override {
        return slot_index >= 0 && slot_index < static_cast<int>(unloadable_.size()) &&
               unloadable_[slot_index];
    }

  private:
    std::vector<bool> unloadable_;
    std::vector<helix::SlotStatus> presence_;
};

/// Builds the production sidebar over a chosen backend, so the gating subjects
/// carry the value production would show. setup() ends in
/// refresh_button_gating(), which is the path under test.
struct SidebarDirectionGateFixture : public XMLTestFixture {
    void build(std::unique_ptr<helix::AmsBackend> backend) {
        helix::AmsState::instance().set_backend(std::move(backend));
        helix::AmsState::instance().init_subjects(true);
        helix::AmsState::instance().sync_from_backend();

        helix::test::register_ams_sidebar_xml();
        // Built the way ams_panel.xml builds it: the sidebar sits inside a
        // panel, named, and setup() takes the panel. find_by_name matches
        // descendants, so passing the sidebar itself would not find it.
        panel_ = lv_obj_create(test_screen());
        const char* attrs[] = {"name", "ams_operation_sidebar", nullptr};
        root_ = static_cast<lv_obj_t*>(lv_xml_create(panel_, "ams_sidebar", attrs));
        REQUIRE(root_ != nullptr);
        sidebar_ = std::make_unique<helix::ui::AmsOperationSidebar>(state());
        REQUIRE(sidebar_->setup(panel_));
    }

    ~SidebarDirectionGateFixture() override {
        sidebar_.reset(); // cancels the stall watchdog before the tree goes
        if (panel_ && helix::test::widget_in_tree(panel_)) {
            lv_obj_delete(panel_); // takes the sidebar tree with it
        }
        panel_ = nullptr;
        root_ = nullptr;
        helix::AmsState::instance().set_backend(nullptr);
    }

    [[nodiscard]] static int gate_value(const char* name) {
        lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
        REQUIRE(subject != nullptr);
        return lv_subject_get_int(subject);
    }

    [[nodiscard]] lv_obj_t* button(const char* name) const {
        lv_obj_t* btn = lv_obj_find_by_name(root_, name);
        REQUIRE(btn != nullptr);
        return btn;
    }

    std::unique_ptr<helix::ui::AmsOperationSidebar> sidebar_;
    lv_obj_t* panel_ = nullptr; // the panel root handed to setup()
    lv_obj_t* root_ = nullptr;  // the sidebar component itself
};

} // namespace

TEST_CASE_METHOD(SidebarDirectionGateFixture,
                 "AMS sidebar Load and Unload gate per direction on a batch backend",
                 "[ams][sidebar][batch]") {
    SECTION("heads loaded with no tool on the carriage keep Unload live") {
        build(std::make_unique<FixedHeadsBackend>(std::vector<bool>{true, false, true, false}));
        lv_subject_t* loaded = helix::AmsState::instance().get_filament_loaded_subject();
        REQUIRE(loaded != nullptr);
        REQUIRE(lv_subject_get_int(loaded) == 0); // no tool on the carriage
        CHECK(gate_value("ams_sidebar_unload_picks") == 1);
        CHECK_FALSE(lv_obj_is_hidden(button("btn_load")));
        CHECK(lv_obj_is_hidden(button("btn_unload")));
        CHECK_FALSE(lv_obj_is_hidden(button("btn_batch_unload")));
        CHECK(gate_value("ams_sidebar_unload_disabled") == 0);
        CHECK(gate_value("ams_sidebar_load_disabled") == 0);
    }
    SECTION("every head already loaded disables Load, not Unload") {
        build(std::make_unique<FixedHeadsBackend>(std::vector<bool>{true, true, true, true}));
        CHECK(gate_value("ams_sidebar_unload_disabled") == 0);
        CHECK(gate_value("ams_sidebar_load_disabled") == 1);
    }
    SECTION("a one-head backend keeps the aggregate rule and gains a Load button") {
        // The aggregate flag says loaded while no head answers can_unload: the
        // per-head rule leaking into non-batch backends would grey this out.
        class LoadedButStuckBackend : public helix::AmsBackendMock {
          public:
            LoadedButStuckBackend() : helix::AmsBackendMock(4) {}
            bool can_unload_from_toolhead(int) const override {
                return false;
            }
        };
        auto mock = std::make_unique<LoadedButStuckBackend>();
        REQUIRE(mock->start().success());
        build(std::move(mock));
        CHECK(gate_value("ams_sidebar_unload_picks") == 0);
        CHECK_FALSE(lv_obj_is_hidden(button("btn_load")));
        CHECK(lv_obj_is_hidden(button("btn_batch_unload")));
        CHECK_FALSE(lv_obj_is_hidden(button("btn_unload")));
        lv_subject_t* loaded = helix::AmsState::instance().get_filament_loaded_subject();
        REQUIRE(loaded != nullptr);
        REQUIRE(lv_subject_get_int(loaded) == 1); // something IS loaded
        CHECK(gate_value("ams_sidebar_unload_disabled") == 0);
    }
}

TEST_CASE_METHOD(SidebarDirectionGateFixture,
                 "AMS sidebar gating returns to its defaults on close and on a printer switch",
                 "[ams][sidebar][gating_lifetime]") {
    // A U1 sidebar routes Unload through the head picker, and no later one may inherit that.
    build(std::make_unique<FixedHeadsBackend>(std::vector<bool>{true, false, true, false}));
    REQUIRE(gate_value("ams_sidebar_unload_picks") == 1);

    SECTION("close") {
        sidebar_.reset();
        CHECK(gate_value("ams_sidebar_unload_picks") == 0);
        CHECK(gate_value("ams_sidebar_unload_hidden") == 0);
        lv_obj_t* fresh =
            static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "ams_sidebar", nullptr));
        REQUIRE(fresh != nullptr);
        lv_obj_t* unload = lv_obj_find_by_name(fresh, "btn_unload");
        REQUIRE(unload != nullptr);
        CHECK_FALSE(lv_obj_is_hidden(unload));
        lv_obj_delete(fresh);
    }
    SECTION("printer switch") {
        // The subjects come from a process-once registration, so they stay published.
        auto& registry = StaticSubjectRegistry::instance();
        using Scope = StaticSubjectRegistry::Scope;
        REQUIRE(registry.deinit_one("AmsSidebarButtonGatingReset", Scope::PrinterSwitch));
        REQUIRE(registry.deinit_one("AmsSidebarButtonGating", Scope::PrinterSwitch));
        CHECK(gate_value("ams_sidebar_unload_picks") == 0);
        CHECK(gate_value("ams_sidebar_unload_disabled") == 1);
        CHECK(gate_value("ams_sidebar_supports_reset") == 1);
        // Still registered for the next switch.
        CHECK(registry.deinit_one("AmsSidebarButtonGatingReset", Scope::PrinterSwitch));
    }
}

namespace {

/// ToolState for a plain multi-extruder printer with @p extruders heater
/// objects, the toolhead driving extruder @p active.
void seed_tools(const std::vector<std::string>& extruders, int active) {
    helix::ToolState::instance().init_subjects(true);
    nlohmann::json objects = nlohmann::json::array();
    for (const auto& e : extruders) {
        objects.push_back(e);
    }
    helix::PrinterDiscovery hw;
    hw.parse_objects(objects);
    helix::ToolState::instance().init_tools(hw);
    helix::ToolState::instance().update_from_status(
        {{"toolhead", {{"extruder", extruders[static_cast<size_t>(active)]}}}});
    REQUIRE(helix::ToolState::instance().active_tool_index() == active);
}

} // namespace

TEST_CASE_METHOD(SidebarDirectionGateFixture,
                 "AMS sidebar shows the mounted line on multi-head printers only",
                 "[ams][sidebar][mounted]") {
    SECTION("several heads, T1 mounted") {
        seed_tools({"extruder", "extruder1", "extruder2"}, 1);
        build(std::make_unique<helix::AmsBackendMock>(3));
        CHECK(gate_value("ams_sidebar_mounted_shown") == 1);
        lv_subject_t* text = lv_xml_get_subject(nullptr, "ams_sidebar_mounted_text");
        REQUIRE(text != nullptr);
        // A tool change after the sidebar is up reaches the line.
        helix::ToolState::instance().update_from_status(
            {{"toolhead", {{"extruder", "extruder2"}}}});
        process_lvgl(10);
        const int active = helix::ToolState::instance().active_tool_index();
        REQUIRE(active >= 0);
        CHECK(std::string(lv_subject_get_string(text)) == helix::ui::mounted_tool_text(active));
        CHECK_FALSE(lv_obj_is_hidden(button("mounted_line")));
    }
    SECTION("one head") {
        seed_tools({"extruder"}, 0);
        build(std::make_unique<helix::AmsBackendMock>(4));
        CHECK(gate_value("ams_sidebar_mounted_shown") == 0);
        CHECK(lv_obj_is_hidden(button("mounted_line")));
    }
}

TEST_CASE_METHOD(SidebarDirectionGateFixture,
                 "AMS sidebar greys every action and says why while the unit is offline",
                 "[ams][sidebar][ad5x_ifs][2240]") {
    auto owned = std::make_unique<helix::test::GcodeCaptureBackend<helix::AmsBackendAd5xIfs>>();
    auto* backend = owned.get();
    const auto frame = [](bool available) {
        return nlohmann::json{
            {"zmod_ifs",
             {{"available", available}, {"Chan", 1}, {"Ports", {true, true, false, false}}}}};
    };
    backend->feed(frame(true));
    build(std::move(owned));
    // The live panel's wiring (attach()): the link drops with no action or slot edge.
    sidebar_->init_observers();
    REQUIRE(gate_value("ams_sidebar_reset_disabled") == 0);

    backend->feed(frame(false));
    helix::ui::UpdateQueue::instance().drain_until_empty();
    const std::string refusal = backend->link_refusal().user_msg;
    REQUIRE_FALSE(refusal.empty());
    CHECK(gate_value("ams_sidebar_load_disabled") == 1);
    CHECK(gate_value("ams_sidebar_unload_disabled") == 1);
    CHECK(gate_value("ams_sidebar_reset_disabled") == 1);
    CHECK(gate_value("ams_sidebar_action_reason_shown") == 1);
    CHECK(lv_subject_get_string(lv_xml_get_subject(nullptr, "ams_sidebar_action_reason")) ==
          refusal);
    CHECK(lv_obj_has_state(button("btn_unload"), LV_STATE_DISABLED));

    backend->feed(frame(true));
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(gate_value("ams_sidebar_reset_disabled") == 0);
    CHECK(lv_subject_get_string(lv_xml_get_subject(nullptr, "ams_sidebar_action_reason")) !=
          refusal);
}

TEST_CASE_METHOD(SidebarDirectionGateFixture,
                 "Happy Hare switched off: Enable takes Check slots' cell and refuses under a job",
                 "[ams][sidebar][print_guard][happy_hare]") {
    // No API behind the backend, so its own refusal stays out of the way and only the
    // sidebar's can stop the command.
    auto owned = std::make_unique<AmsBackendHappyHareTestHelper>();
    AmsBackendHappyHareTestHelper& hh = *owned;
    hh.initialize_test_gates(4);
    hh.set_running(true);
    hh.test_parse_mmu_state({{"enabled", true}, {"is_homed", true}});
    build(std::move(owned));
    // The live panel's wiring (attach()): the switch-off and the print move no action or slot.
    sidebar_->init_observers();
    REQUIRE(gate_value("ams_sidebar_check_gates_shown") == 1);
    REQUIRE(gate_value("ams_sidebar_enable_shown") == 0);

    hh.test_parse_mmu_state({{"enabled", false}});
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(gate_value("ams_sidebar_enable_shown") == 1);
    CHECK(gate_value("ams_sidebar_check_gates_shown") == 0);
    lv_obj_t* enable = button("btn_enable");
    CHECK_FALSE(lv_obj_has_state(enable, LV_STATE_DISABLED));

    for (auto job : {helix::PrintJobState::PRINTING, helix::PrintJobState::PAUSED}) {
        CAPTURE(static_cast<int>(job));
        helix::test::set_wire_state(state(), job);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        CHECK(lv_obj_has_state(enable, LV_STATE_DISABLED));
        hh.clear_captured_gcodes();
        lv_obj_send_event(enable, LV_EVENT_CLICKED, nullptr);
        CHECK(hh.captured_gcodes.empty());
    }

    helix::test::set_wire_state(state(), helix::PrintJobState::STANDBY);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK_FALSE(lv_obj_has_state(enable, LV_STATE_DISABLED));
    hh.clear_captured_gcodes();
    lv_obj_send_event(enable, LV_EVENT_CLICKED, nullptr);
    CHECK(hh.captured_gcodes == std::vector<std::string>{"MMU ENABLE=1"});
}

using helix::RecoverStateRequest;
using helix::ui::AmsRecoverStateModal;

namespace {
/// Records what the modal asks for instead of acting on it.
class RecordingMock : public helix::AmsBackendMock {
  public:
    using helix::AmsBackendMock::AmsBackendMock;
    helix::AmsError recover_with_state(const RecoverStateRequest& request) override {
        requests.push_back(request);
        return helix::AmsErrorHelper::success();
    }
    std::vector<RecoverStateRequest> requests;
};

RecordingMock* install(int slots) {
    auto mock = std::make_unique<RecordingMock>(slots);
    RecordingMock* raw = mock.get();
    helix::AmsState::instance().init_subjects(true);
    helix::AmsState::instance().set_backend(std::move(mock));
    raw->start();
    return raw;
}

void click_primary() {
    lv_obj_t* dialog = ModalStack::instance().top_dialog();
    REQUIRE(dialog != nullptr);
    lv_obj_t* btn = lv_obj_find_by_name(dialog, "btn_primary");
    REQUIRE(btn != nullptr);
    lv_obj_send_event(btn, LV_EVENT_CLICKED, nullptr);
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "Recover state modal sends the pre-filled gate on confirm",
                 "[ams][recover_state]") {
    RecordingMock* mock = install(4);
    const int current = mock->get_system_info().current_slot;

    REQUIRE(AmsRecoverStateModal::show_owned());
    CHECK(ModalStack::instance().top_component_name() == "ams_recover_state_modal");
    click_primary();
    process_lvgl(20);

    REQUIRE(mock->requests.size() == 1);
    CHECK(mock->requests[0].slot == (current >= 0 ? current : -1));
    CHECK_FALSE(mock->requests[0].loaded.has_value());
    helix::AmsState::instance().set_backend(nullptr);
}

TEST_CASE_METHOD(LVGLUITestFixture, "Recover state modal sends nothing to a backend it never saw",
                 "[ams][recover_state]") {
    install(4);
    REQUIRE(AmsRecoverStateModal::show_owned());

    // The rows were built for a 4-gate system; a 6-gate one replaced it.
    RecordingMock* replacement = install(6);
    click_primary();
    process_lvgl(20);

    CHECK(replacement->requests.empty());
    CHECK(ModalStack::instance().top_component_name() != "ams_recover_state_modal");
    helix::AmsState::instance().set_backend(nullptr);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Selector-menu Recover opens the modal when the backend can take it",
                 "[ams][recover_state]") {
    install(4);
    helix::ui::ams_dispatch_selector_action(helix::ui::AmsSelectorMenu::SelectorAction::RECOVER);
    process_lvgl(20);
    CHECK(ModalStack::instance().top_component_name() == "ams_recover_state_modal");
    helix::AmsState::instance().set_backend(nullptr);
}

// ACE recover() needs only a started backend, because a stuck operation is what it is for.

using helix::AmsAction;
using helix::AmsResult;

TEST_CASE_METHOD(HelixTestFixture, "ACE recover needs a started backend and works while busy",
                 "[ams][ace][reset_recover_gate]") {
    AmsBackendAceTestHelper helper;

    SECTION("not started") {
        CHECK(helper.recover().result == AmsResult::NOT_CONNECTED);
        CHECK(helper.captured_gcodes.empty());
    }
    SECTION("busy loading still sends ACE_RECOVER") {
        helper.set_running(true);
        helper.set_test_action(AmsAction::LOADING);
        REQUIRE(helper.recover().success());
        CHECK(helper.captured_gcodes == std::vector<std::string>{"ACE_RECOVER"});
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "ACE reset and recover are unavailable on native GoKlipper",
                 "[ams][ace][reset_recover_gate][reset_availability]") {
    helix::Config::get_instance();
    AmsBackendAceTestHelper helper;
    helper.set_running(true);
    helix::PrinterDiscovery hw;

    SECTION("filament_hub: neither command exists, nothing is sent") {
        hw.parse_objects(nlohmann::json::array({"configfile", "filament_hub"}));
        helper.set_discovery(hw);
        CHECK_FALSE(helper.reset_available());
        CHECK_FALSE(helper.recover_available());
        CHECK(helper.reset().result == AmsResult::NOT_SUPPORTED);
        CHECK(helper.recover().result == AmsResult::NOT_SUPPORTED);
        CHECK(helper.captured_gcodes.empty());
    }
    SECTION("a community ace object keeps both") {
        hw.parse_objects(nlohmann::json::array({"configfile", "ace"}));
        helper.set_discovery(hw);
        CHECK(helper.reset_available());
        CHECK(helper.recover_available());
        REQUIRE(helper.reset().success());
        CHECK(helper.captured_gcodes == std::vector<std::string>{"ACE_RESET"});
    }
}

// unload_filament() with an index no slot has is refused before any backend
// runs, on the backends whose own unload never reads the index (Happy Hare,
// ACE) or reads it only to fall back on the loaded lane (AFC, OpenAMS). Each
// valid index still sends exactly the command it did.

using nlohmann::json;

TEST_CASE("ACE unload refuses a slot it does not have and sends nothing",
          "[ams][ace][unload_slot_guard]") {
    AmsBackendAceTestHelper helper;
    helper.test_parse_info_response(json{{"slot_count", 4}});
    helper.set_running(true);

    SECTION("slot 4 of four") {
        CHECK(helper.unload_filament(4).result == AmsResult::INVALID_SLOT);
        CHECK(helper.captured_gcodes.empty());
        CHECK(helper.get_test_system_info().action == AmsAction::IDLE);
    }
    SECTION("a valid slot still sends the unload") {
        REQUIRE(helper.unload_filament(1).success());
        CHECK(helper.captured_gcodes == std::vector<std::string>{"ACE_CHANGE_TOOL TOOL=-1"});
    }
    SECTION("the active-head sentinel still sends the unload") {
        REQUIRE(helper.unload_active_filament().success());
        CHECK(helper.captured_gcodes == std::vector<std::string>{"ACE_CHANGE_TOOL TOOL=-1"});
    }
}

TEST_CASE_METHOD(HelixTestFixture,
                 "OpenAMS unload refuses a slot it does not have instead of the loaded lane",
                 "[ams][openams][unload_slot_guard]") {
    using namespace openams_json;
    helix::test::OpenAmsHarness backend;
    json m = manager(json::array({lane("loaded", "T1", 2), lane("loaded", "T2", 3)}));
    m["lanes"][1]["id"] = "fps1";
    backend.feed(m);

    SECTION("slot 4 of four") {
        CHECK(backend.unload_filament(4).result == AmsResult::INVALID_SLOT);
        CHECK(backend.operations.empty());
    }
    SECTION("a valid slot still unloads its lane") {
        REQUIRE(backend.unload_filament(3).success());
        CHECK(backend.operations == std::vector<std::string>{"OPENAMS_UNLOAD FPS=fps1"});
    }
}

// The AMS sidebar's Load button while bypass is engaged: it loads the bypass
// spool, as the bypass spool's own Load does, instead of asking which lane.

using helix::AmsState;

namespace {

struct BypassLoadSidebarFixture : public XMLTestFixture {
    BypassLoadSidebarFixture() {
        auto owned = std::make_unique<helix::AmsBackendMock>(4);
        owned->set_operation_delay(0);
        REQUIRE(owned->start().success());
        backend_ = owned.get();
        AmsState::instance().set_backend(std::move(owned));
        AmsState::instance().init_subjects(true);
        AmsState::instance().sync_from_backend();

        // A printer with a LOAD_FILAMENT macro, where the external spool's load goes.
        get_printer_state().set_klippy_state_sync(helix::KlippyState::READY);
        state().set_klippy_state_sync(helix::KlippyState::READY);
        helix::PrinterDiscovery hardware;
        hardware.parse_objects(nlohmann::json{"extruder", "gcode_macro LOAD_FILAMENT"});
        StandardMacros::instance().reset();
        StandardMacros::instance().init(hardware);
        // A macro known to take no parameters runs without a prompt.
        helix::MacroParamCache::instance().populate_from_configfile(
            nlohmann::json{{"gcode_macro LOAD_FILAMENT", {{"gcode", "G1 E50 F300"}}}},
            {"LOAD_FILAMENT"});
        client_.clear_gcode_script_history();

        helix::test::register_ams_sidebar_xml();
        panel_ = lv_obj_create(test_screen());
        const char* attrs[] = {"name", "ams_operation_sidebar", nullptr};
        REQUIRE(lv_xml_create(panel_, "ams_sidebar", attrs) != nullptr);
        // As a panel attaches it: set up, with its observers.
        sidebar_ = helix::ui::AmsOperationSidebar::attach(state(), panel_);
        REQUIRE(sidebar_ != nullptr);
    }

    ~BypassLoadSidebarFixture() override {
        sidebar_.reset();
        if (panel_ && helix::test::widget_in_tree(panel_)) {
            lv_obj_delete(panel_);
        }
        helix::ui::UpdateQueue::instance().drain();
        AmsState::instance().set_backend(nullptr);
        StandardMacros::instance().reset();
        helix::MacroParamCache::instance().clear();
    }

    /// Whether a LOAD_FILAMENT call went out.
    bool sent_load_macro() const {
        for (const auto& script : client_.gcode_script_history())
            if (script.rfind("LOAD_FILAMENT", 0) == 0)
                return true;
        return false;
    }

    /// The head picker, wherever the modal stack put it.
    static lv_obj_t* head_picker() {
        for (lv_obj_t* layer : {lv_screen_active(), lv_layer_top()}) {
            if (lv_obj_t* modal = lv_obj_find_by_name(layer, "batch_filament_modal")) {
                return modal;
            }
        }
        return nullptr;
    }

    /// The Load button the sidebar shows, once its gating has caught up with the backend.
    lv_obj_t* load_button() {
        AmsState::instance().sync_from_backend();
        process_lvgl(20);
        helix::ui::UpdateQueue::instance().drain();
        // A Load that opens no chooser reads "Load" without the ellipsis.
        lv_obj_t* picker_load = lv_obj_find_by_name(panel_, "btn_load");
        lv_obj_t* direct_load = lv_obj_find_by_name(panel_, "btn_load_bypass");
        REQUIRE(picker_load != nullptr);
        REQUIRE(direct_load != nullptr);
        const bool direct = !lv_obj_is_hidden(direct_load);
        CHECK(lv_obj_is_hidden(picker_load) == direct);
        return direct ? direct_load : picker_load;
    }

    /// A user's tap, which an enabled button only takes.
    void tap_load() {
        lv_obj_t* load = load_button();
        REQUIRE_FALSE(lv_obj_has_state(load, LV_STATE_DISABLED));
        lv_obj_send_event(load, LV_EVENT_CLICKED, nullptr);
        process_lvgl(20);
    }

    MoonrakerClientMock client_{MoonrakerClientMock::PrinterType::VORON_24};
    MoonrakerAPI api_{client_, get_printer_state()};
    ScopedMoonrakerApi scoped_api_{&api_};
    helix::AmsBackendMock* backend_ = nullptr;
    std::unique_ptr<helix::ui::AmsOperationSidebar> sidebar_;
    lv_obj_t* panel_ = nullptr;
};

} // namespace

TEST_CASE_METHOD(BypassLoadSidebarFixture, "Sidebar Load asks which lane unless bypass is engaged",
                 "[ams][bypass][sidebar]") {
    // Bypass needs an empty head.
    if (backend_->unload_active_filament().success()) {
        backend_->wait_for_operation_thread();
    }
    REQUIRE(backend_->enable_bypass().success());
    SECTION("bypass on, nothing fed and the assigned lane empty: Load loads the bypass spool") {
        backend_->set_filament_loaded_for_testing(false);
        backend_->force_slot_cleared(0);
        tap_load();
        helix::ui::UpdateQueue::instance().drain();
        CHECK(head_picker() == nullptr);
        // The external spool's load ran: the printer's load macro went out.
        CHECK(sent_load_macro());
    }
    SECTION("bypass on during a print: Load greys on the bypass spool's own gating") {
        backend_->set_filament_loaded_for_testing(false);
        state().update_from_status(nlohmann::json{{"print_stats", {{"state", "printing"}}}});
        lv_obj_t* load = load_button();
        // The bypass spool's menu answers the same.
        REQUIRE(helix::ui::read_external_spool_gating(backend_,
                                                      state().print_state().get_print_lifecycle())
                    .load_disabled);
        CHECK(lv_obj_has_state(load, LV_STATE_DISABLED));
        state().update_from_status(nlohmann::json{{"print_stats", {{"state", "standby"}}}});
    }
    SECTION("bypass off: the head picker opens") {
        REQUIRE(backend_->disable_bypass().success());
        REQUIRE_FALSE(backend_->is_bypass_active());
        tap_load();
        CHECK(head_picker() != nullptr);
    }
}

TEST_CASE_METHOD(BypassLoadSidebarFixture,
                 "Sidebar Load loads the selected gate on a selector system with nothing loaded",
                 "[ams][sidebar][direct_load]") {
    // The mock stands in for Happy Hare, whose user selects a gate to say what Load loads.
    REQUIRE(backend_->supports_gate_select());
    if (backend_->unload_active_filament().success()) {
        backend_->wait_for_operation_thread();
    }
    backend_->set_filament_loaded_for_testing(false);

    SECTION("a gate selected: Load names it and loads it with no picker") {
        REQUIRE(backend_->select_slot(2).success());
        load_button();
        lv_subject_t* label = lv_xml_get_subject(nullptr, "ams_sidebar_load_direct_text");
        REQUIRE(label != nullptr);
        CHECK(std::string(lv_subject_get_string(label)).find('2') != std::string::npos);
        tap_load();
        helix::ui::UpdateQueue::instance().drain();
        CHECK(head_picker() == nullptr);
        backend_->wait_for_operation_thread();
        const auto info = backend_->get_system_info();
        CHECK(info.current_slot == 2);
        CHECK(info.filament_loaded);
    }
    SECTION("no gate selected: the head picker opens") {
        REQUIRE(backend_->get_system_info().current_slot < 0);
        tap_load();
        CHECK(head_picker() != nullptr);
    }
}
