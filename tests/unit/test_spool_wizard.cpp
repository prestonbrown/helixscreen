// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_color_picker_view.h"
#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_spool_wizard.h"

#include "../helix_test_fixture.h"
#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/overlay_nav_scope.h"
#include "app_globals.h"
#include "core/text_io.h"
#include "core/update_queue.h"
#include "filament_database.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_state.h"
#include "scope_exit.h"
#include "spoolman_types.h"
#include "theme_manager.h"

#include <algorithm>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

// Step Navigation Tests

TEST_CASE("SpoolWizardOverlay walks its steps forward and back", "[spool_wizard]") {
    using Step = SpoolWizardOverlay::Step;
    SpoolWizardOverlay wizard;
    bool closed = false;
    wizard.set_close_callback([&closed]() { closed = true; });
    CHECK(wizard.current_step() == Step::VENDOR);
    CHECK_FALSE(wizard.can_proceed());

    // Next is refused until the step can proceed.
    wizard.navigate_next();
    CHECK(wizard.current_step() == Step::VENDOR);
    wizard.set_can_proceed(true);
    CHECK(wizard.can_proceed());
    wizard.set_can_proceed(false);
    CHECK_FALSE(wizard.can_proceed());

    // Each step it reaches starts refusing again; the last one stays put.
    for (Step next : {Step::FILAMENT, Step::SPOOL_DETAILS}) {
        wizard.set_can_proceed(true);
        wizard.navigate_next();
        CHECK(wizard.current_step() == next);
        CHECK_FALSE(wizard.can_proceed());
    }
    wizard.set_can_proceed(true);
    wizard.navigate_next();
    CHECK(wizard.current_step() == Step::SPOOL_DETAILS);

    // Back walks down without closing; Back from the first step closes.
    for (Step prev : {Step::FILAMENT, Step::VENDOR}) {
        wizard.navigate_back();
        CHECK(wizard.current_step() == prev);
        CHECK_FALSE(closed);
    }
    wizard.navigate_back();
    CHECK(closed);
    CHECK(wizard.current_step() == Step::VENDOR);
}

TEST_CASE_METHOD(LVGLUITestFixture, "SpoolWizardOverlay header follows the step",
                 "[spool_wizard]") {
    SpoolWizardOverlay wizard;
    wizard.init_subjects();
    CHECK(wizard.step_label() == "New Spool: Step 1 of 3");
    auto* root = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "spool_wizard", nullptr));
    REQUIRE(root != nullptr);
    lv_obj_t* title = lv_obj_find_by_name(root, "header_title");
    REQUIRE(title != nullptr);
    for (const char* step : {"2", "3"}) {
        wizard.set_can_proceed(true);
        wizard.navigate_next();
        const std::string expected = std::string("New Spool: Step ") + step + " of 3";
        CHECK(wizard.step_label() == expected);
        CHECK(helix::text_io::to_lower(lv_label_get_text(title)) ==
              helix::text_io::to_lower(expected));
    }
    lv_obj_delete(root);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "the new filament panel marks a missing color, stays open, and reopens clean",
                 "[spool_wizard]") {
    helix::test::OverlayNavScope nav(test_screen());
    SpoolWizardOverlay& wizard = get_global_spool_wizard();
    helix::ScopeExit teardown([&] { wizard.destroy_overlay_ui(); });
    REQUIRE(wizard.show(test_screen()));
    process_lvgl(20);
    wizard.register_callbacks();
    const auto find = [this](const char* name) { return lv_obj_find_by_name(test_screen(), name); };
    const auto open_panel = [&] {
        lv_xml_get_event_cb(nullptr, "on_wizard_show_create_filament")(nullptr);
        process_lvgl(20);
        REQUIRE(find("color_label") != nullptr);
    };
    const auto color_label_is = [&](const char* token) {
        return lv_color_eq(lv_obj_get_style_text_color(find("color_label"), LV_PART_MAIN),
                           theme_manager_get_color(token));
    };

    open_panel();
    lv_obj_send_event(find("btn_new_filament_save"), LV_EVENT_CLICKED, nullptr);
    process_lvgl(20);
    REQUIRE(find("color_label") != nullptr); // no color picked: the panel stays open
    CHECK(color_label_is("danger"));
    CHECK(wizard.all_filaments().empty());

    NavigationManager::instance().go_back();
    process_lvgl(500);
    CHECK(find("color_label") == nullptr);
    open_panel();
    CHECK(color_label_is("text_muted"));
}

namespace {

/// The wizard on screen over a navigation stack, with the mock Spoolman behind it.
struct WizardOverPanelFixture : LVGLUITestFixture {
    helix::test::OverlayNavScope nav{test_screen()};
    helix::PrinterState state;
    MoonrakerClientMock client;
    MoonrakerAPIMock api{client, state};
    SpoolWizardOverlay& wizard = get_global_spool_wizard();

    WizardOverPanelFixture() {
        set_moonraker_api(&api);
    }
    ~WizardOverPanelFixture() override {
        helix::ui::UpdateQueue::instance().drain();
        wizard.destroy_overlay_ui();
        set_moonraker_api(nullptr);
    }
    void open_wizard() {
        REQUIRE(wizard.show(test_screen()));
        wizard.register_callbacks();
    }
    void open_vendor_panel() {
        lv_xml_get_event_cb(nullptr, "on_wizard_show_create_vendor")(nullptr);
        process_lvgl(20);
    }
};

} // namespace

TEST_CASE_METHOD(WizardOverPanelFixture,
                 "the wizard opens clean after its form panel was swept away with it",
                 "[spool_wizard]") {
    open_wizard();
    process_lvgl(500);
    open_vendor_panel();
    REQUIRE(wizard.add_new_vendor("Acme Filaments", ""));

    // A navigation bar tap closes the panel and the wizard together.
    NavigationManager::instance().set_active(helix::PanelId::Controls);
    process_lvgl(500);
    wizard.destroy_overlay_ui();

    open_wizard();
    process_lvgl(500);
    const auto& vendors = wizard.all_vendors();
    CHECK(std::none_of(vendors.begin(), vendors.end(),
                       [](const auto& v) { return v.name == "Acme Filaments"; }));
}

TEST_CASE_METHOD(WizardOverPanelFixture,
                 "a vendor list requested before + New still arrives, keeping the typed vendor",
                 "[spool_wizard]") {
    open_wizard();
    process_lvgl(500);
    // The mock answers at once, but the list is applied on the next tick: the panel covers
    // the wizard first.
    wizard.load_vendors();
    REQUIRE(wizard.all_vendors().empty());
    REQUIRE(helix::ui::UpdateQueue::instance().pending_count() > 0);
    lv_xml_get_event_cb(nullptr, "on_wizard_show_create_vendor")(nullptr);
    wizard.on_deactivate(DeactivateReason::NavigateAway);
    REQUIRE(wizard.add_new_vendor("Acme Filaments", ""));
    process_lvgl(500);

    const auto& vendors = wizard.all_vendors();
    CHECK(vendors.size() > 1);
    CHECK(std::count_if(vendors.begin(), vendors.end(),
                        [](const auto& v) { return v.name == "Acme Filaments"; }) == 1);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "the new filament panel stays under its color page, takes the pick, and saves it",
                 "[spool_wizard]") {
    helix::test::OverlayNavScope nav(test_screen());
    SpoolWizardOverlay& wizard = get_global_spool_wizard();
    helix::ScopeExit teardown([&] { wizard.destroy_overlay_ui(); });
    REQUIRE(wizard.show(test_screen()));
    process_lvgl(20);
    wizard.register_callbacks();
    const auto find = [this](const char* name) { return lv_obj_find_by_name(test_screen(), name); };
    lv_xml_get_event_cb(nullptr, "on_wizard_show_create_filament")(nullptr);
    process_lvgl(20);
    REQUIRE(find("pick_color_btn") != nullptr);

    lv_obj_send_event(find("pick_color_btn"), LV_EVENT_CLICKED, nullptr);
    process_lvgl(500);
    // The panel going under the page must not close the page.
    REQUIRE(find("btn_cpp_confirm") != nullptr);
    helix::ui::ColorPickerView* picker = helix::ui::ColorPickerView::active();
    REQUIRE(picker != nullptr);
    picker->pick_cell(10);
    const uint32_t picked = picker->color();
    lv_obj_send_event(find("btn_cpp_confirm"), LV_EVENT_CLICKED, nullptr);
    process_lvgl(500);
    REQUIRE(find("btn_cpp_confirm") == nullptr);

    lv_obj_send_event(find("btn_new_filament_save"), LV_EVENT_CLICKED, nullptr);
    process_lvgl(500);
    CHECK(find("btn_new_filament_save") == nullptr);
    char hex[8];
    std::snprintf(hex, sizeof(hex), "%06X", picked);
    CHECK(wizard.selected_filament().color_hex == hex);
}

TEST_CASE("a new filament joins the wizard's list and is selected, a duplicate or incomplete one "
          "is refused",
          "[spool_wizard]") {
    SpoolWizardOverlay wizard;
    helix::ui::NewFilamentDraft draft;
    draft.material = "PLA";
    draft.name = "Jet Black";
    draft.color_hex = "000000";
    draft.nozzle_min = 190;
    draft.nozzle_max = 220;
    REQUIRE(wizard.add_new_filament(draft));
    REQUIRE(wizard.all_filaments().size() == 1);
    CHECK(wizard.selected_filament().name == "Jet Black");
    CHECK(wizard.selected_filament().server_id < 0);
    CHECK(wizard.selected_filament().nozzle_temp_max == 220);
    CHECK(wizard.can_proceed());

    draft.material = "pla";
    draft.name = "jet black";
    CHECK_FALSE(wizard.add_new_filament(draft));
    CHECK(wizard.all_filaments().size() == 1);

    draft.name = "Other";
    draft.color_hex.clear();
    CHECK_FALSE(wizard.add_new_filament(draft));
    CHECK(wizard.all_filaments().size() == 1);
    helix::ui::UpdateQueue::instance().drain();
}

// Vendor List Tests

TEST_CASE("sorted_vendors sorts case-insensitively and keeps one per name", "[spool_wizard]") {
    auto result = SpoolWizardOverlay::sorted_vendors(
        {{"Zyltech", 3, true}, {"atomic Filament", 1, true}, {"Overture", 2, true}});
    REQUIRE(result.size() == 3);
    CHECK(result[0].name == "atomic Filament");
    CHECK(result[1].name == "Overture");
    CHECK(result[2].name == "Zyltech");

    // Spoolman does not keep vendor names unique.
    result = SpoolWizardOverlay::sorted_vendors({{"polymaker", 1, true}, {"Polymaker", 2, true}});
    REQUIRE(result.size() == 1);
    CHECK(result[0].server_id == 2);
    CHECK(SpoolWizardOverlay::sorted_vendors({}).empty());
}

TEST_CASE("filter_vendor_list matches a case-insensitive substring", "[spool_wizard]") {
    const std::vector<SpoolWizardOverlay::VendorEntry> vendors = {
        {"Polymaker", 5, true}, {"Hatchbox", 10, true}, {"PolyTerra", -1, false}};
    CHECK(SpoolWizardOverlay::filter_vendor_list(vendors, "").size() == 3);
    auto filtered = SpoolWizardOverlay::filter_vendor_list(vendors, "poly");
    REQUIRE(filtered.size() == 2);
    CHECK(filtered[0].name == "Polymaker");
    CHECK(filtered[1].name == "PolyTerra");
    CHECK(SpoolWizardOverlay::filter_vendor_list(vendors, "xyz").empty());
}

// Filament creation payload

TEST_CASE("SpoolWizardOverlay ignores a pick past an empty list", "[spool_wizard]") {
    SpoolWizardOverlay wizard;
    wizard.select_vendor(0);
    CHECK_FALSE(wizard.can_proceed());
    wizard.set_can_proceed(true);
    wizard.navigate_next();
    wizard.select_filament(0);
    CHECK_FALSE(wizard.can_proceed());
}

TEST_CASE("vendor_create_payload keeps the website Spoolman has no field for",
          "[spool_wizard][spoolman]") {
    // Spoolman's vendor has no url field and silently drops unknown keys, so
    // the website lands in the vendor's comment.
    helix::PrinterState state;
    MoonrakerClientMock client;
    MoonrakerAPIMock api(client, state);

    const nlohmann::json payload =
        SpoolWizardOverlay::vendor_create_payload("Acme", "https://acme.example");
    int vendor_id = 0;
    api.spoolman().create_spoolman_vendor(
        payload, [&](const VendorInfo& v) { vendor_id = v.id; }, nullptr);
    REQUIRE(vendor_id > 0);

    nlohmann::json served;
    client.send_jsonrpc(
        "server.spoolman.proxy", {{"request_method", "GET"}, {"path", "/v1/vendor"}},
        [&](const nlohmann::json& r) { served = r["result"]; }, [](const MoonrakerError&) {});
    const auto it = std::find_if(served.begin(), served.end(),
                                 [&](const nlohmann::json& v) { return v["id"] == vendor_id; });
    REQUIRE(it != served.end());
    CHECK((*it)["comment"] == "https://acme.example");
}

// Screensaver

TEST_CASE_METHOD(LVGLTestFixture, "a screensaver wake keeps the wizard's step and entries",
                 "[spool_wizard][suspend]") {
    SpoolWizardOverlay wizard;
    wizard.on_activate();
    REQUIRE(wizard.add_new_vendor("Polymaker", "https://polymaker.com"));
    wizard.set_can_proceed(true);
    wizard.navigate_next();
    REQUIRE(wizard.current_step() == SpoolWizardOverlay::Step::FILAMENT);

    wizard.on_deactivate(DeactivateReason::Suspended);
    wizard.on_activate();

    CHECK(wizard.current_step() == SpoolWizardOverlay::Step::FILAMENT);
    CHECK(wizard.new_vendor_name() == "Polymaker");

    // Opening the wizard again after leaving it starts fresh.
    wizard.on_deactivate(DeactivateReason::NavigateAway);
    wizard.on_activate();
    CHECK(wizard.current_step() == SpoolWizardOverlay::Step::VENDOR);
    CHECK(wizard.new_vendor_name().empty());
}

TEST_CASE_METHOD(
    LVGLUITestFixture,
    "the new vendor panel adds a vendor, refuses a duplicate, and leaves the wizard as it was",
    "[spool_wizard]") {
    helix::test::OverlayNavScope nav(test_screen());
    SpoolWizardOverlay& wizard = get_global_spool_wizard();
    helix::ScopeExit teardown([&] { wizard.destroy_overlay_ui(); });
    REQUIRE(wizard.show(test_screen()));
    process_lvgl(20);
    wizard.register_callbacks();
    const auto field = [this](const char* name) {
        return lv_obj_find_by_name(test_screen(), name);
    };
    const auto open_panel = [&] {
        lv_xml_get_event_cb(nullptr, "on_wizard_show_create_vendor")(nullptr);
        process_lvgl(20);
        REQUIRE(field("new_vendor_name") != nullptr);
    };
    const auto save = [&](const char* name, const char* url) {
        lv_textarea_set_text(field("new_vendor_name"), name);
        lv_textarea_set_text(field("new_vendor_url"), url);
        lv_obj_send_event(field("btn_new_vendor_save"), LV_EVENT_CLICKED, nullptr);
        process_lvgl(20);
    };

    open_panel();
    save("Polymaker", "https://polymaker.com");
    CHECK(field("new_vendor_name") == nullptr);
    CHECK(wizard.selected_vendor().name == "Polymaker");
    CHECK(wizard.new_vendor_url() == "https://polymaker.com");
    CHECK(wizard.can_proceed());
    // Closing the panel is not a new wizard session: the vendor is still on the list.
    REQUIRE(wizard.all_vendors().size() == 1);
    CHECK(wizard.current_step() == SpoolWizardOverlay::Step::VENDOR);

    // A name the list already holds keeps the panel open with what was typed.
    open_panel();
    save("polymaker", "https://other.example");
    REQUIRE(field("new_vendor_name") != nullptr);
    CHECK(std::string(lv_textarea_get_text(field("new_vendor_name"))) == "polymaker");
    CHECK(wizard.all_vendors().size() == 1);
}
