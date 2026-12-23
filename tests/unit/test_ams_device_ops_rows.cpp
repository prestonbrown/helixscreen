// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_device_ops_rows.cpp
 * @brief The Device Operations overlay's rows: status line, Endless Spool,
 *        Keep Spool Info, tag links, fault recovery and the pages it opens.
 *
 * Run with: ./build/bin/helix-tests "[ams][device-ops],[ams][device_ops]"
 */

#include "ui_ams_device_operations_overlay.h"
#include "ui_ams_path_sensors_overlay.h"
#include "ui_ams_statistics_overlay.h"
#include "ui_ams_tool_map_overlay.h"
#include "ui_nav_manager.h"
#include "ui_utils.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/ams_backend_openams_fixtures.h"
#include "../test_helpers/happy_hare_test_fixtures.h"
#include "../test_helpers/registered_backend.h"
#include "ams_backend_mock.h"
#include "ams_spool_retention.h"
#include "ams_spoolman_tag_links.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "printer_capabilities_state.h"
#include "printer_state.h"
#include "settings_manager.h"

#include <lvgl/lvgl.h>

#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using namespace helix;
using helix::ui::get_ams_device_operations_overlay;

namespace {

nlohmann::json counters_frame(int blade_count) {
    return {{"save_variables",
             {{"variables",
               {{"mmu__revision", 1},
                {"mmu_statistics_swaps", {{"total_swaps", 40}}},
                {"mmu_statistics_counters",
                 {{"cutter_blade",
                   {{"count", blade_count},
                    {"limit", 4000},
                    {"warning", "Inspect/replace filament cutting blade"},
                    {"pause", false}}}}}}}}}};
}

/// A mock whose Endless Spool takes an on/off switch, recording each request.
class SwitchableEndlessMock : public AmsBackendMock {
  public:
    SwitchableEndlessMock(bool switchable, bool on) : AmsBackendMock(4) {
        set_endless_spool_supported(true);
        set_switch(switchable, on);
    }

    void set_switch(bool switchable, bool on) {
        switchable_ = switchable;
        on_ = on;
    }

    [[nodiscard]] helix::printer::EndlessSpoolCapabilities
    get_endless_spool_capabilities() const override {
        auto caps = AmsBackendMock::get_endless_spool_capabilities();
        caps.enabled = on_ ? helix::printer::EndlessSpoolEnabled::On
                           : helix::printer::EndlessSpoolEnabled::Off;
        caps.switchable = switchable_;
        return caps;
    }

    /// No device sections at all: the overlay still has its generic rows.
    [[nodiscard]] std::vector<helix::printer::DeviceSection> get_device_sections() const override {
        return {};
    }

    std::vector<bool> requests;

    void set_event_callback(EventCallback callback) override {
        listener_ = callback;
        AmsBackendMock::set_event_callback(std::move(callback));
    }

    /// What a backend reports when Klipper rejects the switch after the send.
    void report_switch_refused() {
        REQUIRE(listener_);
        listener_(AmsBackend::kEventEndlessSpoolRefused, "");
    }

  protected:
    AmsError apply_endless_spool_enabled(bool enabled) override {
        requests.push_back(enabled);
        return AmsErrorHelper::success();
    }

  private:
    EventCallback listener_;
    bool switchable_ = false;
    bool on_ = false;
};

/// A backend whose firmware keeps its own per-lane retention setting.
class FirmwareRetentionMock : public AmsBackendMock, public ISpoolRetention {
  public:
    FirmwareRetentionMock(bool owns, bool keeps, std::vector<bool>* writes)
        : AmsBackendMock(4), owns_(owns), keeps_(keeps), writes_(writes) {}
    [[nodiscard]] void* capability(TypeTag tag) override {
        if (tag == type_tag<ISpoolRetention>()) {
            return static_cast<ISpoolRetention*>(this);
        }
        return AmsBackendMock::capability(tag);
    }
    [[nodiscard]] bool firmware_owns_spool_retention() const override {
        return owns_;
    }
    [[nodiscard]] bool printer_retains_spool_info() const override {
        return keeps_;
    }
    AmsError set_firmware_spool_retention(bool keep) override {
        writes_->push_back(keep);
        keeps_ = keep;
        return AmsErrorHelper::success();
    }

  private:
    bool owns_;
    bool keeps_;
    std::vector<bool>* writes_;
};

/// A backend whose tags can name a Spoolman spool, as a stock CFS's can.
class TagNamingMock : public AmsBackendMock, public ISpoolmanTagLinks {
  public:
    TagNamingMock() : AmsBackendMock(4) {}
    [[nodiscard]] void* capability(helix::TypeTag tag) override {
        if (tag == helix::type_tag<ISpoolmanTagLinks>()) {
            return static_cast<ISpoolmanTagLinks*>(this);
        }
        return AmsBackendMock::capability(tag);
    }
    [[nodiscard]] bool tags_name_spoolman_spools() const override {
        return true;
    }
};

class DeviceOpsFixture : public LVGLUITestFixture {
  public:
    DeviceOpsFixture() {
        helix::ui::destroy_static_panels();
        helix::ui::UpdateQueue::instance().drain();
        AmsState::instance().deinit_subjects();
        SettingsManager::instance().init_subjects();
        SettingsManager::instance().set_ams_keep_spool_info_on_eject(true);
        SettingsManager::instance().set_ams_tag_links_spoolman(true);
        settle();
    }

    ~DeviceOpsFixture() override {
        NavigationManager::instance().go_back();
        settle();
        helix::ui::destroy_static_panels();
        settle();
        AmsState::instance().set_backend(nullptr);
        SettingsManager::instance().set_ams_keep_spool_info_on_eject(true);
        SettingsManager::instance().set_ams_tag_links_spoolman(true);
        get_printer_state().capabilities_state().set_spoolman_available(false);
        settle();
    }

    void settle() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
        process_lvgl(10);
    }

    void install(std::unique_ptr<AmsBackend> owned) {
        auto& ams = AmsState::instance();
        ams.set_backend(std::move(owned));
        ams.init_subjects(true);
        ams.sync_from_backend();
    }

    void show_overlay() {
        auto& overlay = get_ams_device_operations_overlay();
        overlay.init_subjects();
        overlay.show(test_screen());
        settle();
    }

    /// Start @p owned, install it, build the overlay through show(), and return it.
    template <typename Backend> Backend* show_with(std::unique_ptr<Backend> owned) {
        owned->set_operation_delay(0);
        REQUIRE(owned->start().success());
        Backend* raw = owned.get();
        install(std::move(owned));
        show_overlay();
        return raw;
    }

    static lv_obj_t* row(const char* name) {
        lv_obj_t* obj = lv_obj_find_by_name(get_ams_device_operations_overlay().get_root(), name);
        REQUIRE(obj != nullptr);
        return obj;
    }

    static lv_obj_t* toggle_of(const char* row_name) {
        lv_obj_t* sw = lv_obj_find_by_name(row(row_name), "toggle");
        REQUIRE(sw != nullptr);
        return sw;
    }

    void flip(lv_obj_t* sw, bool on) {
        if (on)
            lv_obj_add_state(sw, LV_STATE_CHECKED);
        else
            lv_obj_remove_state(sw, LV_STATE_CHECKED);
        lv_obj_send_event(sw, LV_EVENT_VALUE_CHANGED, nullptr);
        settle();
    }

    static int subject_int(const char* name) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, name);
        REQUIRE(s != nullptr);
        return lv_subject_get_int(s);
    }

    /// Runs the XML callback @p name as a tap on its row would.
    void tap(const char* name) {
        lv_event_cb_t cb = lv_xml_get_event_cb(nullptr, name);
        REQUIRE(cb != nullptr);
        cb(nullptr);
        settle();
    }
};

struct DeviceOpsHappyHareFixture : DeviceOpsFixture {
    AmsBackendHappyHareTestHelper* install_happy_hare() {
        auto owned = std::make_unique<AmsBackendHappyHareTestHelper>();
        AmsBackendHappyHareTestHelper* hh = owned.get();
        hh->initialize_test_gates(4);
        install(std::move(owned));
        show_overlay();
        return hh;
    }
};

constexpr const char* kOwnRow = "row_ams_keep_spool_info_on_eject";
constexpr const char* kFirmwareRow = "row_ams_firmware_keeps_spool_info";

} // namespace

TEST_CASE_METHOD(DeviceOpsFixture, "device ops status line is the live AMS narration",
                 "[ams][device-ops][rows]") {
    show_with(std::make_unique<SwitchableEndlessMock>(false, false));
    lv_obj_t* label = row("status_label");

    // Every action reaches the line as it happens, not on the next refresh,
    // purging included.
    AmsState::instance().set_action(AmsAction::PURGING);
    settle();
    CHECK(std::string(lv_label_get_text(label)) == lv_tr("Purging"));

    AmsState::instance().set_action_detail("Waiting for slot 2");
    settle();
    CHECK(std::string(lv_label_get_text(label)) == "Waiting for slot 2");
}

TEST_CASE_METHOD(DeviceOpsFixture, "one Endless Spool switch follows the capability",
                 "[ams][device-ops][rows][endless]") {
    auto* backend = show_with(std::make_unique<SwitchableEndlessMock>(false, true));

    // It cannot switch: no row, and a request is refused.
    CHECK(lv_obj_is_hidden(row("row_endless_spool")));
    CHECK_FALSE(backend->set_endless_spool_enabled(false).success());
    CHECK(backend->requests.empty());

    backend->set_switch(true, true);
    AmsState::instance().sync_from_backend();
    settle();
    CHECK_FALSE(lv_obj_is_hidden(row("row_endless_spool")));
    CHECK(lv_obj_has_state(toggle_of("row_endless_spool"), LV_STATE_CHECKED));

    backend->set_switch(true, false);
    AmsState::instance().sync_from_backend();
    settle();
    lv_obj_t* sw = toggle_of("row_endless_spool");
    REQUIRE_FALSE(lv_obj_has_state(sw, LV_STATE_CHECKED));
    flip(sw, true);
    CHECK(backend->requests == std::vector<bool>{true});
    REQUIRE(lv_obj_has_state(sw, LV_STATE_CHECKED));

    // A rejection Klipper reports after the send puts the switch back.
    backend->report_switch_refused();
    settle();
    CHECK_FALSE(lv_obj_has_state(sw, LV_STATE_CHECKED));
}

TEST_CASE_METHOD(DeviceOpsFixture, "device ops are offered for any backend, sections or not",
                 "[ams][device-ops][rows][entry]") {
    show_with(std::make_unique<SwitchableEndlessMock>(false, false));
    lv_subject_t* has = lv_xml_get_subject(nullptr, "ams_has_device_ops");
    REQUIRE(has != nullptr);
    CHECK(lv_subject_get_int(has) == 1);

    AmsState::instance().set_backend(nullptr);
    CHECK(lv_subject_get_int(has) == 0);
}

TEST_CASE_METHOD(DeviceOpsHappyHareFixture,
                 "device ops rows open Tool Map, Statistics and Path Sensors",
                 "[ams][device-ops][entries]") {
    install_happy_hare();
    auto& nav = NavigationManager::instance();

    tap("on_ams_tool_map_clicked");
    REQUIRE(ui::get_ams_tool_map_overlay().get_root() != nullptr);
    CHECK(nav.top_overlay() == ui::get_ams_tool_map_overlay().get_root());
    nav.go_back();
    settle();

    tap("on_ams_statistics_clicked");
    REQUIRE(ui::get_ams_statistics_overlay().get_root() != nullptr);
    CHECK(nav.top_overlay() == ui::get_ams_statistics_overlay().get_root());
    nav.go_back();
    settle();

    tap("on_ams_device_ops_path_sensors");
    REQUIRE(ui::get_ams_path_sensors_overlay().get_root() != nullptr);
    CHECK(nav.top_overlay() == ui::get_ams_path_sensors_overlay().get_root());
}

TEST_CASE_METHOD(DeviceOpsHappyHareFixture,
                 "device ops Statistics row follows the backend's counters",
                 "[ams][device-ops][entries][statistics_row]") {
    AmsBackendHappyHareTestHelper* hh = install_happy_hare();
    // The row's subjects are named for XML, whatever the backend reports.
    for (const char* name : {"ams_device_ops_can_edit_tool_map", "ams_device_ops_has_statistics",
                             "ams_device_ops_counters_over", "ams_device_ops_counters_over_text",
                             "ams_path_sensors_summary"}) {
        CAPTURE(name);
        CHECK(lv_xml_get_subject(nullptr, name) != nullptr);
    }
    CHECK(subject_int("ams_device_ops_has_statistics") == 0);

    // Statistics arrive with a blade past its limit; the next data revision shows it.
    helix::test::feed_params(*hh, counters_frame(4001));
    AmsState::instance().bump_data_revision();
    settle();
    CHECK(subject_int("ams_device_ops_has_statistics") == 1);
    CHECK(subject_int("ams_device_ops_counters_over") == 1);
    CHECK_FALSE(std::string(lv_subject_get_string(
                                lv_xml_get_subject(nullptr, "ams_device_ops_counters_over_text")))
                    .empty());

    // The blade is replaced.
    helix::test::feed_params(*hh, counters_frame(0));
    AmsState::instance().bump_data_revision();
    settle();
    CHECK(subject_int("ams_device_ops_counters_over") == 0);

    // The backend goes away: the row and the flag go with it.
    helix::test::feed_params(*hh, counters_frame(4001));
    AmsState::instance().bump_data_revision();
    settle();
    REQUIRE(subject_int("ams_device_ops_counters_over") == 1);
    REQUIRE(subject_int("ams_device_ops_can_edit_tool_map") == 1);
    AmsState::instance().set_backend(nullptr);
    get_ams_device_operations_overlay().refresh();
    CHECK(subject_int("ams_device_ops_has_statistics") == 0);
    CHECK(subject_int("ams_device_ops_counters_over") == 0);
    CHECK(subject_int("ams_device_ops_can_edit_tool_map") == 0);
}

TEST_CASE_METHOD(DeviceOpsFixture,
                 "Keep Spool Info shows and writes the firmware's setting where it owns one",
                 "[ams][device_ops][remember_spool]") {
    std::vector<bool> writes;
    show_with(std::make_unique<FirmwareRetentionMock>(true, false, &writes));

    CHECK(lv_obj_is_hidden(row(kOwnRow)));
    REQUIRE_FALSE(lv_obj_is_hidden(row(kFirmwareRow)));
    lv_obj_t* sw = toggle_of(kFirmwareRow);
    CHECK_FALSE(lv_obj_has_state(sw, LV_STATE_CHECKED)); // the firmware's value, not ours

    flip(sw, true);
    REQUIRE(writes == std::vector<bool>{true});
    CHECK(lv_obj_has_state(sw, LV_STATE_CHECKED));
    // HelixScreen's own setting is not what the switch moved.
    CHECK(SettingsManager::instance().get_ams_keep_spool_info_on_eject());

    flip(sw, false);
    CHECK(writes == std::vector<bool>{true, false});
    CHECK(SettingsManager::instance().get_ams_keep_spool_info_on_eject());
}

TEST_CASE_METHOD(DeviceOpsFixture,
                 "Keep Spool Info stays HelixScreen's setting where the firmware has none",
                 "[ams][device_ops][remember_spool]") {
    std::vector<bool> writes;
    show_with(std::make_unique<FirmwareRetentionMock>(false, false, &writes));

    CHECK(lv_obj_is_hidden(row(kFirmwareRow)));
    flip(toggle_of(kOwnRow), false);
    CHECK_FALSE(SettingsManager::instance().get_ams_keep_spool_info_on_eject());
    CHECK(writes.empty());
}

TEST_CASE_METHOD(DeviceOpsFixture,
                 "Link Spools from Tags: shown where tags name spools, toggles, hides",
                 "[ams][device_ops][tag_link]") {
    get_printer_state().capabilities_state().set_spoolman_available(true);
    show_with(std::make_unique<TagNamingMock>());
    auto& overlay = get_ams_device_operations_overlay();
    constexpr const char* kTagRow = "row_ams_tag_links_spoolman";
    CHECK(subject_int("ams_device_ops_tags_name_spools") == 1);
    CHECK_FALSE(lv_obj_is_hidden(row(kTagRow)));

    lv_obj_t* sw = toggle_of(kTagRow);
    REQUIRE(lv_obj_has_state(sw, LV_STATE_CHECKED));
    flip(sw, false);
    CHECK_FALSE(SettingsManager::instance().get_ams_tag_links_spoolman());
    flip(sw, true);
    CHECK(SettingsManager::instance().get_ams_tag_links_spoolman());

    AmsState::instance().set_backend(nullptr);
    overlay.refresh();
    settle();
    CHECK(subject_int("ams_device_ops_tags_name_spools") == 0);

    // A backend whose tags cannot name spools never gets the row.
    install(std::make_unique<AmsBackendMock>(4));
    overlay.refresh();
    settle();
    CHECK(subject_int("ams_device_ops_tags_name_spools") == 0);
    CHECK(lv_obj_is_hidden(row(kTagRow)));
}

// The backend's event syncs AmsState and bumps the revision; the overlay's observer is
// deferred once more, which settle() drains.
TEST_CASE_METHOD(DeviceOpsFixture,
                 "Device Operations enables Home and Recover when a clearable fault latches",
                 "[ams][device-ops][openams][reset_availability]") {
    using namespace openams_json;
    AmsState::instance().init_subjects(true);
    json commands = toolhead_commands();
    commands.erase("reset");
    test::RegisteredBackend<test::OpenAmsHarness> oams;
    (*oams).feed(faulted_manager(json::array(), json::array(), commands));
    settle();

    auto& overlay = ui::get_ams_device_operations_overlay();
    overlay.init_subjects();
    overlay.show(test_screen());
    overlay.refresh();
    settle();
    REQUIRE(subject_int("ams_device_ops_can_home") == 0);
    REQUIRE(subject_int("ams_device_ops_can_recover") == 0);

    (*oams).feed(
        faulted_manager(json::array({fault_entry("motor_drive_fault", "m", {"clear_fault"})}),
                        json::array(), commands));
    settle();

    CHECK(subject_int("ams_device_ops_can_home") == 1);
    CHECK(subject_int("ams_device_ops_can_recover") == 1);
}
