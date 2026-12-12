// SPDX-License-Identifier: GPL-3.0-or-later

// Bypass on an AD5X running stock Z-Mod: the firmware's direct-feed settings,
// saved and restored around it.

#include "../lvgl_test_fixture.h"
#include "../test_helpers/ad5x_ifs_test_fixtures.h"
#include "ams_backend_ad5x_ifs.h"
#include "core/update_queue.h"
#include "printer_discovery.h"
#include "printer_network_state.h"
#include "test_helpers/ad5x_ifs_test_access.h"
#include "test_helpers/backend_harness.h"
#include "test_helpers/registered_backend.h"
#include "zmod_direct_feed.h"

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::Ad5xIfsTestAccess;
using helix::AmsBackendAd5xIfs;
using helix::zmod_direct_feed::Settings;
using nlohmann::json;

namespace {

constexpr const char* kEnable = "SAVE_ZMOD_DATA AUTOINSERT=0 SILENT=2 USE_TRASH_ON_PRINT=0";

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

/// A stock Z-Mod AD5X: SAVE_ZMOD_DATA defined, no plugin, no module, an empty
/// head, and a Moonraker that takes a print's lane map.
struct DirectFeedRig : helix::test::Ad5xRunoutFixture {
    helix::test::RegisteredWired<AmsBackendAd5xIfs> reg;
    helix::test::WiredBackend<AmsBackendAd5xIfs>& backend = *reg;
    std::shared_ptr<StoreState> store = std::make_shared<StoreState>();

    helix::KlippyState prior_klippy = static_cast<helix::KlippyState>(
        lv_subject_get_int(get_printer_state().network_state().get_klippy_state_subject()));

    DirectFeedRig() {
        // G-code is refused while Klipper reads as halted.
        get_printer_state().set_klippy_state_sync(helix::KlippyState::READY);
        helix::PrinterDiscovery hw;
        hw.parse_objects(json::array({"zmod_ifs", "zmod_color", "gcode_macro SAVE_ZMOD_DATA"}));
        hw.set_server_takes_print_start_tools(true);
        backend.set_discovery(hw);
        Ad5xIfsTestAccess::set_direct_feed_store(
            backend, std::make_unique<FakeStore>(store, [this] { return scripts().size(); }));
        Ad5xIfsTestAccess::set_head_switch(backend, true, false);
    }

    ~DirectFeedRig() override {
        get_printer_state().set_klippy_state_sync(prior_klippy);
    }

    void firmware_settings(int autoinsert, int silent, int use_trash) {
        backend.fire_status(json{{"save_variables",
                                  {{"variables",
                                    {{"autoinsert", autoinsert},
                                     {"silent", silent},
                                     {"use_trash_on_print", use_trash}}}}}});
    }

    std::vector<std::string> scripts() {
        return helix::test::sent_scripts(backend.wire());
    }

    void answer_last_script() {
        REQUIRE(backend.wire().fake_client().reply_to_last("printer.gcode.script",
                                                           json{{"result", "ok"}}));
        helix::ui::UpdateQueue::instance().drain();
    }

    void fail_last_script() {
        MoonrakerError err;
        err.type = MoonrakerErrorType::JSON_RPC_ERROR;
        err.message = "save failed";
        REQUIRE(backend.wire().fake_client().fail_last("printer.gcode.script", err));
        helix::ui::UpdateQueue::instance().drain();
    }
};

} // namespace

TEST_CASE_METHOD(DirectFeedRig, "Z-Mod direct feed: enable saves the user's settings, then writes",
                 "[ams][ad5x_ifs][direct_feed]") {
    firmware_settings(1, 1, 2);

    REQUIRE(backend.enable_bypass().success());
    REQUIRE(scripts() == std::vector<std::string>{kEnable});
    REQUIRE(store->record == Settings{1, 1, 2});
    CHECK(store->sent_at_save == 0);

    SECTION("a second enable keeps the first values") {
        firmware_settings(0, 2, 0);
        REQUIRE(backend.enable_bypass().success());
        CHECK(store->record == Settings{1, 1, 2});
        CHECK(store->saves == 1);
    }
}

TEST_CASE_METHOD(DirectFeedRig, "Z-Mod direct feed: settings already feeding direct are not saved",
                 "[ams][ad5x_ifs][direct_feed]") {
    firmware_settings(0, 2, 0);

    REQUIRE(backend.enable_bypass().success());
    CHECK_FALSE(store->record.has_value());
    CHECK(scripts() == std::vector<std::string>{kEnable});
}

TEST_CASE_METHOD(DirectFeedRig, "Z-Mod direct feed: disable restores, clearing only on success",
                 "[ams][ad5x_ifs][direct_feed]") {
    store->record = Settings{1, 1, 2};
    firmware_settings(0, 2, 0);

    REQUIRE(backend.disable_bypass().success());
    REQUIRE(scripts() ==
            std::vector<std::string>{"SAVE_ZMOD_DATA AUTOINSERT=1 SILENT=1 USE_TRASH_ON_PRINT=2"});
    CHECK(store->record.has_value());

    SECTION("a failed write keeps the record") {
        fail_last_script();
        CHECK(store->record == Settings{1, 1, 2});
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

    REQUIRE(backend.disable_bypass().success());
    REQUIRE(scripts() == std::vector<std::string>{"SAVE_ZMOD_DATA SILENT=0"});
    answer_last_script();
    CHECK(store->clears == 0);
}

TEST_CASE_METHOD(DirectFeedRig, "Z-Mod direct feed: bypass is the firmware's SILENT=2",
                 "[ams][ad5x_ifs][direct_feed]") {
    CHECK_FALSE(backend.is_bypass_active());

    firmware_settings(1, 2, 1);
    CHECK(backend.is_bypass_active());

    firmware_settings(0, 1, 0);
    CHECK_FALSE(backend.is_bypass_active());

    SECTION("the plugin's own switch decides on a plugin machine") {
        Ad5xIfsTestAccess::set_has_ifs_vars(backend, true);
        firmware_settings(1, 2, 1);
        CHECK_FALSE(backend.is_bypass_active());
    }
}

TEST_CASE_METHOD(DirectFeedRig, "Z-Mod direct feed: a print started in bypass sends no lane map",
                 "[ams][ad5x_ifs][direct_feed]") {
    firmware_settings(1, 0, 1);
    REQUIRE(backend.print_start_params({{0, 2}}) == helix::PrintStartParams{{"tools", "3"}});

    firmware_settings(0, 2, 0);
    CHECK(backend.print_start_params({{0, 2}}).empty());
}

TEST_CASE_METHOD(DirectFeedRig, "Z-Mod direct feed: refused while a print runs or is paused",
                 "[ams][ad5x_ifs][direct_feed]") {
    firmware_settings(1, 0, 1);
    const auto state = GENERATE(helix::PrintJobState::PRINTING, helix::PrintJobState::PAUSED);
    set_print_state(state);

    CHECK_FALSE(backend.enable_bypass().success());
    CHECK_FALSE(backend.disable_bypass().success());
    CHECK(scripts().empty());
    CHECK(store->saves == 0);
}
