// SPDX-License-Identifier: GPL-3.0-or-later
#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "connection_state.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_state.h"
#include "theme_loader.h"
#include "theme_manager.h"
#include "theme_palette_publisher.h"

#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::ConnectionState;
using helix::ThemePalettePublisher;
using json = nlohmann::json;

namespace {

ThemePalette sample_palette() {
    ThemePalette p;
    p.primary = lv_color_hex(0xAB12CD);
    p.secondary = lv_color_hex(0x00FF7F);
    p.success = lv_color_hex(0x10B981);
    p.warning = lv_color_hex(0xF59E0B);
    p.danger = lv_color_hex(0xEF4444);
    p.info = lv_color_hex(0x3B82F6);
    p.screen_bg = lv_color_hex(0x0A0B0C);
    p.text = lv_color_hex(0xFFFFFF);
    p.card_bg = lv_color_hex(0x123456);
    return p;
}

/// One printer's database: answers a missing key with an error, as Moonraker does,
/// and records every write.
class DatabaseAPI : public MoonrakerAPI {
  public:
    using MoonrakerAPI::MoonrakerAPI;
    void database_get_item(const std::string& ns, const std::string& key,
                           helix::SharedCallback<void(const json&)> on_success,
                           ErrorCallback on_error) override {
        ++reads;
        if (ns == helix::kThemeRecordNamespace && key == helix::kThemeRecordKey && has_stored) {
            on_success(stored);
            return;
        }
        if (on_error) {
            on_error(MoonrakerError::unknown("no such key", "server.database.get_item"));
        }
    }
    void database_post_item(const std::string& ns, const std::string& key, const json& value,
                            helix::SharedCallback<void()> on_success,
                            ErrorCallback on_error) override {
        posted_to.push_back(ns + "/" + key);
        if (fail_writes) {
            if (on_error) {
                on_error(MoonrakerError::unknown("refused", "server.database.post_item"));
            }
            return;
        }
        stored = value;
        has_stored = true;
        if (on_success) {
            on_success();
        }
    }
    json stored;
    bool has_stored = false;
    bool fail_writes = false;
    int reads = 0;
    std::vector<std::string> posted_to;
};

struct PublisherFixture : LVGLTestFixture {
    PublisherFixture() {
        state.init_subjects(false);
    }
    void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state;
    json record = helix::theme_palette_record(sample_palette(), true);
};

/// The publisher as SubjectInitializer runs it: the real theme manager and the
/// app's PrinterState subjects.
struct WiredPublisherFixture : LVGLUITestFixture {
    WiredPublisherFixture() {
        helix::DisplaySettingsManager::instance().init_subjects();
        theme_manager_apply_theme(theme, true);
        state().set_printer_connection_state(static_cast<int>(ConnectionState::DISCONNECTED), "");
        drain();
    }
    ~WiredPublisherFixture() override {
        theme_manager_apply_theme(restore_theme, restore_dark);
        drain();
        helix::DisplaySettingsManager::instance().deinit_subjects();
    }
    static void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
    void connect() {
        state().set_printer_connection_state(static_cast<int>(ConnectionState::CONNECTED), "Ready");
        drain();
    }
    helix::ThemeData restore_theme = theme_manager_get_active_theme();
    bool restore_dark = theme_manager_is_dark_mode();
    helix::ThemeData theme = helix::get_builtin_fallback_theme();
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    DatabaseAPI api{client, state()};
};

} // namespace

TEST_CASE("the theme record carries the contract's keys and uppercase colors",
          "[theme][theme_publisher]") {
    const json dark = helix::theme_palette_record(sample_palette(), true);
    CHECK(dark == json{{"version", 1},
                       {"mode", "dark"},
                       {"primary", "#AB12CD"},
                       {"secondary", "#00FF7F"},
                       {"success", "#10B981"},
                       {"warning", "#F59E0B"},
                       {"danger", "#EF4444"},
                       {"info", "#3B82F6"},
                       {"screen_bg", "#0A0B0C"},
                       {"text", "#FFFFFF"}});

    const json light = helix::theme_palette_record(sample_palette(), false);
    CHECK(light["mode"] == "light");
}

TEST_CASE("the theme record carries the host's time zone only when it has one",
          "[theme][theme_publisher]") {
    const json none = helix::theme_palette_record(sample_palette(), true);
    CHECK_FALSE(none.contains("tz"));

    const json with_tz =
        helix::theme_palette_record(sample_palette(), true, "EST5EDT,M3.2.0,M11.1.0");
    CHECK(with_tz["tz"] == "EST5EDT,M3.2.0,M11.1.0");
    CHECK(with_tz["version"] == 1);
}

TEST_CASE_METHOD(PublisherFixture,
                 "the theme record is written once per connection while unchanged",
                 "[theme][theme_publisher]") {
    DatabaseAPI api(client, state);
    ThemePalettePublisher publisher(&api, [this] { return record; });

    // Not connected: nothing to write to.
    publisher.on_theme_changed();
    CHECK(api.posted_to.empty());

    publisher.on_connection_state(ConnectionState::CONNECTED);
    REQUIRE(api.posted_to == std::vector<std::string>{"helixscreen/theme"});
    CHECK(api.stored == record);

    // Theme notifications that change nothing cost nothing, not even a read.
    const int reads = api.reads;
    publisher.on_theme_changed();
    publisher.on_theme_changed();
    CHECK(api.posted_to.size() == 1);
    CHECK(api.reads == reads);
}

TEST_CASE_METHOD(PublisherFixture, "a changed color or mode writes the theme record again",
                 "[theme][theme_publisher]") {
    DatabaseAPI api(client, state);
    ThemePalettePublisher publisher(&api, [this] { return record; });
    publisher.on_connection_state(ConnectionState::CONNECTED);
    REQUIRE(api.posted_to.size() == 1);

    ThemePalette recolored = sample_palette();
    recolored.primary = lv_color_hex(0x112233);
    record = helix::theme_palette_record(recolored, true);
    publisher.on_theme_changed();
    REQUIRE(api.posted_to.size() == 2);
    CHECK(api.stored["primary"] == "#112233");

    record = helix::theme_palette_record(recolored, false);
    publisher.on_theme_changed();
    REQUIRE(api.posted_to.size() == 3);
    CHECK(api.stored["mode"] == "light");
}

TEST_CASE_METHOD(PublisherFixture,
                 "a reconnect writes the unchanged record to a database that lacks it",
                 "[theme][theme_publisher]") {
    DatabaseAPI api(client, state);
    ThemePalettePublisher publisher(&api, [this] { return record; });
    publisher.on_connection_state(ConnectionState::CONNECTED);
    REQUIRE(api.posted_to.size() == 1);

    // The database came back without the entry (a Moonraker reset, say).
    api.has_stored = false;
    publisher.on_connection_state(ConnectionState::RECONNECTING);
    publisher.on_connection_state(ConnectionState::CONNECTED);
    CHECK(api.posted_to.size() == 2);

    // A reconnect to a database already holding it reads and leaves it alone.
    const int reads = api.reads;
    publisher.on_connection_state(ConnectionState::DISCONNECTED);
    publisher.on_connection_state(ConnectionState::CONNECTED);
    CHECK(api.reads == reads + 1);
    CHECK(api.posted_to.size() == 2);
}

TEST_CASE_METHOD(PublisherFixture,
                 "after a printer switch the next printer's database gets the record",
                 "[theme][theme_publisher]") {
    DatabaseAPI first(client, state);
    auto publisher = std::make_unique<ThemePalettePublisher>(&first, [this] { return record; });
    publisher->on_connection_state(ConnectionState::CONNECTED);
    REQUIRE(first.posted_to.size() == 1);

    // The switch destroys the publisher with its connection and builds one for the next.
    publisher.reset();
    MoonrakerClientMock next_client{MoonrakerClientMock::PrinterType::VORON_24};
    DatabaseAPI next(next_client, state);
    publisher = std::make_unique<ThemePalettePublisher>(&next, [this] { return record; });
    publisher->on_connection_state(ConnectionState::CONNECTED);
    publisher->on_theme_changed();
    CHECK(next.posted_to == std::vector<std::string>{"helixscreen/theme"});
    CHECK(next.stored == record);
    CHECK(first.posted_to.size() == 1);
}

TEST_CASE_METHOD(PublisherFixture, "a failed write is tried again at the next theme notification",
                 "[theme][theme_publisher]") {
    DatabaseAPI api(client, state);
    ThemePalettePublisher publisher(&api, [this] { return record; });
    api.fail_writes = true;
    publisher.on_connection_state(ConnectionState::CONNECTED);
    REQUIRE(api.posted_to.size() == 1);
    drain();

    api.fail_writes = false;
    publisher.on_theme_changed();
    CHECK(api.posted_to.size() == 2);
    CHECK(api.stored == record);
}

TEST_CASE_METHOD(WiredPublisherFixture,
                 "the started publisher writes on connect and on a theme change",
                 "[theme][theme_publisher]") {
    ThemePalettePublisher publisher(&api);
    publisher.start();
    drain();
    CHECK(api.posted_to.empty());

    connect();
    REQUIRE(api.posted_to == std::vector<std::string>{"helixscreen/theme"});
    CHECK(api.stored["mode"] == "dark");

    // A notification that changes nothing writes nothing.
    theme_manager_notify_change();
    drain();
    CHECK(api.posted_to.size() == 1);

    theme_manager_apply_theme(theme, false);
    drain();
    REQUIRE(api.posted_to.size() == 2);
    CHECK(api.stored["mode"] == "light");
}

TEST_CASE("the zone a companion gets is the screen's own: the picked row or the host's",
          "[theme][theme_publisher][tzif]") {
    using helix::DisplaySettingsManager;
    CHECK(DisplaySettingsManager::posix_tz_for("America/New_York", "UTC0") ==
          "EST5EDT,M3.2.0,M11.1.0");
    CHECK(DisplaySettingsManager::posix_tz_for("Pacific/Auckland", "UTC0") ==
          "NZST-12NZDT,M9.5.0,M4.1.0/3");
    CHECK(DisplaySettingsManager::posix_tz_for("", "CET-1CEST,M3.5.0,M10.5.0/3") ==
          "CET-1CEST,M3.5.0,M10.5.0/3");
    CHECK(DisplaySettingsManager::posix_tz_for("", "").empty());
    CHECK(DisplaySettingsManager::posix_tz_for("Not/AZone", "UTC0").empty());
}

TEST_CASE_METHOD(WiredPublisherFixture,
                 "the record is written again when the screen's time zone changes",
                 "[theme][theme_publisher][tzif]") {
    auto& display = helix::DisplaySettingsManager::instance();
    // Row of the zone as the dropdown numbers it: the System row, when there is one, is 0.
    const auto row_of = [&](const std::string& iana) {
        for (int row = 0; row < 64; ++row) {
            lv_subject_set_int(display.subject_timezone(), row);
            if (display.get_timezone() == iana) {
                return row;
            }
        }
        return -1;
    };
    const int ny = row_of("America/New_York");
    const int la = row_of("America/Los_Angeles");
    REQUIRE(ny >= 0);
    REQUIRE(la >= 0);
    lv_subject_set_int(display.subject_timezone(), ny);

    ThemePalettePublisher publisher(&api);
    publisher.start();
    connect();
    REQUIRE(api.posted_to.size() == 1);
    CHECK(api.stored["tz"] == "EST5EDT,M3.2.0,M11.1.0");

    lv_subject_set_int(display.subject_timezone(), la);
    drain();
    REQUIRE(api.posted_to.size() == 2);
    CHECK(api.stored["tz"] == "PST8PDT,M3.2.0,M11.1.0");
}

TEST_CASE_METHOD(WiredPublisherFixture,
                 "a previewed theme is published only once the user keeps it",
                 "[theme][theme_publisher]") {
    ThemePalettePublisher publisher(&api);
    publisher.start();
    connect();
    REQUIRE(api.posted_to.size() == 1);
    const json applied = api.stored;

    helix::ThemeData tried = theme;
    tried.dark.primary = "#123457";
    theme_manager_preview(tried, true);
    drain();
    REQUIRE(helix::theme_preview_active());
    CHECK(api.posted_to.size() == 1);

    // Discarded: the explorer restores the applied theme and ends the preview.
    theme_manager_apply_theme(theme, true);
    helix::theme_end_preview();
    drain();
    CHECK(api.posted_to.size() == 1);
    CHECK(api.stored == applied);

    // Kept: Apply ends the preview with the tried theme on screen.
    theme_manager_preview(tried, true);
    drain();
    CHECK(api.posted_to.size() == 1);
    helix::theme_end_preview();
    drain();
    REQUIRE(api.posted_to.size() == 2);
    CHECK(api.stored["primary"] == "#123457");
}
