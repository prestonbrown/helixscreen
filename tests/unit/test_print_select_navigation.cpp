// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_nav_manager.h"
#include "ui_panel_print_select.h"
#include "ui_print_select_detail_view.h"

#include "../test_helpers/moonraker_client_test_access.h"
#include "../test_helpers/navigation_manager_test_access.h"
#include "../test_helpers/print_select_panel_fixture.h"
#include "../test_helpers/print_select_panel_test_access.h"
#include "format_utils.h"
#include "lvgl.h"
#include "moonraker_client_mock.h"

#include <ctime>
#include <string>
#include <utility>

#include "../catch_amalgamated.hpp"

using namespace helix;

// The panel's notify_filelist_changed handler must parse source_item.
//
// Moonraker builds the notification's `item` from a move's destination and
// attaches the origin as `source_item`, so a gcode moved out of the gcodes
// root reports item.root == "config" with source_item.root == "gcodes". These
// cases pin the wiring - the
// registered callback must parse source_item and refresh, while a change
// confined to foreign roots must not re-fetch. They also pin the parse against
// payload shapes Moonraker is free to send: a null field or a payload that is
// not an object must still reach the filter.

namespace {

/// The real notification path over the real panel. The fixture's API handoff
/// registers the handler; it parses the frame on the calling thread and
/// marshals the refresh to the main thread via async_call, so firing the
/// callbacks from the test thread mirrors a WebSocket delivery.
class PrintSelectFilelistFixture : public PrintSelectPanelFixture {
  public:
    PrintSelectFilelistFixture()
        : PrintSelectPanelFixture(PrintSelectFilelistHandler::Registered) {}

    /// One payload wrapped in the JSON-RPC envelope the WebSocket dispatch
    /// hands to a method callback.
    static json frame(json payload) {
        return json{{"jsonrpc", "2.0"},
                    {"method", "notify_filelist_changed"},
                    {"params", json::array({std::move(payload)})}};
    }

    /// A move_file payload with caller-chosen item and source_item roots. A
    /// null source_root omits source_item entirely, the way an upload, create
    /// or delete arrives.
    static json move_frame(const std::string& item_root, const char* source_root) {
        json payload = {{"action", "move_file"},
                        {"item", {{"root", item_root}, {"path", "spare.cfg"}}}};
        if (source_root != nullptr) {
            payload["source_item"] = {{"root", source_root}, {"path", "origin.gcode"}};
        }
        return frame(std::move(payload));
    }

    void fire(const json& msg) {
        MoonrakerClientTestAccess::fire_method_callbacks(mock_client_, "notify_filelist_changed",
                                                         msg);
        drain();
    }
};

} // namespace

// A move OUT of gcodes reports a foreign item root

TEST_CASE_METHOD(PrintSelectFilelistFixture, "A move out of the gcodes root refreshes the listing",
                 "[print_select][filelist][1575]") {
    PlantedGcode file("filelist_move_out.gcode");
    REQUIRE(file.on_disk());
    panel_->refresh_files(true);
    drain();
    REQUIRE(PrintSelectPanelTestAccess::list_contains(*panel_, file.name()));

    // The move already happened on the printer's storage: only the
    // notification can tell the panel to look again. item describes the
    // destination; the gcodes origin lives in source_item.
    REQUIRE(file.remove_from_disk());
    fire(PrintSelectFilelistFixture::move_frame("config", "gcodes"));

    REQUIRE_FALSE(PrintSelectPanelTestAccess::list_contains(*panel_, file.name()));
}

TEST_CASE_METHOD(PrintSelectFilelistFixture, "Foreign-root filelist frames leave the listing alone",
                 "[print_select][filelist][1575]") {
    PlantedGcode file("filelist_move_foreign.gcode");
    REQUIRE(file.on_disk());
    panel_->refresh_files(true);
    drain();
    REQUIRE(PrintSelectPanelTestAccess::list_contains(*panel_, file.name()));
    REQUIRE(file.remove_from_disk());

    // A move within the config root, and an upload or delete there (no source_item). The
    // cached list keeps naming the removed file, which is the price of filtering.
    fire(PrintSelectFilelistFixture::move_frame("config", "config"));
    REQUIRE(PrintSelectPanelTestAccess::list_contains(*panel_, file.name()));
    fire(PrintSelectFilelistFixture::move_frame("config", nullptr));
    REQUIRE(PrintSelectPanelTestAccess::list_contains(*panel_, file.name()));

    // The callback is live: a frame naming gcodes still refreshes.
    fire(PrintSelectFilelistFixture::move_frame("config", "gcodes"));
    REQUIRE_FALSE(PrintSelectPanelTestAccess::list_contains(*panel_, file.name()));
}

// Payload shapes the parse must survive before the filter can run

// A JSON null is legal where Moonraker declares a string, and reading a field off a payload
// that is not an object throws. Either would cost the panel the frame, so both refresh.
TEST_CASE_METHOD(PrintSelectFilelistFixture,
                 "A filelist frame with null fields or payload still refreshes",
                 "[print_select][filelist][1575]") {
    const json nulls{{"action", nullptr},
                     {"item", {{"root", nullptr}, {"path", nullptr}}},
                     {"source_item", {{"root", nullptr}, {"path", nullptr}}}};
    for (const json& payload : {nulls, json(nullptr)}) {
        CAPTURE(payload.dump());
        PlantedGcode file("filelist_odd_frame.gcode");
        REQUIRE(file.on_disk());
        panel_->refresh_files(true);
        drain();
        REQUIRE(PrintSelectPanelTestAccess::list_contains(*panel_, file.name()));
        REQUIRE(file.remove_from_disk());

        fire(frame(payload));
        REQUIRE_FALSE(PrintSelectPanelTestAccess::list_contains(*panel_, file.name()));
    }
}

// A confirmed delete must never navigate away from the file list
//
// The delete-success callback always calls hide_detail_view(), and a delete
// launched by long-press never opens the detail overlay: on_file_long_pressed()
// applies the selection state and shows the confirmation modal directly. So
// hide_detail_view() has to gate on is_visible() itself, PrintSelectDetailView::
// hide()'s only guard is overlay_root_, which panel setup() creates eagerly, so
// hide() cannot tell an open overlay from one that was never pushed. Hiding one
// that was never pushed reaches go_back(), which pops panel_stack_.back(); with
// only a main panel on the stack that entry is the print-select panel itself,
// and go_back()'s empty-stack fallback then activates Home.
//
// Also pins MoonrakerClientMock's server.files.delete_file: MoonrakerFileAPI::
// delete_file sends that exact method, so nothing can drive the delete-success
// path unless the mock answers it.

// Long-press delete: the detail overlay is never pushed

TEST_CASE_METHOD(PrintSelectPanelFixture,
                 "Confirmed long-press delete with the detail view never opened stays on "
                 "print-select",
                 "[print_select][delete][navigation]") {
    PlantedGcode file("delete_guard_longpress.gcode");
    REQUIRE(file.on_disk());

    panel_->refresh_files(true);
    drain();
    REQUIRE(PrintSelectPanelTestAccess::list_contains(*panel_, file.name()));
    REQUIRE_FALSE(PrintSelectPanelTestAccess::detail_view_visible(*panel_));

    // The long-press chain minus its private trampolines: selection state,
    // confirmation modal (which does NOT need the detail view), then the
    // confirm handler's body. The detail overlay is never shown or pushed.
    panel_->set_selected_file(file.name().c_str(), "", "1h", "10 g", 0, "--", 0.2, "PLA");
    panel_->show_delete_confirmation();
    panel_->delete_file();
    drain();

    // Nothing pushed the overlay, so hide_detail_view() must not reach
    // go_back(): the only stack entry is the print-select panel itself, and
    // popping it leaves the empty-stack fallback to choose a panel, Home.
    REQUIRE(NavigationManager::instance().get_active() == PanelId::PrintSelect);
    REQUIRE(NavigationManagerTestAccess::panel_stack(NavigationManager::instance()).size() == 1);
    REQUIRE_FALSE(PrintSelectPanelTestAccess::list_contains(*panel_, file.name()));
    REQUIRE_FALSE(file.on_disk());
}

// The guard must not overcorrect: detail view open, delete from it

TEST_CASE_METHOD(PrintSelectPanelFixture,
                 "Confirmed delete from the open detail view closes it and returns to the list",
                 "[print_select][delete][navigation]") {
    PlantedGcode file("delete_guard_detail.gcode");
    panel_->refresh_files(true);
    drain();
    REQUIRE(PrintSelectPanelTestAccess::list_contains(*panel_, file.name()));

    // Open the detail view the way a file tap does, this pushes the overlay.
    REQUIRE(panel_->select_file_by_name(file.name()));
    drain();
    REQUIRE(PrintSelectPanelTestAccess::detail_view_visible(*panel_));
    REQUIRE(NavigationManagerTestAccess::panel_stack(NavigationManager::instance()).size() == 2);

    // The detail view's delete button + the modal's confirm handler.
    panel_->show_delete_confirmation();
    panel_->delete_file();
    drain();

    REQUIRE(NavigationManager::instance().get_active() == PanelId::PrintSelect);
    REQUIRE(NavigationManagerTestAccess::panel_stack(NavigationManager::instance()).size() == 1);
    REQUIRE_FALSE(PrintSelectPanelTestAccess::detail_view_visible(*panel_));
    REQUIRE_FALSE(PrintSelectPanelTestAccess::list_contains(*panel_, file.name()));
    REQUIRE_FALSE(file.on_disk());
}

// The mock: server.files.delete_file must behave like the other file methods

// Metadata rows for a file with no object height (prestonbrown/helixscreen#1713)

// A hot-reload rebuild of print-select keeps the file cards on screen
//
// PanelBase::rebuild() recreates the card/list views empty, and the next refresh
// returning the same listing skips repopulation as unchanged, so the rebuilt
// panel has to re-render the list it already holds (#1616).

namespace {

/// Cards the current print-select widget tree is showing.
int visible_cards() {
    lv_obj_t* panel = NavigationManager::instance().get_panel_widget(PanelId::PrintSelect);
    REQUIRE(panel != nullptr);
    lv_obj_t* container = lv_obj_find_by_name(panel, "card_view_container");
    REQUIRE(container != nullptr);
    int shown = 0;
    for (uint32_t i = 0; i < lv_obj_get_child_count(container); i++) {
        if (!lv_obj_is_hidden(lv_obj_get_child(container, static_cast<int32_t>(i)))) {
            shown++;
        }
    }
    return shown;
}

} // namespace

TEST_CASE_METHOD(PrintSelectPanelFixture, "A rebuilt print-select panel re-renders its file cards",
                 "[print_select][hot_reload]") {
    PlantedGcode file("rebuild_keeps_cards.gcode");

    panel_->refresh_files(true);
    drain();
    REQUIRE(PrintSelectPanelTestAccess::list_contains(*panel_, file.name()));
    REQUIRE(visible_cards() > 0);

    lv_obj_t* before = panel_obj_;
    REQUIRE(panel_->rebuild());
    drain();
    REQUIRE(NavigationManager::instance().get_panel_widget(PanelId::PrintSelect) != before);

    CHECK(visible_cards() > 0);

    // The same listing again is "unchanged" and skips repopulation; the cards
    // must already be there.
    panel_->refresh_files(true);
    drain();
    CHECK(visible_cards() > 0);
}

// A print-select panel nobody has opened issues no file traffic and builds no detail view
//
// Listing, metadata and thumbnail fetches wait for the first on_activate(). A
// programmatic selection made before the first listing lands (history reprint,
// Print Last) is held until the listing arrives.

namespace {
struct UnvisitedPrintSelectFixture : PrintSelectPanelFixture {
    UnvisitedPrintSelectFixture()
        : PrintSelectPanelFixture(PrintSelectFilelistHandler::Registered,
                                  PrintSelectVisit::Deferred) {}
};
} // namespace

TEST_CASE_METHOD(UnvisitedPrintSelectFixture,
                 "Selecting a file before the first listing opens it once the listing lands",
                 "[print_select][lazy]") {
    PlantedGcode file("lazy_select.gcode");
    REQUIRE(file.on_disk());
    drain();

    NavigationManager::instance().set_active(PanelId::PrintSelect);
    REQUIRE(panel_->select_file_by_name(file.name()));
    drain();

    REQUIRE(PrintSelectPanelTestAccess::list_contains(*panel_, file.name()));
    REQUIRE(PrintSelectPanelTestAccess::detail_view_visible(*panel_));
}

TEST_CASE_METHOD(UnvisitedPrintSelectFixture,
                 "A detail view reopened after closing still shows the no-thumbnail placeholder",
                 "[print_select][lazy]") {
    // Closing frees the overlay's widgets, and the next selection lands before
    // they are rebuilt: the placeholder has to come from the binding.
    PlantedGcode file("lazy_nothumb_reopen.gcode");
    REQUIRE(file.on_disk());
    NavigationManager::instance().set_active(PanelId::PrintSelect);
    drain();

    for (int open = 0; open < 2; ++open) {
        CAPTURE(open);
        REQUIRE(panel_->select_file_by_name(file.name()));
        drain();
        REQUIRE(PrintSelectPanelTestAccess::detail_view_visible(*panel_));
        lv_obj_t* icon = lv_obj_find_by_name(test_screen(), "detail_no_thumbnail_icon");
        REQUIRE(icon != nullptr);
        CHECK_FALSE(lv_obj_is_hidden(icon));
        // Cards carry a gradient_bg too; this is the preview's.
        lv_obj_t* preview = lv_obj_find_by_name(test_screen(), "detail_preview_clear_area");
        REQUIRE(preview != nullptr);
        lv_obj_t* gradient = lv_obj_find_by_name(preview, "gradient_bg");
        REQUIRE(gradient != nullptr);
        CHECK(lv_obj_is_hidden(gradient));

        NavigationManager::instance().go_back();
        drain();
        lv_timer_handler();
        drain();
    }
}

TEST_CASE_METHOD(UnvisitedPrintSelectFixture,
                 "Print-select builds cards only while its card view is open",
                 "[print_select][lazy]") {
    const auto* cards = PrintSelectPanelTestAccess::card_view(*panel_);
    REQUIRE(cards != nullptr);
    REQUIRE_FALSE(cards->is_prebuilding());

    NavigationManager::instance().set_active(PanelId::PrintSelect);
    CHECK(cards->is_prebuilding());
    NavigationManager::instance().set_active(PanelId::Home);
    CHECK_FALSE(cards->is_prebuilding());

    NavigationManager::instance().set_active(PanelId::PrintSelect);
    REQUIRE(cards->is_prebuilding());
    panel_->toggle_view();
    CHECK_FALSE(cards->is_prebuilding());
}
