// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_panel_print_select.h"
#include "ui_print_preparation_manager.h"
#include "ui_print_select_detail_view.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/mock_client_subclass.h"
#include "../test_helpers/planted_gcode.h"
#include "../test_helpers/print_select_detail_callbacks.h"
#include "../test_helpers/print_select_panel_fixture.h"
#include "../test_helpers/print_select_panel_test_access.h"
#include "../test_helpers/scoped_cache_dir.h"
#include "../test_helpers/scoped_macros_read.h"
#include "../test_helpers/u1_wire.h"
#include "ams_remap.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_state.h"
#include "printer_versions_state.h"
#include "tools_used_cache.h"

#include <atomic>
#include <ctime>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ConnectionState;
using helix::ui::PrintSelectDetailView;
using helix::ui::UpdateQueue;

// The print detail view's filament card on a Snapmaker U1.
//
// The U1 is the backend whose mapping is not editable inline yet which has a
// native remap picker: its pre-print send carries the pick, so
// current_remap_block() is None and a tap on the card reaches the opener.

namespace {

/// The detail view created over a real U1, closed on the way out even when a
/// REQUIRE fails, so no section leaves the overlay pushed for the next one.
struct U1DetailFixture : LVGLUITestFixture {
    static constexpr size_t kSize = 2468;
    static constexpr time_t kMtime = 1357;

    helix::test::ScopedCacheDir guard;
    helix::test::ScopedU1Ams ams;
    helix::ui::PrintSelectDetailView view;
    lv_obj_t* root = nullptr;

    U1DetailFixture() {
        helix::test::register_detail_callbacks();
        view.init_subjects();
        view.set_analysis_dependencies(nullptr, &get_printer_state());
        root = view.create(test_screen());
        REQUIRE(root != nullptr);
        auto& warmer = helix::tools_used_cache();
        warmer.store("sub/two_tools.gcode", {kSize, kMtime}, {0, 1});
        warmer.store("sub/no_palette.gcode", {kSize, kMtime}, {0});
    }
    ~U1DetailFixture() override {
        view.hide();
        helix::ui::UpdateQueue::instance().drain();
        lv_timer_handler(); // the close callback runs on the next tick
    }

    void show_two_tools() {
        view.show("two_tools.gcode", "sub", "PLA", {"#FF0000", "#00FF00"}, {"PLA", "PETG"}, kSize,
                  kMtime);
    }

    static int subject(const char* name) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, name);
        REQUIRE(s != nullptr);
        return lv_subject_get_int(s);
    }
};

} // namespace

TEST_CASE_METHOD(U1DetailFixture, "The tap chevron on a U1 tracks the card",
                 "[print_select][detail_view][subjects][remap][snapmaker]") {
    REQUIRE(ams.backend().get_remap_strategy() == helix::AmsBackend::RemapStrategy::PrePrintSend);

    SECTION("card shown on a backend with a picker: chevron lit") {
        // The known positive: without it the zeros below could be a subject
        // nothing ever sets.
        show_two_tools();

        CHECK(subject("filament_mapping_visible") == 1);
        CHECK(subject("color_card_remappable") == 1);
        CHECK(lv_obj_find_by_name(root, "filament_chip_0") != nullptr);
    }

    SECTION("card hidden on that same backend: chevron dark") {
        // Same backend, same picker - only the card is gone, because an empty
        // palette leaves the card with no tool to map. The chevron must follow
        // the card, not the backend.
        view.show("no_palette.gcode", "sub", "PLA", {}, {}, kSize, kMtime);

        CHECK(subject("filament_mapping_visible") == 0);
        CHECK(subject("color_card_remappable") == 0);
        CHECK(lv_obj_find_by_name(root, "filament_chip_0") == nullptr);
    }

    SECTION("a firmware-table remap is never warned that the job file gets rewritten") {
        // The degraded-history advisory only makes sense for a GcodeRewrite
        // remap, which prints a modified copy and needs the plugin to put the
        // original name back. The U1 routes in firmware and never touches the
        // file, so an old Moonraker costs it nothing.
        lv_subject_t* degraded =
            get_printer_state().versions_state().get_moonraker_history_degraded_subject();
        lv_subject_set_int(degraded, 1);
        show_two_tools();

        CHECK(view.current_remap_block() == helix::printer::RemapBlock::None);
        CHECK(subject("color_card_remappable") == 1);
        CHECK(subject("color_card_remap_help_visible") == 0);

        lv_subject_set_int(degraded, 0);
    }
}

// One tap, one picker. The card inherits FilamentMappingCard::create()'s CLICKED
// handler; LVGL fires every matching handler, so a second one on this widget
// would open the picker over itself.
TEST_CASE_METHOD(U1DetailFixture, "A tap on the filament card opens the remap picker once",
                 "[print_select][detail_view][remap][snapmaker]") {
    int opens = 0;
    view.set_on_remap_requested([&opens]() { ++opens; });
    show_two_tools();

    lv_obj_t* const card = lv_obj_find_by_name(root, "filament_mapping_card");
    REQUIRE(card != nullptr);
    // The card is on screen and says it can be tapped - otherwise a count of 1
    // below could mean "one handler" or "the guard swallowed the second".
    REQUIRE(subject("color_card_remappable") == 1);

    lv_obj_send_event(card, LV_EVENT_CLICKED, nullptr);
    CHECK(opens == 1);
}

// The local G-code root is asked for only over a live connection.
//
// Print select builds its detail view's analysis at setup, while the websocket
// is usually still coming up. A server.files.roots request then fails before
// reaching Moonraker, and latching that answer would send every file over HTTP
// for the session (#1233). The client here fails that request the way the real
// one does when not connected, and answers it once connected.

namespace {

class RootsCountingClient : public helix::testing::MockClientSubclass {
  public:
    std::atomic<int> roots_requests{0};

    helix::RequestId
    send_jsonrpc(const std::string& method, const json& params,
                 helix::SharedCallback<void(const json&)> success_cb,
                 helix::SharedCallback<void(const MoonrakerError&)> error_cb, uint32_t timeout_ms,
                 bool silent,
                 std::optional<helix::rpc_error_policy::CallerIntent> intent) override {
        if (method != "server.files.roots") {
            return MoonrakerClientMock::send_jsonrpc(method, params, std::move(success_cb),
                                                     std::move(error_cb), timeout_ms, silent,
                                                     intent);
        }
        ++roots_requests;
        if (get_connection_state() != ConnectionState::CONNECTED) {
            if (error_cb) {
                error_cb(MoonrakerError::connection_lost("server.files.roots"));
            }
            return 0;
        }
        if (success_cb) {
            const std::string dir = std::filesystem::temp_directory_path().string();
            success_cb(json::array({{{"name", "gcodes"}, {"path", dir}, {"permissions", "rw"}}}));
        }
        return 0;
    }
};

class GcodeRootFixture : public LVGLUITestFixture {
  public:
    helix::testing::ShutdownFirst<RootsCountingClient> client_;
    MoonrakerAPIMock api_{client_, state()};

    GcodeRootFixture() {
        state().init_subjects(false);
    }

    ~GcodeRootFixture() override {
        settle();
        client_.disconnect();
    }

    void connect() {
        client_.connect("ws://localhost:7125/websocket", []() {}, []() {});
        settle();
    }

    void settle() {
        UpdateQueue::instance().drain_until_empty();
    }
};

} // namespace

TEST_CASE_METHOD(GcodeRootFixture, "print select setup asks for no file roots",
                 "[print_select][1233]") {
    REQUIRE(client_.get_connection_state() != ConnectionState::CONNECTED);

    auto panel = std::make_unique<PrintSelectPanel>(state(), &api_);
    panel->init_subjects();
    auto* root =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "print_select_panel", nullptr));
    REQUIRE(root != nullptr);
    panel->setup(root, test_screen());
    panel->set_api(&api_);
    settle();
    REQUIRE(PrintSelectPanelTestAccess::prep_manager(*panel) != nullptr);
    CHECK(client_.roots_requests == 0);

    // The first open, once connected, is where the root is resolved, and once.
    connect();
    PrintSelectPanelTestAccess::build_detail_view(*panel);
    settle();
    CHECK(client_.roots_requests == 1);
    panel->set_api(&api_);
    settle();
    CHECK(client_.roots_requests == 1);

    lv_obj_delete(root);
    settle();
    panel.reset();
    settle();
}

// Print waits on the shown file's scan only when an option needs it.
//
// A start that turns off a step a file may embed rewrites the file by its
// scan's line numbers, so while that scan is still reading the Print button
// is disabled and says "Checking file…". A start that needs no scan prints at
// once.

namespace {

constexpr const char* kMeshFile = "G28\n"
                                  "BED_MESH_CALIBRATE\n"
                                  "G1 X10\n";

class FileCheckFixture : private helix::PrintSelectGlobalStateReset,
                         public helix::PrintSelectPanelFixture {
  public:
    FileCheckFixture()
        : helix::PrintSelectPanelFixture(helix::PrintSelectFilelistHandler::Unregistered,
                                         helix::PrintSelectVisit::Immediate,
                                         helix::PrintSelectApi::Delayed) {
        set_moonraker_api(api_.get());
        get_printer_state().set_klippy_state_sync(helix::KlippyState::READY);
        panel_->refresh_files(/*force=*/true);
        drain();
        transfers().hold_partials = true;
    }

    ~FileCheckFixture() override {
        transfers().hold_partials = false;
        transfers().release_held_partials();
        drain();
        set_moonraker_api(nullptr);
    }

    helix::ui::PrintPreparationManager& prep() {
        auto* prep = PrintSelectPanelTestAccess::prep_manager(*panel_);
        REQUIRE(prep != nullptr);
        return *prep;
    }

    void open() {
        REQUIRE(panel_->select_file_by_name(file_.name()));
        drain();
    }

    static int can_print() {
        return lv_subject_get_int(lv_xml_get_subject(nullptr, "print_select_can_print"));
    }

    static std::string blocked_reason() {
        lv_subject_t* s = lv_xml_get_subject(nullptr, "print_select_blocked_reason");
        return s ? lv_subject_get_string(s) : std::string("<missing>");
    }

    helix::test::ScopedMacrosRead macros;
    helix::PlantedGcode file_{"file_check.gcode", "", kMeshFile};
};

} // namespace

TEST_CASE_METHOD(FileCheckFixture, "Print waits on the file check only when an option needs it",
                 "[print_select][file_check][start_waiter]") {
    REQUIRE(can_print() == 1);

    SECTION("bed mesh off: Print is disabled until the scan lands") {
        prep().set_start_option_override(
            [](const std::string& id) { return id == "bed_mesh" ? 0 : -1; });
        open();
        REQUIRE(prep().print_waits_on_scan(file_.name()));
        CHECK(can_print() == 0);
        CHECK(blocked_reason() == "Checking file…");

        transfers().release_held_partials();
        drain();
        CHECK(prep().has_scan_result_for(file_.name()));
        CHECK(can_print() == 1);
        CHECK(blocked_reason().empty());
        prep().set_start_option_override(nullptr);
    }
    SECTION("nothing turned off: Print works at once") {
        open();
        CHECK_FALSE(prep().has_scan_result_for(file_.name())); // still reading
        CHECK(can_print() == 1);
        CHECK(blocked_reason().empty());
    }
    SECTION("turning a step off while the file reads holds Print") {
        // A printer whose option set renders a bed mesh row, with the macro the
        // option runs: without it the row is not offered.
        const nlohmann::json k2_config = {
            {"gcode_macro BED_MESH_CALIBRATE_START_PRINT", {{"gcode", "G28"}}}};
        const helix::test::ScopedMacrosRead k2_macros(k2_config);
        get_printer_state().set_printer_type_sync("Creality K2 Plus");
        open();
        REQUIRE(can_print() == 1);
        lv_obj_t* row = lv_obj_find_by_name(lv_screen_active(), "option_tile_bed_mesh");
        REQUIRE(row != nullptr);
        REQUIRE(lv_obj_has_state(row, LV_STATE_CHECKED));
        lv_obj_send_event(row, LV_EVENT_CLICKED, nullptr);
        REQUIRE_FALSE(lv_obj_has_state(row, LV_STATE_CHECKED));
        drain();
        CHECK(can_print() == 0);
        CHECK(blocked_reason() == "Checking file…");
        get_printer_state().set_printer_type_sync("");
    }
}
