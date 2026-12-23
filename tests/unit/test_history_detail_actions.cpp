// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_modal.h"
#include "ui_nav.h"
#include "ui_nav_manager.h"
#include "ui_panel_base.h"
#include "ui_panel_history_list.h"

#include "../fake_moonraker_client.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/history_list_panel_test_access.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/print_history_manager_test_access.h"
#include "../test_helpers/scoped_env.h"
#include "app_globals.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "filament_accounting.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix_plugin_features.h"
#include "moonraker_api.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "print_history_manager.h"
#include "print_job_ref.h"
#include "printer_plugin_status_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "scope_exit.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

// The history list is still there when its detail overlay closes
//
// Opening a job's detail covers the list, and NavigationManager deactivates the
// list for it. Back from the detail reactivates the same list: the rows, the
// scroll position and the filters the user left must all be on screen.

using helix::HistoryScope;
using ManagerAccess = helix::PrintHistoryManagerTestAccess;
using ListAccess = helix::ui::HistoryListPanelTestAccess;

namespace {

std::vector<PrintHistoryJob> jobs_newest_first(int count) {
    std::vector<PrintHistoryJob> out;
    for (int i = 0; i < count; ++i) {
        PrintHistoryJob j;
        j.job_id = "id" + std::to_string(i);
        j.filename = "part" + std::to_string(i) + ".gcode";
        j.status = PrintJobStatus::COMPLETED;
        j.start_time = 1'000'000'000.0 - i * 3600.0;
        out.push_back(j);
    }
    return out;
}

int visible_rows(lv_obj_t* rows) {
    int n = 0;
    for (uint32_t i = 0; i < lv_obj_get_child_count(rows); ++i) {
        lv_obj_t* child = lv_obj_get_child(rows, static_cast<int32_t>(i));
        const char* name = lv_obj_get_name(child);
        if (name && std::strcmp(name, "history_row") == 0 && !lv_obj_is_hidden(child)) {
            ++n;
        }
    }
    return n;
}

class DetailReturnFixture : public LVGLUITestFixture {
  public:
    DetailReturnFixture() : manager(nullptr, nullptr) {
        ManagerAccess::set_loaded_jobs(manager, jobs_newest_first(40), HistoryScope::COMPLETE, 40);
        panel.init_subjects();
        content = lv_obj_create(test_screen());
        lv_obj_set_size(content, 400, 300);
        rows = lv_obj_create(content);
        lv_obj_set_width(rows, LV_PCT(100));
        lv_obj_set_height(rows, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(rows, LV_FLEX_FLOW_COLUMN);
        ListAccess::set_list_containers(panel, content, rows);
        ListAccess::set_history_manager(panel, &manager);

        // A fresh open from the dashboard, as show() runs it.
        ListAccess::before_show(panel);
        panel.on_activate();
        lv_obj_update_layout(content);
    }

    ~DetailReturnFixture() override {
        panel.on_deactivate(DeactivateReason::Shutdown);
        ListAccess::set_history_manager(panel, nullptr);
        lv_obj_delete(content);
    }

    /// What a row tap and NavigationManager's push of the detail do to the list.
    void open_detail() {
        ListAccess::set_detail_overlay_open(panel, true);
        panel.on_deactivate(DeactivateReason::NavigateAway);
    }

    PrintHistoryManager manager;
    HistoryListPanel panel;
    lv_obj_t* content = nullptr;
    lv_obj_t* rows = nullptr;
};

} // namespace

TEST_CASE_METHOD(DetailReturnFixture, "back from a history detail shows the list where it was",
                 "[history][detail_return]") {
    REQUIRE(visible_rows(rows) > 0);
    lv_obj_scroll_to_y(content, 200, LV_ANIM_OFF);
    lv_obj_update_layout(content);
    const int32_t reading_at = lv_obj_get_scroll_y(content);
    REQUIRE(reading_at > 0);

    open_detail();
    panel.on_activate();
    lv_obj_update_layout(content);

    CHECK(visible_rows(rows) > 0);
    CHECK(lv_obj_get_scroll_y(content) == reading_at);
    CHECK(ListAccess::filtered_jobs(panel).size() == 40);

    // A job finishes while the user reads the detail.
    open_detail();
    ManagerAccess::set_loaded_jobs(manager, jobs_newest_first(41), HistoryScope::COMPLETE, 41);
    REQUIRE(ListAccess::filtered_jobs(panel).size() == 40);
    panel.on_activate();
    lv_obj_update_layout(content);

    CHECK(ListAccess::filtered_jobs(panel).size() == 41);
    CHECK(visible_rows(rows) > 0);
}

// Scrolling to the bottom pages older jobs into the shared cache, and the list
// repopulates under a user who is waiting there.
TEST_CASE_METHOD(DetailReturnFixture, "a history refresh from the shared cache keeps the scroll",
                 "[history][paging]") {
    lv_obj_scroll_to_y(content, lv_obj_get_scroll_bottom(content), LV_ANIM_OFF);
    lv_obj_update_layout(content);
    const int32_t reading_at = lv_obj_get_scroll_y(content);
    REQUIRE(reading_at > 0);

    ManagerAccess::set_loaded_jobs(manager, jobs_newest_first(90), HistoryScope::COMPLETE, 90);
    ListAccess::refresh_from_manager(panel);
    lv_obj_update_layout(content);

    CHECK(lv_obj_get_scroll_y(content) == reading_at);
}

TEST_CASE_METHOD(DetailReturnFixture,
                 "a list closed under its detail opens populated from the dashboard",
                 "[history][detail_return]") {
    // The user narrowed, re-sorted and scrolled the list before opening a detail.
    ListAccess::set_view(panel, "part", HistoryStatusFilter::COMPLETED, HistorySortColumn::DATE,
                         HistorySortDirection::ASC);
    lv_obj_update_layout(content);
    lv_obj_scroll_to_y(content, 200, LV_ANIM_OFF);
    lv_obj_update_layout(content);
    REQUIRE(lv_obj_get_scroll_y(content) > 0);
    REQUIRE(ListAccess::filtered_jobs(panel).front().job_id == "id39");

    open_detail();
    // A nav-bar switch tears the stack down with the detail still on top, so
    // the list is never activated by a Back.
    panel.on_deactivate(DeactivateReason::NavigateAway);

    ListAccess::before_show(panel);
    panel.on_activate();
    lv_obj_update_layout(content);

    // A fresh open starts from the defaults, at the top, newest first.
    CHECK(visible_rows(rows) > 0);
    CHECK(lv_obj_get_scroll_y(content) == 0);
    REQUIRE(ListAccess::filtered_jobs(panel).size() == 40);
    CHECK(ListAccess::filtered_jobs(panel).front().job_id == "id0");
}

namespace {

bool holds_job(const std::vector<PrintHistoryJob>& jobs, const std::string& job_id) {
    return std::any_of(jobs.begin(), jobs.end(),
                       [&job_id](const PrintHistoryJob& j) { return j.job_id == job_id; });
}

/// The list and its detail on the real navigation stack, with a mock printer
/// that answers server.history.delete_job, so the detail's Delete runs the
/// same go_back() and re-activation of the list that a user's tap does.
class DeleteFromDetailFixture : public LVGLUITestFixture {
  public:
    DeleteFromDetailFixture() : manager(nullptr, nullptr) {
        animations_were_enabled_ = DisplaySettingsManager::instance().get_animations_enabled();
        DisplaySettingsManager::instance().set_animations_enabled(false);

        client.connect("ws://mock/websocket", []() {}, []() {});
        api = std::make_unique<MoonrakerAPI>(client, get_printer_state());
        previous_api_ = get_moonraker_api();
        set_moonraker_api(api.get());

        ManagerAccess::set_loaded_jobs(manager, jobs_newest_first(40), HistoryScope::COMPLETE, 40);
        panel.init_subjects();

        auto& nav = NavigationManager::instance();
        home_widget_ = lv_obj_create(test_screen());
        lv_obj_t* panels[kUiPanelCount] = {nullptr};
        panels[static_cast<int>(PanelId::Home)] = home_widget_;
        nav.set_panels(panels);

        list_root_ = lv_obj_create(test_screen());
        lv_obj_set_size(list_root_, 400, 300);
        rows_ = lv_obj_create(list_root_);
        lv_obj_set_width(rows_, LV_PCT(100));
        lv_obj_set_height(rows_, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(rows_, LV_FLEX_FLOW_COLUMN);
        ListAccess::set_list_containers(panel, list_root_, rows_);
        ListAccess::set_history_manager(panel, &manager);

        detail_root_ = lv_obj_create(test_screen());
        nav.register_overlay_instance(list_root_, &panel);
        nav.register_overlay_instance(detail_root_, nullptr);
        ListAccess::before_show(panel);
        nav.push_overlay(list_root_);
        drain();
        ListAccess::set_detail_overlay_open(panel, true);
        nav.push_overlay(detail_root_);
        drain();
    }

    ~DeleteFromDetailFixture() override {
        auto& nav = NavigationManager::instance();
        nav.go_back();
        drain();
        nav.unregister_overlay_instance(list_root_);
        nav.unregister_overlay_instance(detail_root_);
        panel.on_deactivate(DeactivateReason::Shutdown);
        ListAccess::set_history_manager(panel, nullptr);
        ListAccess::set_list_containers(panel, nullptr, nullptr);
        drain();
        set_moonraker_api(previous_api_);
        api.reset();
        client.stop_temperature_simulation();
        client.disconnect();
        DisplaySettingsManager::instance().set_animations_enabled(animations_were_enabled_);
    }

    static void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    /// Select the row with `job_id`, as tapping it before opening the detail does.
    void select(const std::string& job_id) {
        std::vector<PrintHistoryJob> shown = ListAccess::filtered_jobs(panel);
        auto it = std::find_if(shown.begin(), shown.end(),
                               [&job_id](const PrintHistoryJob& j) { return j.job_id == job_id; });
        REQUIRE(it != shown.end());
        const auto index = static_cast<size_t>(it - shown.begin());
        ListAccess::select_job(panel, std::move(shown), index);
    }

    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    std::unique_ptr<MoonrakerAPI> api;
    PrintHistoryManager manager;
    HistoryListPanel panel;

  private:
    IMoonrakerAPI* previous_api_ = nullptr;
    lv_obj_t* home_widget_ = nullptr;
    lv_obj_t* list_root_ = nullptr;
    lv_obj_t* rows_ = nullptr;
    lv_obj_t* detail_root_ = nullptr;
    bool animations_were_enabled_ = true;
};

} // namespace

TEST_CASE_METHOD(DeleteFromDetailFixture,
                 "a job deleted from its detail stays gone when history changed meanwhile",
                 "[history][detail_return]") {
    // A job finishes while the user reads the detail, so Back takes the full
    // reload from the manager's cache.
    ManagerAccess::set_loaded_jobs(manager, jobs_newest_first(41), HistoryScope::COMPLETE, 41);
    select("id5");

    ListAccess::confirm_delete(panel);
    drain();

    CHECK_FALSE(holds_job(ListAccess::filtered_jobs(panel), "id5"));
    CHECK(ListAccess::filtered_jobs(panel).size() == 40);
    // Nothing that reads the manager's cache later brings it back either.
    CHECK_FALSE(holds_job(manager.get_jobs(), "id5"));
}

// The history detail Delete button asks before it destroys the record.
//
// A history record is not recoverable once server.history.delete_job runs, so
// the button raises a confirmation and only its Delete side reaches the wire.
// Cancel and a backdrop dismissal must also release the re-entry guard, or the
// next tap on the button does nothing (prestonbrown/helixscreen#1373).

using helix::ui::HistoryListPanelTestAccess;

namespace {

// "Was the record deleted?" is read off the wire rather than off a spy on our own code.
constexpr const char* kDeleteJob = "server.history.delete_job";

PrintHistoryJob job(const std::string& filename) {
    PrintHistoryJob j;
    j.job_id = "id-" + filename;
    j.filename = filename;
    j.status = PrintJobStatus::COMPLETED;
    return j;
}

class HistoryFixture : public LVGLUITestFixture {
  public:
    HistoryFixture() {
        api = std::make_unique<MoonrakerAPI>(client, get_printer_state());
        previous_api_ = get_moonraker_api();
        set_moonraker_api(api.get());
        // The delete path reaches apply_filters_and_sort(), which notifies
        // subject_filter_active_. A panel whose subjects were never initialized
        // notifies through an uninitialized observer list.
        panel.init_subjects();
    }

    ~HistoryFixture() override {
        settle();
        set_moonraker_api(previous_api_);
        api.reset();
    }

    static void settle() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    helix::test::FakeMoonrakerClient client;
    std::unique_ptr<MoonrakerAPI> api;
    HistoryListPanel panel;

  private:
    IMoonrakerAPI* previous_api_ = nullptr;
};

class HistoryDeleteFixture : public HistoryFixture {
  public:
    HistoryDeleteFixture() {
        helix::ui::modal_init_subjects();
        HistoryListPanelTestAccess::select_job(panel, {job("benchy.gcode")}, 0);
    }

    ~HistoryDeleteFixture() override {
        if (lv_obj_t* top = Modal::get_top()) {
            Modal::hide(top);
        }
    }

    static void press(lv_obj_t* dialog, const char* name) {
        lv_obj_t* button = lv_obj_find_by_name(dialog, name);
        REQUIRE(button != nullptr);
        lv_obj_send_event(button, LV_EVENT_CLICKED, nullptr);
    }
};

} // namespace

TEST_CASE_METHOD(HistoryDeleteFixture, "History delete asks before touching the record",
                 "[history][modal][1373]") {
    HistoryListPanelTestAccess::handle_delete(panel);
    settle();

    lv_obj_t* dialog = HistoryListPanelTestAccess::delete_dialog(panel);
    REQUIRE(dialog != nullptr);
    CHECK(Modal::get_top() == dialog);
    CHECK(client.rpc_count(kDeleteJob) == 0);

    // A second tap while the dialog is up must not stack another one.
    HistoryListPanelTestAccess::handle_delete(panel);
    CHECK(HistoryListPanelTestAccess::delete_dialog(panel) == dialog);

    press(dialog, "btn_primary");
    settle();

    CHECK(client.rpc_count(kDeleteJob) == 1);
    CHECK(HistoryListPanelTestAccess::delete_dialog(panel) == nullptr);
}

namespace {

// Moonraker replies arrive on the WebSocket thread, so a panel that has left the
// screen can still be handed one: a test holds `server.history.list` unanswered and
// chooses the moment it lands.
constexpr const char* kHistoryList = "server.history.list";

/// One completed job, in the shape `server.history.list` returns.
json one_job_reply() {
    json entry = json::object();
    entry["job_id"] = "000001";
    entry["filename"] = "benchy.gcode";
    entry["status"] = "completed";
    json result = json::object();
    result["count"] = 1;
    result["jobs"] = json::array({entry});
    json reply = json::object();
    reply["result"] = result;
    return reply;
}

} // namespace

TEST_CASE_METHOD(HistoryFixture, "A history reply populates only a panel still on screen",
                 "[history][lifetime][1578]") {
    const bool left = GENERATE(true, false);
    CAPTURE(left);
    panel.refresh_from_api();
    REQUIRE(HistoryListPanelTestAccess::jobs(panel).empty());

    if (left) {
        panel.on_deactivate(DeactivateReason::NavigateAway);
    }
    REQUIRE(client.reply_to_last(kHistoryList, one_job_reply()));
    settle();

    CHECK(HistoryListPanelTestAccess::jobs(panel).size() == (left ? 0 : 1));
}

// History's detail card lists the spools a job used, from the
//        HelixPrint plugin's filament_usage record.

using namespace helix;

namespace {

/// The mock printer with the plugin, its filament_usage method answering two
/// spools for any job, as the app's globals.
struct SpoolsFx : LVGLUITestFixture {
    ScopedEnv plugin_env{"HELIX_MOCK_HELIX_PLUGIN", "1"};
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    std::unique_ptr<MoonrakerAPIMock> api;
    IMoonrakerAPI* previous_api = nullptr;
    IMoonrakerClient* previous_client = nullptr;

    SpoolsFx() {
        client.connect("ws://mock/websocket", []() {}, []() {});
        api = std::make_unique<MoonrakerAPIMock>(client, get_printer_state());
        previous_api = get_moonraker_api();
        previous_client = get_moonraker_client();
        set_moonraker_api(api.get());
        set_moonraker_client(&client);
        PluginFeatureEntry entry;
        entry.version = kFilamentAccountingMinVersion;
        entry.available = true;
        entry.enabled = true;
        auto& plugin = get_printer_state().plugin_status_state();
        plugin.set_installed(true);
        plugin.set_features({{kFilamentAccountingFeature, entry}});
        drain();
    }

    ~SpoolsFx() override {
        auto& plugin = get_printer_state().plugin_status_state();
        plugin.set_features({});
        plugin.set_installed(false);
        drain();
        set_moonraker_client(previous_client);
        set_moonraker_api(previous_api);
        client.stop_temperature_simulation();
        client.disconnect();
    }

    static void drain() {
        for (int i = 0; i < 20; ++i) {
            ui::UpdateQueue::instance().drain();
        }
    }
};

} // namespace

TEST_CASE_METHOD(SpoolsFx, "history's detail card lists the spools the job used",
                 "[plugin_filament][history]") {
    PrintHistoryJob job;
    job.job_id = "00002A";
    job.filename = "a.gcode";
    job.start_time = 1700000000.0;
    job.status = PrintJobStatus::COMPLETED;

    HistoryListPanel panel;
    panel.init_subjects();
    ui::HistoryListPanelTestAccess::show_detail_overlay(panel, test_screen(), job);
    drain();
    process_lvgl(10);
    drain();

    lv_subject_t* spools = lv_xml_get_subject(nullptr, "history_detail_spools");
    REQUIRE(spools != nullptr);
    const std::string text = lv_subject_get_string(spools);
    // One line for each of the record's two spools.
    CHECK(std::count(text.begin(), text.end(), '\n') == 1);

    lv_obj_t* section = lv_obj_find_by_name(test_screen(), "spools_section");
    lv_obj_t* label = lv_obj_find_by_name(test_screen(), "spools_label");
    REQUIRE(section != nullptr);
    REQUIRE(label != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(section));
    CHECK(std::string(lv_label_get_text(label)) == text);

    // A tree deleted with its screen is created afresh on the next open.
    lv_obj_t* root = section;
    while (lv_obj_get_parent(root) != test_screen()) {
        root = lv_obj_get_parent(root);
    }
    lv_obj_delete(root);
    drain();
    ui::HistoryListPanelTestAccess::show_detail_overlay(panel, test_screen(), job);
    drain();
    CHECK(lv_obj_find_by_name(test_screen(), "spools_section") != nullptr);

    NavigationManager::instance().go_back();
    drain();
    process_lvgl(10);
}

// Reprint hands Print Select the job it was asked for, whatever the
//        navigation it triggers does to the history list.
//
// Reprint queues three go_back()s and then switches to Print Select. Anything
// that drains the UpdateQueue during that switch (a widget teardown, an overlay
// destroy) runs those pops inline, and closing the history list clears its
// search box, which re-filters and replaces filtered_jobs_. The job's filename
// has to survive that.

namespace {

// Long enough that std::string keeps it on the heap, so a read through a
// dangling job reads freed memory rather than an inline buffer.
const std::string kReprintFile = "reprint_target_with_a_name_long_enough_to_leave_sso.gcode";

PrintHistoryJob existing_job(const std::string& filename) {
    PrintHistoryJob j;
    j.job_id = "id-" + filename;
    j.filename = filename;
    j.status = PrintJobStatus::COMPLETED;
    j.exists = true;
    return j;
}

/// Print Select stand-in whose activation drains the UpdateQueue, as a panel
/// switch does whenever it tears down a widget that flushes deferred work.
class DrainingPanel : public PanelBase {
  public:
    DrainingPanel() : PanelBase(get_printer_state(), nullptr) {}

    void init_subjects() override {}
    const char* get_name() const override {
        return "DrainingPanel";
    }
    const char* get_xml_component_name() const override {
        return "draining_panel";
    }
    void on_activate() override {
        helix::ui::UpdateQueue::instance().drain();
    }
};

void forward_search_changed(lv_event_t* e) {
    auto* panel = static_cast<HistoryListPanel*>(lv_event_get_user_data(e));
    HistoryListPanelTestAccess::on_search_changed(*panel);
}

class HistoryReprintFixture : public LVGLUITestFixture {
  public:
    HistoryReprintFixture() {
        animations_were_enabled_ = DisplaySettingsManager::instance().get_animations_enabled();
        DisplaySettingsManager::instance().set_animations_enabled(false);
        // A fresh Print Select has no file list yet, so select_file_by_name()
        // records the name as the pending selection.
        StaticPanelRegistry::instance().destroy_all();

        auto& nav = NavigationManager::instance();
        home_widget_ = lv_obj_create(test_screen());
        lv_obj_t* panels[kUiPanelCount] = {nullptr};
        panels[static_cast<int>(PanelId::Home)] = home_widget_;
        nav.set_panels(panels);
        nav.register_panel_instance(PanelId::PrintSelect, &print_select_);

        panel.init_subjects();

        // Stack as the user has it: Home, the history list, its detail overlay.
        list_root_ = lv_obj_create(test_screen());
        detail_root_ = lv_obj_create(test_screen());
        nav.register_overlay_instance(list_root_, &panel);
        nav.register_overlay_instance(detail_root_, nullptr);
        nav.push_overlay(list_root_);
        drain();
        HistoryListPanelTestAccess::set_detail_overlay_open(panel, true);
        nav.push_overlay(detail_root_);
        drain();

        search_box_ = lv_textarea_create(list_root_);
        lv_obj_add_event_cb(search_box_, forward_search_changed, LV_EVENT_VALUE_CHANGED, &panel);
        HistoryListPanelTestAccess::set_search_box(panel, search_box_);
    }

    ~HistoryReprintFixture() override {
        auto& nav = NavigationManager::instance();
        nav.register_panel_instance(PanelId::PrintSelect, nullptr);
        nav.unregister_overlay_instance(list_root_);
        nav.unregister_overlay_instance(detail_root_);
        HistoryListPanelTestAccess::set_search_box(panel, nullptr);
        drain();
        StaticPanelRegistry::instance().destroy_all();
        DisplaySettingsManager::instance().set_animations_enabled(animations_were_enabled_);
    }

    static void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    HistoryListPanel panel;

  private:
    DrainingPanel print_select_;
    lv_obj_t* home_widget_ = nullptr;
    lv_obj_t* list_root_ = nullptr;
    lv_obj_t* detail_root_ = nullptr;
    lv_obj_t* search_box_ = nullptr;
    bool animations_were_enabled_ = true;
};

} // namespace

TEST_CASE_METHOD(HistoryReprintFixture,
                 "Reprint selects the job's file even when navigation re-filters the list",
                 "[history][reprint][2063]") {
    // This screen started the file on plate 4 and the history job names no
    // plate, so the reprint opens that plate (#2063).
    auto& ps = get_printer_state().print_state();
    helix::ScopeExit finish_print([]() {
        get_printer_state().update_from_status(
            nlohmann::json{{"print_stats", {{"state", "complete"}, {"filename", kReprintFile}}}});
        drain();
    });
    ps.begin_preparing(helix::PrintJobRef{kReprintFile, "", ""});
    drain();
    ps.note_start_plate(helix::PrinterPrintState::start_record_printer_id(), kReprintFile, 4);
    get_printer_state().update_from_status(
        nlohmann::json{{"print_stats", {{"state", "printing"}, {"filename", kReprintFile}}}});
    drain();

    HistoryListPanelTestAccess::set_jobs(panel,
                                         {existing_job("other.gcode"), existing_job(kReprintFile)});
    HistoryListPanelTestAccess::select_job(
        panel, {existing_job("other.gcode"), existing_job(kReprintFile)}, 1);
    const PrintHistoryJob* jobs_before = HistoryListPanelTestAccess::filtered_jobs(panel).data();

    helix::LogCapture logs;
    HistoryListPanelTestAccess::handle_reprint(panel);

    // Premise: the switch closed the list and its search reset replaced the
    // vector the selected job lived in.
    REQUIRE(HistoryListPanelTestAccess::filtered_jobs(panel).data() != jobs_before);

    CHECK(logs.has_line_with({"Set pending file selection: '" + kReprintFile + "'"}));
    CHECK(logs.has_line_with({"Navigated to file details for: " + kReprintFile + " (plate 4)"}));
    drain();
}
