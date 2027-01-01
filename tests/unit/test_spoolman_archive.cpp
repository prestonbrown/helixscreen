// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#include "ui_modal.h"
#include "ui_panel_spoolman.h"
#include "ui_spoolman_setup.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/notice_capture.h"
#include "../test_helpers/overlay_nav_scope.h"
#include "../test_helpers/spoolman_panel_test_access.h"
#include "ams_state.h"
#include "ams_types.h"
#include "app_constants.h"
#include "app_globals.h"
#include "config.h"
#include "core/update_queue.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "moonraker_client_mock_spoolman.h"
#include "printer_capabilities_state.h"
#include "printer_state.h"
#include "settings_manager.h"
#include "spool_place.h"
#include "spoolman_manager.h"
#include "spoolman_types.h"
#include "test_helpers/unique_temp_dir.h"

#include <cstring>
#include <filesystem>

#include "../catch_amalgamated.hpp"

using namespace helix;
using helix::ui::SpoolmanSetup;

// SpoolmanPanel::archive_spool — the reversible sibling of delete
//
// Archiving is a PATCH ({"archived": true}), not a DELETE: the spool stays on
// the Spoolman server and the server drops it from list GETs. These tests pin
// the panel's confirm flow end to end — dialog, PATCH payload, refetch —
// against the mock's server-side spool list, mirroring what a user pressing
// Archive in the context menu produces.

namespace {

/// A Spoolman record the identity cache will accept (needs a name to be cacheable).
SpoolInfo make_spool(int id, std::string filament_name) {
    SpoolInfo spool;
    spool.id = id;
    spool.vendor = "Polymaker";
    spool.filament_name = std::move(filament_name);
    spool.material = "PLA";
    spool.color_hex = "FFB6C1";
    return spool;
}

/// Archive touches no AMS/settings stores, so this is the commit fixture below
/// reduced to the mock-API wiring the confirm
/// lambda resolves through the global — plus the modal subjects the dialog
/// needs. The panel under test is the global instance, because the confirm
/// lambda's success path refreshes THAT panel.
struct SpoolmanArchiveFixture : LVGLUITestFixture {
    MoonrakerClientMock client;
    MoonrakerAPIMock api;

    SpoolmanArchiveFixture() : api(client, get_printer_state()) {
        helix::ui::modal_init_subjects();

        // Controlled server-side state: two spools, so the refetch assertion
        // can tell "archived one removed" from "list emptied".
        auto& server = client.spoolman_mock().get_mock_spools();
        server.clear();
        server.push_back(make_spool(41, "Ambrosia Pink"));
        server.push_back(make_spool(42, "Jet Black"));

        client.set_mock_spoolman_enabled(true);
        get_printer_state().capabilities_state().set_spoolman_available(true);
        helix::ui::UpdateQueue::instance().drain();
        set_moonraker_api(&api);
    }

    ~SpoolmanArchiveFixture() override {
        // Detach the mock before member destruction, while LVGL still runs.
        set_moonraker_api(nullptr);
        get_printer_state().capabilities_state().set_spoolman_available(false);
        helix::ui::UpdateQueue::instance().drain();
    }
};

} // namespace

/// A row widget whose user_data carries the spool id, the contract
/// on_spool_row_clicked relies on.
lv_obj_t* make_spool_row(int spool_id) {
    lv_obj_t* row = lv_obj_create(lv_screen_active());
    lv_obj_set_user_data(row, reinterpret_cast<void*>(static_cast<intptr_t>(spool_id)));
    return row;
}

TEST_CASE("context menu withholds Archive from the active spool only, and titles the spool",
          "[spoolman][archive]") {
    SpoolmanArchiveFixture f;
    SpoolmanPanel& panel = get_global_spoolman_panel();
    // A refresh also learns Spoolman's currency (the mock's EUR) for the price line.
    panel.init_subjects();
    panel.refresh_spools();
    helix::ui::UpdateQueue::instance().drain();
    SpoolInfo priced = make_spool(41, "Ambrosia Pink");
    priced.price = 24.5;
    SpoolmanPanelTestAccess::seed_cached_spools(panel, {priced, make_spool(42, "")});
    SpoolmanPanelTestAccess::set_active_spool_id(panel, 41);

    // The menu's subjects outlive each show, so each spool must get its own answer
    // whichever was shown before it.
    struct Case {
        int id;
        bool archive_shown;
    };
    const Case cases[] = {{41, false}, {42, true}, {41, false}};
    for (const Case& c : cases) {
        CAPTURE(c.id);
        lv_obj_t* row = make_spool_row(c.id);
        SpoolmanPanelTestAccess::open_context_menu(panel, row);

        lv_obj_t* archive = lv_obj_find_by_name(lv_screen_active(), "btn_archive");
        REQUIRE(archive != nullptr); // the menu actually built
        CHECK(lv_obj_is_hidden(archive) == !c.archive_shown);
        lv_obj_t* header = lv_obj_find_by_name(lv_screen_active(), "spool_header");
        REQUIRE(header != nullptr);
        // Cut with dots where it is long, so only the start is compared.
        CHECK(std::string(lv_label_get_text(header)).find("Polymaker") == 0);
        lv_obj_t* detail = lv_obj_find_by_name(lv_screen_active(), "spool_detail_label");
        REQUIRE(detail != nullptr);
        CHECK(std::string(lv_label_get_text(detail)).find("#" + std::to_string(c.id)) == 0);
        // Spool 41 is priced; 42 is not and shows no price line.
        lv_obj_t* price = lv_obj_find_by_name(lv_screen_active(), "spool_price_label");
        REQUIRE(price != nullptr);
        CHECK(lv_obj_is_hidden(price) == (c.id == 42));
        if (c.id == 41)
            CHECK(std::string(lv_label_get_text(price)).find("€24.50") != std::string::npos);

        SpoolmanPanelTestAccess::hide_context_menu(panel);
        f.process_lvgl(50);
        lv_obj_delete(row);
    }
}

TEST_CASE("a spool edit leaves the list's search as it was, and a new open starts clean",
          "[spoolman][edit_modal]") {
    SpoolmanArchiveFixture f;
    helix::test::OverlayNavScope nav(f.test_screen());
    SpoolmanPanel& panel = get_global_spoolman_panel();
    panel.init_subjects();
    REQUIRE(panel.show(f.test_screen()));
    f.process_lvgl(500);

    SpoolmanPanelTestAccess::set_search(panel, "Jet");
    lv_obj_t* box = lv_obj_find_by_name(panel.get_root(), "search_box");
    REQUIRE(box != nullptr);
    lv_textarea_set_text(box, "Jet");

    SpoolmanPanelTestAccess::show_edit(panel, 42);
    f.process_lvgl(500);
    NavigationManager::instance().go_back();
    f.process_lvgl(500);
    CHECK(SpoolmanPanelTestAccess::search_query(panel) == "Jet");
    CHECK(std::string(lv_textarea_get_text(box)) == "Jet");

    panel.close();
    f.process_lvgl(500);
    REQUIRE(panel.show(f.test_screen()));
    f.process_lvgl(500);
    CHECK(SpoolmanPanelTestAccess::search_query(panel).empty());
    panel.close();
    f.process_lvgl(500);
}

TEST_CASE("the location filter shows only while a spool names a location", "[spoolman][location]") {
    SpoolmanArchiveFixture f;
    SpoolmanPanel& panel = get_global_spoolman_panel();
    panel.init_subjects();
    REQUIRE(panel.create(lv_screen_active()) != nullptr);
    lv_obj_t* filter = lv_obj_find_by_name(panel.get_panel(), "location_filter");
    REQUIRE(filter != nullptr);
    for (const char* location : {"Shelf A", ""}) {
        CAPTURE(location);
        f.client.spoolman_mock().get_mock_spools()[0].location = location;
        panel.refresh_spools();
        helix::ui::UpdateQueue::instance().drain();
        CHECK(lv_obj_is_hidden(filter) == (location[0] == '\0'));
    }
}

TEST_CASE("a queued refresh on a resurrected shell panel does nothing", "[spoolman][1402]") {
    SpoolmanArchiveFixture f;

    // A shell exactly like the one get_global_spoolman_panel() resurrects
    // after StaticPanelRegistry::destroy_all() freed the previous test's
    // panel: constructed, but init_subjects() never ran.
    SpoolmanPanel shell;

    // The recycled-heap bytes its uninitialized subject carries in the crash:
    // the type field reads as INT (ASCII '2' landed on it) while the
    // observer-list head is a pointer made of name-string bytes.
    lv_subject_t& node = SpoolmanPanelTestAccess::state_subject(shell);
    const lv_subject_t pristine = node; // SUBJECT_API_OK: a byte snapshot, not storage
    SpoolmanPanelTestAccess::poison_state_subject_as_uninitialized(shell);
    const lv_subject_t before = node; // SUBJECT_API_OK: a byte snapshot, not storage

    // The queued archive callback's refetch path: refresh_spools() on the
    // shell. Before the guard this wrote the uninitialized subject and
    // segfaulted inside lv_subject_notify (~5/16 [spoolman] runs under load);
    // it must refuse the work instead.
    SpoolmanPanelTestAccess::refresh_spools(shell);

    REQUIRE(0 == std::memcmp(&before, &node, sizeof(lv_subject_t)));
    node = pristine; // ~Subject frees this node
}

namespace {

/// ExternalSpoolCommitFixture's settings isolation (test_external_spool.cpp —
/// the S5 arm writes settings.json) plus the mock-API wiring shape of
/// CommitFixture (test_ams_state_commit_slot.cpp), plus the panel itself with
/// the global API pointer it reads. The panel is
/// constructed WITHOUT create(): the commit path under test touches no
/// widgets (update_active_indicators self-guards on an un-setup list view).
struct SpoolmanPanelCommitFixture : LVGLTestFixture {
    MoonrakerClientMock client;
    MoonrakerAPIMock api;
    SpoolmanPanel panel;
    std::string temp_dir;
    std::string config_path;

    SpoolmanPanelCommitFixture() : api(client, get_printer_state()) {
        temp_dir = helix::test::unique_temp_dir("helix_spoolman_panel_commit");
        std::filesystem::create_directories(temp_dir);
        config_path = temp_dir + "/settings.json";

        // Same cross-test contamination guard as ExternalSpoolCommitFixture:
        // Config::init() restores from backups when the config file is
        // missing, so stale backups would leak in.
        std::filesystem::remove(app_constants::update::config_backup_fallback());
        std::filesystem::remove(app_constants::update::legacy_config_backup_fallback());
        std::filesystem::remove(app_constants::update::env_backup_fallback());

        Config::get_instance()->init(config_path);

        auto& ams = AmsState::instance();
        ams.clear_backends();
        ams.deinit_subjects();
        // AmsState::init_subjects observes PrinterState's print-state subject;
        // it must exist first or the observer attaches to nothing.
        get_printer_state().init_subjects(false);
        ams.init_subjects(false);

        // Unlatch SpoolmanManager's shutdown flag so the static identity
        // entry points (cache_identity / find_identity) are live (see
        // CommitFixture).
        SpoolmanManager::instance().init_subjects();
        SpoolmanManager::clear_identity_cache();

        // Absorb the mock client's deferred discovery updates before any
        // identity is cached: discovery pushes Spoolman availability, and
        // SpoolmanManager clears the identity cache on every availability
        // notify (LVGL notifies on set, not on change). Same recipe as
        // test_spoolman_identity_cache.cpp.
        helix::ui::UpdateQueue::instance().drain();
        get_printer_state().capabilities_state().set_spoolman_available(true);
        helix::ui::UpdateQueue::instance().drain();

        ams.set_moonraker_api(&api);
        // The panel fetches the API through the global.
        set_moonraker_api(&api);
    }

    ~SpoolmanPanelCommitFixture() override {
        // Detach the mocks BEFORE members are destroyed and while LVGL still
        // runs (base-class teardown has not happened yet).
        set_moonraker_api(nullptr);
        auto& ams = AmsState::instance();
        ams.set_moonraker_api(nullptr);
        ams.clear_backends();
        // Drain while AmsState's subjects are still alive; the commit path
        // queues its store write, which must not leak into the next test.
        helix::ui::UpdateQueue::instance().drain();
        ams.deinit_subjects();
        SpoolmanManager::clear_identity_cache();
        Config::get_instance()->clear_path();
        std::error_code ec;
        std::filesystem::remove_all(temp_dir, ec);
    }

    /// Link spoolman_id as the external spool on every store the panel's
    /// assignment replaces (bypass record + server), the state #1283 staged.
    void seed_external_link(int spoolman_id) {
        SlotInfo seeded;
        seeded.spoolman_id = spoolman_id;
        seeded.material = "PLA";
        AmsState::instance().set_external_spool_info(seeded);
        client.set_mock_spoolman_enabled(true);
        client.spoolman_mock().set_active_spool_id(spoolman_id);
    }
};

} // namespace

TEST_CASE("Use on the external spool makes that spool the server's active one",
          "[spoolman][commit][1283]") {
    SpoolmanPanelCommitFixture f;
    f.seed_external_link(169);

    SpoolmanManager::cache_identity(make_spool(169, "Ambrosia Pink"));
    SpoolmanManager::cache_identity(make_spool(170, "Jet Black"));
    SpoolmanManager::cache_identity(make_spool(999, "Bystander"));
    REQUIRE(SpoolmanManager::find_identity(169).has_value());
    REQUIRE(SpoolmanManager::find_identity(170).has_value());

    const auto use = [&f] {
        const bool changed = helix::ui::assign_spool(
            helix::ui::external_place(), {make_spool(170, "Jet Black"), {}}, &f.api, nullptr);
        // Settling takes a second turn of the queue; until then the place is still saving.
        for (int turn = 0; turn < 3; ++turn) {
            helix::ui::UpdateQueue::instance().drain();
        }
        return changed;
    };

    REQUIRE(use());

    // S1 — the server was told which spool is active.
    REQUIRE(f.client.spoolman_mock().get_mock_active_spool_id() == 170);
    // S5 — the bypass record now holds spool 170.
    helix::ui::UpdateQueue::instance().drain();
    auto persisted = AmsState::instance().get_external_spool_info();
    REQUIRE(persisted.has_value());
    CHECK(persisted->spoolman_id == 170);
    // S6 — the replaced link's identity cache entry was dropped while the
    // newly assigned spool's (and an uninvolved bystander's) survived. This
    // is the assertion the old hand-rolled panel writer (direct
    // set_external_spool_info) failed: it never invalidated.
    CHECK_FALSE(SpoolmanManager::find_identity(169).has_value());
    CHECK(SpoolmanManager::find_identity(170).has_value());
    CHECK(SpoolmanManager::find_identity(999).has_value());

    // The external spool already holds it: nothing changes, and the server is told again.
    f.client.spoolman_mock().set_active_spool_id(0);
    CHECK_FALSE(use());
    CHECK(f.client.spoolman_mock().get_mock_active_spool_id() == 170);

    // A server that refuses is told to the user; the external spool keeps the spool.
    const helix::test::ScopedNoticeCapture notices;
    f.client.set_mock_spoolman_enabled(false);
    CHECK_FALSE(use());
    CHECK(notices.count(lv_tr("Failed to set active spool")) == 1);
}

TEST_CASE("SpoolmanSetup::validate_host", "[spoolman_setup]") {
    const std::pair<const char*, bool> rows[] = {{"192.168.1.100", true}, {"spoolman.local", true},
                                                 {"my-server", true},     {"", false},
                                                 {"   ", false},          {"\t", false}};
    for (const auto& [host, valid] : rows) {
        CAPTURE(host);
        CHECK(SpoolmanSetup::validate_host(host) == valid);
    }
}

TEST_CASE("SpoolmanSetup::parse_url_components", "[spoolman_setup]") {
    struct Row {
        const char* url;
        const char* host;
        const char* port;
    };
    const Row rows[] = {
        {"http://spoolman.local:8080", "spoolman.local", "8080"},
        {"http://spoolman.local", "spoolman.local", "7912"},
        {"http://192.168.1.100:7912/api/v1/health", "192.168.1.100", "7912"},
        {"192.168.1.100:7912", "192.168.1.100", "7912"},
        {"", "", "7912"},
    };
    for (const Row& r : rows) {
        CAPTURE(r.url);
        const auto [host, port] = SpoolmanSetup::parse_url_components(r.url);
        CHECK(host == r.host);
        CHECK(port == r.port);
    }
}
