// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_nav_printer_badge.h"
#include "ui_printer_list_overlay.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/config_test_access.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "../test_helpers/printer_cache_registry_test_access.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "async_lifetime_guard.h"
#include "config.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "lvgl/lvgl.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_cache_registry.h"
#include "printer_name_sync.h"
#include "printer_network_state.h"
#include "printer_state.h"
#include "printer_switch_flow.h"
#include "settings_manager.h"
#include "wizard_config_paths.h"

#include <lvgl.h>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::ui;

// Add Printer and a picked printer open what they open after the Printers list closes,
//        and a tap on the active printer reaches the switch only while it is disconnected.
//
// Closing the list pops an overlay, and the pop hides every stray child of the screen. What
// the add or switch callback puts on screen must arrive after that sweep, or it is hidden as
// it opens.

namespace {

class AddPrinterFixture : public LVGLUITestFixture {
  public:
    AddPrinterFixture() {
        animations_were_enabled_ = DisplaySettingsManager::instance().get_animations_enabled();
        DisplaySettingsManager::instance().set_animations_enabled(false);

        auto& nav = NavigationManager::instance();
        lv_obj_t* panels[kUiPanelCount] = {nullptr};
        panels[static_cast<int>(PanelId::Home)] = lv_obj_create(test_screen());
        panels[static_cast<int>(PanelId::Settings)] = lv_obj_create(test_screen());
        lv_obj_set_hidden(panels[static_cast<int>(PanelId::Settings)], true);
        nav.set_panels(panels);

        list_overlay_ = lv_obj_create(test_screen());
        lv_obj_set_hidden(list_overlay_, true);
        nav.register_overlay_instance(list_overlay_, nullptr);
        nav.push_overlay(list_overlay_);
        drain();
    }

    ~AddPrinterFixture() override {
        auto& nav = NavigationManager::instance();
        nav.set_printer_callbacks(nullptr, nullptr);
        nav.unregister_overlay_instance(list_overlay_);
        drain();
        DisplaySettingsManager::instance().set_animations_enabled(animations_were_enabled_);
    }

    /// Runs queued work, then the next tick, where a switch the queue requested runs.
    static void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
        lv_timer_handler();
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    lv_obj_t* list_overlay_ = nullptr;
    bool animations_were_enabled_ = true;
};

/// The Printers list wired to a real PrinterSwitchFlow, with the connected printer printing.
class PickerSwitchFixture : public AddPrinterFixture {
  public:
    PickerSwitchFixture()
        : flow_(cfg_, async_,
                {[this] { events_.push_back("teardown"); },
                 [this] {
                     events_.push_back("rebuild");
                     return true;
                 },
                 [this] { events_.push_back("home"); }}) {
        cfg_ = Config::get_instance();
        saved_data_ = ConfigTestAccess::data(*cfg_);
        saved_active_ = ConfigTestAccess::active_printer_id(*cfg_);
        saved_read_only_ = ConfigTestAccess::read_only_mode(*cfg_);
        nlohmann::json data;
        data["config_version"] = 3;
        data["active_printer_id"] = "alpha";
        data["printers"]["alpha"]["printer_name"] = "Alpha";
        data["printers"]["beta"]["printer_name"] = "Beta";
        ConfigTestAccess::data(*cfg_) = data;
        ConfigTestAccess::active_printer_id(*cfg_) = "alpha";
        ConfigTestAccess::read_only_mode(*cfg_) = false;
        flow_.set_connected_printer_id("alpha");

        NavigationManager::instance().set_printer_callbacks(
            [this](const std::string& id) { flow_.request_switch(id); }, nullptr);
        helix::test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
        drain();
    }

    ~PickerSwitchFixture() override {
        while (lv_obj_t* top = Modal::get_top()) {
            Modal::hide(top);
            drain();
        }
        helix::test::set_wire_state(get_printer_state(), PrintJobState::STANDBY);
        drain();
        ConfigTestAccess::data(*cfg_) = saved_data_;
        ConfigTestAccess::active_printer_id(*cfg_) = saved_active_;
        ConfigTestAccess::read_only_mode(*cfg_) = saved_read_only_;
    }

    /// Picks `id` in the list and returns the confirmation, asserting it is on screen.
    lv_obj_t* pick_and_expect_confirm(const char* id) {
        helix::ui::get_printer_list_overlay().handle_switch_printer(id);
        drain();
        lv_obj_t* dialog = Modal::get_top();
        REQUIRE(dialog != nullptr);
        lv_obj_t* backdrop = ModalStack::instance().backdrop_for(dialog);
        REQUIRE(backdrop != nullptr);
        CHECK_FALSE(lv_obj_is_hidden(backdrop));
        CHECK_FALSE(lv_obj_is_hidden(dialog));
        return dialog;
    }

    static void click(lv_obj_t* dialog, const char* name) {
        lv_obj_t* btn = lv_obj_find_by_name(dialog, name);
        REQUIRE(btn != nullptr);
        lv_obj_send_event(btn, LV_EVENT_CLICKED, nullptr);
        drain();
    }

    Config* cfg_ = nullptr;
    AsyncLifetimeGuard async_;
    std::vector<std::string> events_;
    PrinterSwitchFlow flow_;

  private:
    nlohmann::json saved_data_;
    std::string saved_active_;
    bool saved_read_only_ = false;
    helix::ScopedPrinterCacheRegistry scoped_registry_;
};

const std::vector<std::string> kFullRestart = {"teardown", "rebuild", "home"};

} // namespace

TEST_CASE_METHOD(
    PickerSwitchFixture,
    "Switch flow: a confirmation hidden without a dismissal is closed on the next pick",
    "[multi-printer][switch_flow]") {
    const bool still_printing = GENERATE(true, false);
    CAPTURE(still_printing);
    lv_obj_t* dialog = pick_and_expect_confirm("beta");
    lv_obj_set_hidden(ModalStack::instance().backdrop_for(dialog), true);
    if (!still_printing) {
        helix::test::set_wire_state(get_printer_state(), PrintJobState::STANDBY);
        drain();
    }

    flow_.request_switch("beta");
    drain();

    CHECK(ModalStack::instance().backdrop_for(dialog) == nullptr);
    if (still_printing) {
        lv_obj_t* fresh = Modal::get_top();
        REQUIRE(fresh != nullptr);
        CHECK(fresh != dialog);
    } else {
        // Idle now, so the pick switches without asking and opens nothing new.
        CHECK(ModalStack::instance().empty());
        CHECK(events_ == kFullRestart);
    }
}

TEST_CASE_METHOD(PickerSwitchFixture,
                 "Switch flow: a late dismissal of one confirmation does not unblock the next",
                 "[multi-printer][switch_flow]") {
    lv_obj_t* first = pick_and_expect_confirm("beta");

    // Dismissed and picked again before the dismissal's deferred work runs.
    Modal::hide(first, ModalCloseReason::BackdropTap);
    flow_.request_switch("beta");
    lv_obj_t* second = Modal::get_top();
    REQUIRE(second != nullptr);
    REQUIRE(second != first);
    drain();

    flow_.request_switch("beta");
    drain();
    CHECK(Modal::get_top() == second);
    CHECK(events_.empty());
}

// The Printers list shows a connection dot only where the state is known: the
//        connected printer's row, colored by its live connection state.

namespace {

class ConnectionDotFixture : public XMLTestFixture {
  public:
    ConnectionDotFixture() {
        REQUIRE(register_component("printer_list_item"));
        REQUIRE(register_component("printer_list_overlay"));

        cfg_ = helix::Config::get_instance();
        saved_data_ = helix::ConfigTestAccess::data(*cfg_);
        saved_active_ = helix::ConfigTestAccess::active_printer_id(*cfg_);
        nlohmann::json data;
        data["config_version"] = 3;
        data["active_printer_id"] = "alpha";
        data["printers"]["alpha"]["printer_name"] = "Alpha";
        data["printers"]["beta"]["printer_name"] = "Beta";
        helix::ConfigTestAccess::data(*cfg_) = data;
        helix::ConfigTestAccess::active_printer_id(*cfg_) = "alpha";
        get_printer_state().init_subjects(false);
    }

    ~ConnectionDotFixture() override {
        helix::ui::UpdateQueue::instance().drain_until_empty();
        helix::ConfigTestAccess::data(*cfg_) = saved_data_;
        helix::ConfigTestAccess::active_printer_id(*cfg_) = saved_active_;
    }

    static lv_obj_t* dot_of(lv_obj_t* root, const char* printer_id) {
        lv_obj_t* row = lv_obj_find_by_name(root, printer_id);
        REQUIRE(row != nullptr);
        lv_obj_t* dot = lv_obj_find_by_name(row, "connection_dot");
        REQUIRE(dot != nullptr);
        return dot;
    }

    helix::Config* cfg_ = nullptr;

  private:
    nlohmann::json saved_data_;
    std::string saved_active_;
};

} // namespace

TEST_CASE_METHOD(ConnectionDotFixture,
                 "Printers list: only the connected printer's row has a dot, in its live color",
                 "[multi-printer][printer_list]") {
    // A printer added by address has no name until it connects.
    helix::ConfigTestAccess::data(*cfg_)["printers"]["printer-2"]["moonraker_host"] = "10.0.0.9";
    helix::ui::PrinterListOverlay overlay;
    lv_obj_t* root = overlay.create(test_screen());
    REQUIRE(root != nullptr);
    overlay.on_activate();
    helix::ui::UpdateQueue::instance().drain_until_empty();

    lv_obj_t* alpha_dot = dot_of(root, "alpha");
    CHECK_FALSE(lv_obj_is_hidden(alpha_dot));
    CHECK(lv_obj_is_hidden(dot_of(root, "beta")));

    // The active row alone shows its check; with several printers each offers Delete.
    auto part_hidden = [&](const char* printer_id, const char* name) {
        lv_obj_t* part = lv_obj_find_by_name(lv_obj_find_by_name(root, printer_id), name);
        REQUIRE(part != nullptr);
        return lv_obj_is_hidden(part);
    };
    CHECK_FALSE(part_hidden("alpha", "active_check"));
    CHECK(part_hidden("beta", "active_check"));
    CHECK_FALSE(part_hidden("alpha", "delete_btn"));
    CHECK_FALSE(part_hidden("beta", "delete_btn"));
    const auto name_of = [&](const char* printer_id) {
        lv_obj_t* row = lv_obj_find_by_name(root, printer_id);
        lv_obj_t* name = lv_obj_find_by_name(row, "printer_name");
        REQUIRE(name != nullptr);
        return std::string(lv_label_get_text(name));
    };
    CHECK(name_of("beta") == "Beta");
    CHECK(name_of("printer-2") == "10.0.0.9"); // its host, never its id

    lv_subject_t* state =
        get_printer_state().network_state().get_printer_connection_state_subject();
    lv_subject_set_int(state, 0);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(lv_color_eq(lv_obj_get_style_bg_color(alpha_dot, LV_PART_MAIN),
                      helix::ui::connection_dot_color(0)));

    lv_subject_set_int(state, 2);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(lv_color_eq(lv_obj_get_style_bg_color(alpha_dot, LV_PART_MAIN),
                      helix::ui::connection_dot_color(2)));
}

// A repopulation clears and rebuilds the rows inside the overlay's own call; queued
// work, such as the go_back a row click schedules, waits for the next tick instead of
// running under it, where it could free the overlay mid-populate.
TEST_CASE_METHOD(ConnectionDotFixture, "Printers list: repopulating runs no queued callback",
                 "[multi-printer][printer_list][drain_reentrancy]") {
    auto overlay = std::make_unique<helix::ui::PrinterListOverlay>();
    lv_obj_t* root = overlay->create(test_screen());
    REQUIRE(root != nullptr);

    bool ran = false;
    helix::ui::UpdateQueue::instance().queue("test::free_printer_list", [&ran, &overlay]() {
        ran = true;
        overlay.reset();
    });
    overlay->on_activate();
    REQUIRE_FALSE(ran);
    CHECK(lv_obj_find_by_name(root, "alpha") != nullptr);
    CHECK(lv_obj_find_by_name(root, "beta") != nullptr);

    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(ran);
    CHECK(overlay == nullptr);
}

TEST_CASE_METHOD(ConnectionDotFixture, "Printers list: the Start on Printers row sets the setting",
                 "[multi-printer][printer_list][printer-dashboard]") {
    auto& settings = SettingsManager::instance();
    const bool saved = settings.get_start_on_dashboard();
    settings.set_start_on_dashboard(false);
    helix::ui::PrinterListOverlay overlay;
    overlay.register_callbacks();
    lv_obj_t* root = overlay.create(test_screen());
    REQUIRE(root != nullptr);
    lv_obj_t* toggle =
        lv_obj_find_by_name(lv_obj_find_by_name(root, "row_start_on_dashboard"), "toggle");
    REQUIRE(toggle != nullptr);

    lv_obj_add_state(toggle, LV_STATE_CHECKED);
    lv_obj_send_event(toggle, LV_EVENT_VALUE_CHANGED, nullptr);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(settings.get_start_on_dashboard());

    settings.set_start_on_dashboard(saved);
}

// Test Fixture

class PrinterNameSyncFixture {
  public:
    PrinterNameSyncFixture() : client_(MoonrakerClientMock::PrinterType::VORON_24) {
        lv_init_safe();
        state_.init_subjects(false);
        api_ = std::make_unique<MoonrakerAPIMock>(client_, state_);

        // Ensure Config singleton exists and clear printer name before each test
        config_ = Config::get_instance();
        clear_name();
    }

    ~PrinterNameSyncFixture() {
        // Drain any remaining callbacks to avoid cross-test pollution
        UpdateQueue::instance().drain_until_empty();
        clear_name();
    }

    void clear_name() {
        if (config_) {
            config_->set<std::string>(config_->df() + wizard::PRINTER_NAME, "");
        }
    }

    std::string get_name() {
        if (!config_)
            return "";
        return config_->get<std::string>(config_->df() + wizard::PRINTER_NAME, "");
    }

    void drain() {
        UpdateQueue::instance().drain_until_empty();
    }

  protected:
    MoonrakerClientMock client_;
    PrinterState state_;
    std::unique_ptr<MoonrakerAPIMock> api_;
    Config* config_ = nullptr;
};

// Tests

TEST_CASE_METHOD(PrinterNameSyncFixture,
                 "resolve: saved name, then Mainsail, then Fluidd, then hostname", "[name-sync]") {
    struct Row {
        const char* name;
        const char* saved;
        const char* mainsail; ///< nullptr: the key is absent
        const char* fluidd;
        const char* hostname;
        bool has_api;
        const char* expected;
    };
    const Row rows[] = {
        {"a saved name wins", "My Local Printer", "Unused", nullptr, "h.local", true,
         "My Local Printer"},
        {"Mainsail", "", "Mainsail Printer", nullptr, "h.local", true, "Mainsail Printer"},
        {"Fluidd", "", nullptr, "Fluidd Printer", "h.local", true, "Fluidd Printer"},
        {"an empty Mainsail name falls through", "", "", "Workshop Printer", "h.local", true,
         "Workshop Printer"},
        {"hostname", "", nullptr, nullptr, "printer-hostname", true, "printer-hostname"},
        {"nothing", "", nullptr, nullptr, "", true, ""},
        {"'unknown' is no hostname", "", nullptr, nullptr, "unknown", true, ""},
        {"no API: hostname", "", nullptr, nullptr, "my-printer", false, "my-printer"},
        {"no API, 'unknown'", "", nullptr, nullptr, "unknown", false, ""},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
        MoonrakerAPIMock api(client, state_);
        config_->set<std::string>(config_->df() + wizard::PRINTER_NAME, row.saved);
        if (row.mainsail) {
            client.mock_db_set("mainsail", "general.printername", std::string(row.mainsail));
        }
        if (row.fluidd) {
            client.mock_db_set("fluidd", "general.instanceName", std::string(row.fluidd));
        }

        PrinterNameSync::resolve(row.has_api ? &api : nullptr, row.hostname);
        drain();

        CHECK(get_name() == row.expected);
    }
}

TEST_CASE_METHOD(PrinterNameSyncFixture,
                 "resolve: a name that lands after a switch goes to the printer it was asked for",
                 "[name-sync][multi-printer]") {
    const nlohmann::json saved_data = ConfigTestAccess::data(*config_);
    const std::string saved_active = ConfigTestAccess::active_printer_id(*config_);
    config_->add_printer("name-a", nlohmann::json::object());
    config_->add_printer("name-b", nlohmann::json::object());
    REQUIRE(config_->set_active_printer("name-a"));
    get_printer_state().init_subjects(false);

    client_.mock_db_set("mainsail", "general.printername", std::string("Printer A"));
    PrinterNameSync::resolve(api_.get(), "a.local");

    // The switch lands before the queued name does.
    REQUIRE(config_->set_active_printer("name-b"));
    get_printer_state().set_active_printer_name("Printer B");
    drain();

    CHECK(config_->get<std::string>("/printers/name-a/" + std::string(wizard::PRINTER_NAME), "") ==
          "Printer A");
    CHECK(config_->get<std::string>("/printers/name-b/" + std::string(wizard::PRINTER_NAME), "")
              .empty());
    CHECK(std::string(lv_subject_get_string(
              get_printer_state().get_active_printer_name_subject())) == "Printer B");

    ConfigTestAccess::data(*config_) = saved_data;
    ConfigTestAccess::active_printer_id(*config_) = saved_active;
}

TEST_CASE_METHOD(PrinterNameSyncFixture,
                 "resolve: a name that lands after its printer was deleted does not bring it back",
                 "[name-sync][multi-printer]") {
    const nlohmann::json saved_data = ConfigTestAccess::data(*config_);
    const std::string saved_active = ConfigTestAccess::active_printer_id(*config_);
    config_->add_printer("gone-a", nlohmann::json::object());
    config_->add_printer("kept-b", nlohmann::json::object());
    REQUIRE(config_->set_active_printer("gone-a"));

    client_.mock_db_set("mainsail", "general.printername", std::string("Printer A"));
    PrinterNameSync::resolve(api_.get(), "a.local");
    config_->remove_printer("gone-a");
    drain();

    CHECK_FALSE(config_->exists("/printers/gone-a"));

    ConfigTestAccess::data(*config_) = saved_data;
    ConfigTestAccess::active_printer_id(*config_) = saved_active;
}
