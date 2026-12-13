// SPDX-License-Identifier: GPL-3.0-or-later

// The AMS sidebar's Load button while bypass is engaged: it loads the bypass
// spool, as the bypass spool's own Load does, instead of asking which lane.

#include "ui_ams_sidebar.h"
#include "ui_update_queue.h"

#include "../test_fixtures.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "filament_op_execute.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "macro_param_cache.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "standard_macros.h"
#include "test_helpers/ams_sidebar_xml.h"
#include "test_helpers/modal_answer.h"
#include "test_helpers/scoped_moonraker_api.h"

#include <memory>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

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
        if (panel_) {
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
        // Bypass engaged, Load opens no chooser, so it reads "Load" without the ellipsis.
        const bool bypass = backend_->is_bypass_active();
        lv_obj_t* picker_load = lv_obj_find_by_name(panel_, "btn_load");
        lv_obj_t* direct_load = lv_obj_find_by_name(panel_, "btn_load_bypass");
        REQUIRE(picker_load != nullptr);
        REQUIRE(direct_load != nullptr);
        CHECK(lv_obj_has_flag(picker_load, LV_OBJ_FLAG_HIDDEN) == bypass);
        CHECK(lv_obj_has_flag(direct_load, LV_OBJ_FLAG_HIDDEN) == !bypass);
        return bypass ? direct_load : picker_load;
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
        backend_->force_slot_status(0, helix::SlotStatus::EMPTY);
        tap_load();
        helix::ui::UpdateQueue::instance().drain();
        CHECK(head_picker() == nullptr);
        // The external spool's load ran: the printer's load macro went out.
        CHECK(sent_load_macro());
        if (head_picker() != nullptr) {
            helix::test::dismiss_top_modal();
            process_lvgl(20);
        }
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
        // Closed before the sidebar it answers to goes.
        helix::test::dismiss_top_modal();
        process_lvgl(20);
    }
}
