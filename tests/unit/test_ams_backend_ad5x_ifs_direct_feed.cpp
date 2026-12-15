// SPDX-License-Identifier: GPL-3.0-or-later

// Bypass on an AD5X running stock Z-Mod: the firmware's direct-feed settings,
// saved and restored around it.

#include "ui_update_queue.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "../test_helpers/scoped_config_write_counter.h"
#include "ams_backend_ad5x_ifs.h"
#include "config.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "test_helpers/ad5x_ifs_test_access.h"
#include "test_helpers/config_test_access.h"
#include "zmod_direct_feed.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::Ad5xIfsTestAccess;
using helix::AmsBackendAd5xIfs;
using helix::AmsError;
using helix::AmsErrorHelper;
using helix::zmod_direct_feed::Settings;
using nlohmann::json;

namespace {

constexpr const char* kEnable =
    "SAVE_ZMOD_DATA AUTOINSERT=0 SILENT=2 USE_TRASH_ON_PRINT=0 REMOVE_FILAMENT=0";

/// What the store holds, shared with the test after the backend takes the store.
struct StoreState {
    std::optional<Settings> record;
    int saves = 0;
    int clears = 0;
    /// Scripts already sent when the last save ran.
    size_t sent_at_save = 0;
};

class FakeStore : public helix::zmod_direct_feed::SavedSettingsStore {
  public:
    FakeStore(std::shared_ptr<StoreState> state, std::function<size_t()> sent)
        : state_(std::move(state)), sent_(std::move(sent)) {}
    std::optional<Settings> load() const override {
        return state_->record;
    }
    void save(const Settings& s) override {
        state_->record = s;
        ++state_->saves;
        state_->sent_at_save = sent_();
    }
    void clear() override {
        state_->record.reset();
        ++state_->clears;
    }

  private:
    std::shared_ptr<StoreState> state_;
    std::function<size_t()> sent_;
};

/// Records each G-code and keeps the last write's continuations, so a test
/// answers or fails it the way the firmware would, on the main thread.
class WriteCapturingAd5x : public AmsBackendAd5xIfs {
  public:
    using AmsBackendAd5xIfs::AmsBackendAd5xIfs;

    std::vector<std::string> scripts;
    helix::SharedCallback<void()> last_complete;
    helix::SharedCallback<void(const MoonrakerError&)> last_error;

    AmsError execute_gcode(const std::string& gcode) override {
        scripts.push_back(gcode);
        return AmsErrorHelper::success();
    }
    AmsError execute_gcode(const std::string& gcode,
                           helix::SharedCallback<void()> on_complete) override {
        scripts.push_back(gcode);
        last_complete = std::move(on_complete);
        return AmsErrorHelper::success();
    }
    AmsError execute_gcode(const std::string& gcode, helix::SharedCallback<void()> on_complete,
                           helix::SharedCallback<void(const MoonrakerError&)> on_error,
                           bool) override {
        scripts.push_back(gcode);
        last_complete = std::move(on_complete);
        last_error = std::move(on_error);
        return AmsErrorHelper::success();
    }
};

/// A stock Z-Mod AD5X: SAVE_ZMOD_DATA defined, no plugin, no module, an empty
/// head, and a Moonraker that takes a print's lane map.
struct DirectFeedRig : public LVGLTestFixture {
    MoonrakerClientMock mock_client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state;
    std::unique_ptr<MoonrakerAPIMock> api;
    std::unique_ptr<WriteCapturingAd5x> owned;
    WriteCapturingAd5x* backend_ptr = nullptr;
    std::shared_ptr<StoreState> store = std::make_shared<StoreState>();

    DirectFeedRig() {
        state.init_subjects(false);
        api = std::make_unique<MoonrakerAPIMock>(mock_client, state);
        owned = std::make_unique<WriteCapturingAd5x>(api.get(), &mock_client);
        backend_ptr = owned.get();
        Ad5xIfsTestAccess::set_running(backend(), true);
        Ad5xIfsTestAccess::set_zcolor_supported(backend(), false);
        Ad5xIfsTestAccess::set_head_switch(backend(), true, false);
        Ad5xIfsTestAccess::set_direct_feed_store(
            backend(), std::make_unique<FakeStore>(store, [this] { return scripts().size(); }));
        discover({});
    }

    ~DirectFeedRig() override {
        helix::ui::UpdateQueue::instance().drain();
    }

    WriteCapturingAd5x& backend() {
        return *backend_ptr;
    }

    /// Discovery of a stock Z-Mod AD5X plus @p extra objects.
    void discover(const std::vector<std::string>& extra) {
        json objects = json::array({"zmod_ifs", "zmod_color", "gcode_macro SAVE_ZMOD_DATA"});
        for (const auto& o : extra) {
            objects.push_back(o);
        }
        helix::PrinterDiscovery hw;
        hw.parse_objects(objects);
        hw.set_server_takes_print_start_tools(true);
        backend().set_discovery(hw);
    }

    void variables(const json& vars) {
        Ad5xIfsTestAccess::handle_status(backend(),
                                         json{{"save_variables", {{"variables", vars}}}});
        helix::ui::UpdateQueue::instance().drain();
    }

    void firmware_settings(int autoinsert, int silent, int use_trash, int remove_filament = 0) {
        variables({{"autoinsert", autoinsert},
                   {"silent", silent},
                   {"use_trash_on_print", use_trash},
                   {"remove_filament", remove_filament}});
    }

    const std::vector<std::string>& scripts() {
        return backend().scripts;
    }

    bool sent_zmod_settings() {
        for (const auto& script : scripts()) {
            if (script.rfind("SAVE_ZMOD_DATA", 0) == 0) {
                return true;
            }
        }
        return false;
    }

    void answer_last_script() {
        REQUIRE(backend().last_complete);
        backend().last_complete();
        helix::ui::UpdateQueue::instance().drain();
    }

    void fail_last_script() {
        REQUIRE(backend().last_error);
        MoonrakerError err;
        err.type = MoonrakerErrorType::JSON_RPC_ERROR;
        err.message = "save failed";
        backend().last_error(err);
        helix::ui::UpdateQueue::instance().drain();
    }

    void set_print_state(helix::PrintJobState s) {
        helix::test::set_wire_state(state, s);
    }
};

} // namespace

TEST_CASE_METHOD(DirectFeedRig, "Z-Mod direct feed: enable saves the user's settings, then writes",
                 "[ams][ad5x_ifs][direct_feed]") {
    firmware_settings(1, 1, 2, 1);

    REQUIRE(backend().enable_bypass().success());
    REQUIRE(scripts() == std::vector<std::string>{kEnable});
    REQUIRE(store->record == Settings{1, 1, 2, 1});
    CHECK(store->sent_at_save == 0);

    SECTION("a second enable keeps the first values") {
        firmware_settings(0, 2, 0);
        REQUIRE(backend().enable_bypass().success());
        CHECK(store->record == Settings{1, 1, 2, 1});
        CHECK(store->saves == 1);
    }
}

TEST_CASE_METHOD(DirectFeedRig,
                 "Z-Mod direct feed: an enable already feeding direct keeps only REMOVE_FILAMENT",
                 "[ams][ad5x_ifs][direct_feed]") {
    firmware_settings(0, 2, 0, 1);

    SECTION("no record: disable puts SILENT and REMOVE_FILAMENT back") {
        REQUIRE(backend().enable_bypass().success());
        CHECK(scripts() == std::vector<std::string>{kEnable});
        REQUIRE(store->record == Settings{0, 2, 0, 1});
        answer_last_script();
        firmware_settings(0, 2, 0, 0);
        REQUIRE(backend().disable_bypass().success());
        CHECK(scripts().back() == "SAVE_ZMOD_DATA SILENT=0 REMOVE_FILAMENT=1");
    }
    SECTION("a record saved without it gains it, the rest kept") {
        store->record = Settings{1, 1, 2, std::nullopt};
        REQUIRE(backend().enable_bypass().success());
        CHECK(store->record == Settings{1, 1, 2, 1});
    }
    SECTION("a record that has it is left alone") {
        store->record = Settings{1, 1, 2, 0};
        REQUIRE(backend().enable_bypass().success());
        CHECK(store->record == Settings{1, 1, 2, 0});
        CHECK(store->saves == 0);
    }
}

TEST_CASE_METHOD(DirectFeedRig, "Z-Mod direct feed: disable restores, clearing only on success",
                 "[ams][ad5x_ifs][direct_feed]") {
    store->record = Settings{1, 1, 2, 1};
    firmware_settings(0, 2, 0);

    REQUIRE(backend().disable_bypass().success());
    REQUIRE(scripts() ==
            std::vector<std::string>{"SAVE_ZMOD_DATA AUTOINSERT=1 SILENT=1 USE_TRASH_ON_PRINT=2 "
                                     "REMOVE_FILAMENT=1"});
    CHECK(store->record.has_value());

    SECTION("a failed write keeps the record") {
        fail_last_script();
        CHECK(store->record == Settings{1, 1, 2, 1});
    }
    SECTION("a write the firmware took clears it") {
        answer_last_script();
        CHECK_FALSE(store->record.has_value());
    }
}

TEST_CASE_METHOD(DirectFeedRig,
                 "Z-Mod direct feed: disable with nothing saved sends SILENT=0 alone",
                 "[ams][ad5x_ifs][direct_feed]") {
    firmware_settings(0, 2, 0);

    REQUIRE(backend().disable_bypass().success());
    REQUIRE(scripts() == std::vector<std::string>{"SAVE_ZMOD_DATA SILENT=0"});
    answer_last_script();
    CHECK(store->clears == 0);
}

TEST_CASE_METHOD(DirectFeedRig, "Z-Mod direct feed: bypass is the firmware's SILENT=2",
                 "[ams][ad5x_ifs][direct_feed]") {
    CHECK_FALSE(backend().is_bypass_active());

    firmware_settings(1, 2, 1);
    CHECK(backend().is_bypass_active());

    firmware_settings(0, 1, 0);
    CHECK_FALSE(backend().is_bypass_active());

    SECTION("the plugin's own switch decides on a plugin machine") {
        Ad5xIfsTestAccess::set_has_ifs_vars(backend(), true);
        firmware_settings(1, 2, 1);
        CHECK_FALSE(backend().is_bypass_active());
    }
}

TEST_CASE_METHOD(DirectFeedRig, "Z-Mod direct feed: a print started in bypass sends no lane map",
                 "[ams][ad5x_ifs][direct_feed]") {
    firmware_settings(1, 0, 1);
    REQUIRE(backend().print_start_params({{0, 2}}) == helix::PrintStartParams{{"tools", "3"}});

    firmware_settings(0, 2, 0);
    CHECK(backend().print_start_params({{0, 2}}).empty());
}

TEST_CASE_METHOD(DirectFeedRig, "Z-Mod direct feed: refused while a print runs or is paused",
                 "[ams][ad5x_ifs][direct_feed]") {
    firmware_settings(1, 0, 1);
    const auto job = GENERATE(helix::PrintJobState::PRINTING, helix::PrintJobState::PAUSED);
    set_print_state(job);

    CHECK_FALSE(backend().enable_bypass().success());
    CHECK_FALSE(backend().disable_bypass().success());
    CHECK(scripts().empty());
    CHECK(store->saves == 0);
}

TEST_CASE_METHOD(DirectFeedRig, "Z-Mod direct feed: absent or out-of-range keys read as defaults",
                 "[ams][ad5x_ifs][direct_feed]") {
    SECTION("an untouched Z-Mod has no rows") {
        variables(json::object());
    }
    SECTION("values GET_ZMOD_DATA would not accept") {
        variables({{"autoinsert", 7},
                   {"silent", 3},
                   {"use_trash_on_print", -1},
                   {"remove_filament", "on"}});
        CHECK_FALSE(backend().is_bypass_active());
    }
    REQUIRE(backend().enable_bypass().success());
    CHECK(store->record == Settings{1, 0, 1, 0});
}

TEST_CASE_METHOD(DirectFeedRig,
                 "Z-Mod direct feed: any REMOVE_FILAMENT END_PRINT acts on is kept as 1",
                 "[ams][ad5x_ifs][direct_feed]") {
    variables(
        {{"autoinsert", 1}, {"silent", 0}, {"use_trash_on_print", 1}, {"remove_filament", 2}});
    REQUIRE(backend().enable_bypass().success());
    CHECK(store->record == Settings{1, 0, 1, 1});
}

TEST_CASE_METHOD(DirectFeedRig, "Z-Mod direct feed: enable waits for the printer's settings",
                 "[ams][ad5x_ifs][direct_feed]") {
    CHECK_FALSE(backend().enable_bypass().success());
    CHECK(scripts().empty());
    CHECK(store->saves == 0);
}

TEST_CASE_METHOD(DirectFeedRig, "Z-Mod direct feed: a plugin or module machine gets no Z-Mod write",
                 "[ams][ad5x_ifs][direct_feed]") {
    SECTION("the plugin's macro before it has written any row") {
        discover({"gcode_macro _IFS_VARS"});
    }
    SECTION("the standalone module") {
        Ad5xIfsTestAccess::set_module_live(backend(), true);
    }
    firmware_settings(1, 0, 1);

    backend().enable_bypass();
    backend().disable_bypass();
    CHECK_FALSE(sent_zmod_settings());
    CHECK(store->saves == 0);
}

TEST_CASE_METHOD(DirectFeedRig, "Z-Mod direct feed: the plugin's bypass writes its own switch",
                 "[ams][ad5x_ifs][direct_feed]") {
    discover({"gcode_macro _IFS_VARS"});
    Ad5xIfsTestAccess::set_has_ifs_vars(backend(), true);
    firmware_settings(1, 0, 1);

    REQUIRE(backend().enable_bypass().success());
    REQUIRE(backend().disable_bypass().success());
    CHECK(scripts() == std::vector<std::string>{"_IFS_VARS external=1", "_IFS_VARS external=0"});
}

TEST_CASE_METHOD(DirectFeedRig, "Z-Mod direct feed: bypass reads on from the moment it is asked",
                 "[ams][ad5x_ifs][direct_feed]") {
    firmware_settings(1, 0, 1);
    REQUIRE(backend().enable_bypass().success());
    CHECK(backend().is_bypass_active());

    SECTION("a frame from before the write changes nothing") {
        firmware_settings(1, 0, 1);
        CHECK(backend().is_bypass_active());
    }
    SECTION("a failed write drops it") {
        fail_last_script();
        CHECK_FALSE(backend().is_bypass_active());
    }
    SECTION("a frame after the answer that shows no direct feed drops it") {
        answer_last_script();
        firmware_settings(1, 0, 1);
        CHECK_FALSE(backend().is_bypass_active());
    }
    SECTION("the firmware's own frame takes over") {
        firmware_settings(0, 2, 0);
        answer_last_script();
        firmware_settings(1, 1, 1);
        CHECK_FALSE(backend().is_bypass_active());
    }
}

TEST_CASE_METHOD(DirectFeedRig, "AD5X bypass is offered where the firmware can switch it",
                 "[ams][ad5x_ifs][direct_feed]") {
    SECTION("stock Z-Mod: direct feed, on or off, once its settings are read") {
        // Before the first save_variables frame a tap would only be refused.
        CHECK_FALSE(backend().get_system_info().supports_bypass);
        firmware_settings(1, 0, 1);
        CHECK(backend().get_system_info().supports_bypass);
        firmware_settings(0, 2, 0);
        CHECK(backend().get_system_info().supports_bypass);
    }
    SECTION("a lessWaste/bambufy plugin: its external mode") {
        Ad5xIfsTestAccess::set_has_ifs_vars(backend(), true);
        CHECK(backend().get_system_info().supports_bypass);
    }
    SECTION("the Forge-X module: no mode to switch") {
        Ad5xIfsTestAccess::set_module_live(backend(), true);
        firmware_settings(1, 0, 1);
        CHECK_FALSE(backend().get_system_info().supports_bypass);
    }
    SECTION("Z-Mod without SAVE_ZMOD_DATA: no mode to switch") {
        helix::PrinterDiscovery hw;
        hw.parse_objects(json::array({"zmod_ifs", "zmod_color"}));
        backend().set_discovery(hw);
        firmware_settings(1, 0, 1);
        CHECK_FALSE(backend().get_system_info().supports_bypass);
    }
}

TEST_CASE_METHOD(DirectFeedRig, "Z-Mod direct feed: bypass on is offered on the module too",
                 "[ams][ad5x_ifs][direct_feed]") {
    // A firmware reporting bypass on keeps the switch, so it can be turned off.
    Ad5xIfsTestAccess::set_module_live(backend(), true);
    Ad5xIfsTestAccess::set_external_mode(backend(), true);
    CHECK(backend().get_system_info().supports_bypass);
}

TEST_CASE_METHOD(DirectFeedRig, "Z-Mod direct feed: leaving direct feed in Z-Mod drops the record",
                 "[ams][ad5x_ifs][direct_feed]") {
    store->record = Settings{1, 1, 2};
    firmware_settings(0, 2, 0);
    REQUIRE(store->record.has_value());

    SECTION("left in Z-Mod's own menu") {
        firmware_settings(1, 1, 1);
        CHECK_FALSE(store->record.has_value());
    }
    SECTION("not while HelixScreen's own enable is on its way") {
        store->record.reset();
        firmware_settings(1, 1, 2);
        REQUIRE(backend().enable_bypass().success());
        firmware_settings(1, 1, 2);
        CHECK(store->record == Settings{1, 1, 2});
    }
    SECTION("not when the enable starts after the drop was queued") {
        Ad5xIfsTestAccess::handle_status(
            backend(),
            json{{"save_variables",
                  {{"variables", {{"autoinsert", 1}, {"silent", 1}, {"use_trash_on_print", 2}}}}}});
        REQUIRE(backend().enable_bypass().success());
        helix::ui::UpdateQueue::instance().drain();
        CHECK(store->record == Settings{1, 1, 2});
    }
}

TEST_CASE_METHOD(DirectFeedRig, "Z-Mod direct feed: the plugin's bypass also sends no lane map",
                 "[ams][ad5x_ifs][direct_feed]") {
    discover({"gcode_macro _IFS_VARS"});
    Ad5xIfsTestAccess::set_ifs_macro_confirmed_missing(backend(), false);
    Ad5xIfsTestAccess::set_has_ifs_vars(backend(), true);
    const json tools = json::array({1, 2, 3, 4, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5});

    variables({{"less_waste_tools", tools}, {"less_waste_external", 0}});
    REQUIRE(backend().print_start_params({{0, 2}}) == helix::PrintStartParams{{"tools", "3"}});

    variables({{"less_waste_tools", tools}, {"less_waste_external", 1}});
    CHECK(backend().print_start_params({{0, 2}}).empty());
}

TEST_CASE("Z-Mod direct feed: a record without REMOVE_FILAMENT restores the rest",
          "[ams][ad5x_ifs][direct_feed]") {
    CHECK(helix::zmod_direct_feed::restore_gcode(Settings{1, 1, 2, std::nullopt}) ==
          "SAVE_ZMOD_DATA AUTOINSERT=1 SILENT=1 USE_TRASH_ON_PRINT=2");
}

TEST_CASE("Z-Mod direct feed: a restore never writes SILENT=2 back",
          "[ams][ad5x_ifs][direct_feed]") {
    CHECK(helix::zmod_direct_feed::restore_gcode(Settings{0, 2, 0, std::nullopt}) ==
          "SAVE_ZMOD_DATA SILENT=0");
    CHECK(helix::zmod_direct_feed::restore_gcode(Settings{1, 2, 1, 1}) ==
          "SAVE_ZMOD_DATA SILENT=0 REMOVE_FILAMENT=1");
}

TEST_CASE("Z-Mod direct feed: the saved settings live in the printer's own config",
          "[ams][ad5x_ifs][direct_feed]") {
    HelixTestFixture fixture;
    ScopedConfigWriteCounter writes;
    helix::Config& config = *helix::Config::get_instance();
    std::string& printer = helix::ConfigTestAccess::active_printer_id(config);
    const std::string own = printer;
    helix::zmod_direct_feed::ConfigSavedSettingsStore store;

    store.save(Settings{0, 1, 2, 1});
    CHECK(writes.writes() == 1);
    CHECK(store.load() == Settings{0, 1, 2, 1});

    SECTION("a record written without remove_filament leaves it unknown") {
        config.set<json>(config.df() + "ams/zmod_direct_feed_saved",
                         json{{"autoinsert", 0}, {"silent", 1}, {"use_trash_on_print", 2}});
        CHECK(store.load() == Settings{0, 1, 2, std::nullopt});
    }

    printer = own + "-other";
    CHECK_FALSE(store.load().has_value());
    printer = own;

    store.clear();
    CHECK(writes.writes() == 2);
    CHECK_FALSE(store.load().has_value());
}
