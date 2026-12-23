// SPDX-License-Identifier: GPL-3.0-or-later

#include "firmware/helixscreen-esp32/components/helixapp/setup_hint_policy.h"
#include "firmware/helixscreen-esp32/components/helixapp/supply_reset_guard.h"
#include "firmware/helixscreen-esp32/components/helixapp/wifi_station_config.h"
#include "firmware/helixscreen-esp32/components/helixnet/link_liveness.h"
#include "firmware/helixscreen-esp32/components/helixnet/reconnect_backoff.h"
#include "firmware/helixscreen-esp32/main/console_command.h"
#include "firmware/helixscreen-esp32/main/touch_read_health.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>

#include "../catch_amalgamated.hpp"

// TEST_MIRROR_OK: exercises the shipped ESP32 headers under firmware/helixscreen-esp32/
//                 unmodified. That is production firmware code; this gate only scans
//                 include/ and src/, so a firmware/ include reads to it as none.

TEST_CASE("Console command grammar", "[esp32][console]") {
    struct Row {
        const char* line;
        console_cmd_kind kind;
        int a;
        int b;
    };
    const Row rows[] = {
        {"snap", CONSOLE_CMD_SNAP, 0, 0},
        {"notes", CONSOLE_CMD_NOTES, 0, 0},
        {"stack", CONSOLE_CMD_STACK, 0, 0},
        {"tap 208 110", CONSOLE_CMD_TAP, 208, 110},
        {"tap  0   32767", CONSOLE_CMD_TAP, 0, 32767},
        {"down 518 271", CONSOLE_CMD_DOWN, 518, 271},
        {"up", CONSOLE_CMD_UP, 0, 0},
        {"snapline 1234", CONSOLE_CMD_SNAPLINE, 1234, 0},
        {"snapline 0", CONSOLE_CMD_SNAPLINE, 0, 0},
        {"snapline 2147483647", CONSOLE_CMD_SNAPLINE, 2147483647, 0},
        {"ota stable", CONSOLE_CMD_OTA, 0, 0},
        {"ota beta", CONSOLE_CMD_OTA, 1, 0},
        {"ota dev", CONSOLE_CMD_OTA, 2, 0},
    };
    for (const Row& row : rows) {
        INFO(row.line);
        const console_cmd cmd = console_parse_line(row.line);
        REQUIRE(cmd.kind == row.kind);
        CHECK(cmd.a == row.a);
        if (row.b != 0) {
            CHECK(cmd.b == row.b);
        }
    }

    // Trailing or doubled spaces, bad arguments and out-of-range numbers are no command.
    for (const char* line : {"",
                             "snap ",
                             "stacks",
                             "snapfoo 1",
                             "\x01\xff",
                             "up ",
                             "down 1",
                             "down 1 2 3",
                             "down 1 32768",
                             "tap",
                             "tap 1",
                             "tap 1 2 3",
                             "tap 1 2x",
                             "tap x 2",
                             "tap1 2",
                             "tap -1 5",
                             "tap +1 5",
                             "tap 1 -5",
                             "tap 32768 1",
                             "tap 1 32768",
                             "snapline",
                             "snapline ",
                             "snapline x",
                             "snapline5",
                             "snapline 5 ",
                             "snapline -1",
                             "snapline 2147483648",
                             "snapline 99999999999999999999",
                             "ota",
                             "ota ",
                             "ota alpha",
                             "ota dev ",
                             "ota  dev",
                             "otadev"}) {
        INFO(line);
        CHECK(console_parse_line(line).kind == CONSOLE_CMD_NONE);
    }
}

using helix::net::link_dead;

namespace {
constexpr int64_t S = 1000 * 1000;
constexpr int64_t kBound = 30 * S;
} // namespace

TEST_CASE("Link liveness: dead only with no PONG and no frame past the bound",
          "[esp32][transport]") {
    struct Row {
        const char* name;
        int64_t last_pong;
        int64_t last_frame;
        bool dead;
    };
    // At 100 s, with a 30 s bound.
    const Row rows[] = {
        {"frames flow while PONGs are late", 60 * S, 95 * S, false},
        {"neither", 60 * S, 65 * S, true},
        {"recent PONG on a silent link", 90 * S, 40 * S, false},
        {"before the first connect", 0, 0, false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(link_dead(100 * S, row.last_pong, row.last_frame, kBound) == row.dead);
    }
}

using helix::next_backoff_delay_ms;

TEST_CASE("next_backoff_delay_ms doubles up to the cap", "[esp32][reconnect]") {
    REQUIRE(next_backoff_delay_ms(200, 2000) == 400);
    REQUIRE(next_backoff_delay_ms(400, 2000) == 800);
    REQUIRE(next_backoff_delay_ms(800, 2000) == 1600);
    // Doubling would overshoot the cap, clamp, don't overshoot.
    REQUIRE(next_backoff_delay_ms(1600, 2000) == 2000);
    // Already at (or past) the cap, stays put, never grows unbounded.
    REQUIRE(next_backoff_delay_ms(2000, 2000) == 2000);
    REQUIRE(next_backoff_delay_ms(3000, 2000) == 2000);
}

using helix::esp::on_setup_hint_closed;
using helix::esp::SetupHintAction;
using helix::esp::SetupHintClose;

TEST_CASE("only the setup hint's own button ends the portal", "[esp32][setup_hint]") {
    CHECK(on_setup_hint_closed(SetupHintClose::SettingsButton, true) == SetupHintAction::EndPortal);
    // A stray tap leaves the portal up and shows the hint again, while the portal still runs.
    CHECK(on_setup_hint_closed(SetupHintClose::Dismissed, true) == SetupHintAction::ShowAgain);
    CHECK(on_setup_hint_closed(SetupHintClose::Dismissed, false) == SetupHintAction::Nothing);
    // At the time cap the portal stays only with no saved network to fall back to.
    CHECK(helix::esp::on_portal_cap(false) == helix::esp::PortalCapAction::Extend);
    CHECK(helix::esp::on_portal_cap(true) == helix::esp::PortalCapAction::Close);
    CHECK(helix::esp::hint_may_show(true, false));
    // A re-show queued just before "Use Settings Instead" runs after the button.
    CHECK_FALSE(helix::esp::hint_may_show(true, true));
    CHECK_FALSE(helix::esp::hint_may_show(false, false));
}

using helix::esp::choose_supply_guard;
using helix::esp::ResetKind;

TEST_CASE("supply resets in a row cap the backlight", "[esp32][supply_guard]") {
    struct Row {
        const char* name;
        ResetKind reset;
        int streak_in;
        int streak;
        int ceiling;
        bool warn;
    };
    const Row rows[] = {
        {"first supply reset", ResetKind::SupplySag, 0, 1, 100, false},
        {"second in a row", ResetKind::SupplySag, 1, 2, 40, true},
        {"power-on ends the run", ResetKind::PowerOn, 5, 0, 100, false},
        // A crash or deliberate restart leaves the run and its cap as they are.
        {"crash below the cap", ResetKind::Crash, 1, 1, 100, false},
        {"crash while capped", ResetKind::Crash, 3, 3, 40, true},
        {"restart below the cap", ResetKind::Other, 1, 1, 100, false},
        {"restart while capped", ResetKind::Other, 3, 3, 40, true},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const auto choice = choose_supply_guard(row.reset, row.streak_in);
        CHECK(choice.streak == row.streak);
        CHECK(choice.max_brightness_pct == row.ceiling);
        CHECK(choice.warn == row.warn);
    }

    // With no streak to read, any supply reset caps.
    using helix::esp::supply_ceiling_without_streak;
    CHECK(supply_ceiling_without_streak(ResetKind::SupplySag) == 40);
    CHECK(supply_ceiling_without_streak(ResetKind::PowerOn) == 100);
    CHECK(supply_ceiling_without_streak(ResetKind::Crash) == 100);
    CHECK(supply_ceiling_without_streak(ResetKind::Other) == 100);
}

TEST_CASE("a capped session that stays up keeps its streak, so a restart after it stays capped",
          "[esp32][supply_guard]") {
    const auto session = choose_supply_guard(ResetKind::SupplySag, 1);
    REQUIRE(session.max_brightness_pct == 40);

    const int kept = helix::esp::supply_streak_after_healthy_minute(session);
    CHECK(kept == 2);
    const auto after_restart = choose_supply_guard(ResetKind::Other, kept);
    CHECK(after_restart.max_brightness_pct == 40);
    CHECK(after_restart.warn);
}

TEST_CASE("an uncapped session that stays up a minute ends the run", "[esp32][supply_guard]") {
    const auto session = choose_supply_guard(ResetKind::SupplySag, 0);
    REQUIRE(session.max_brightness_pct == 100);
    REQUIRE(session.streak == 1);

    const int kept = helix::esp::supply_streak_after_healthy_minute(session);
    CHECK(kept == 0);
    CHECK(choose_supply_guard(ResetKind::SupplySag, kept).max_brightness_pct == 100);
}

// The K-Touch's WiFi credential fields take a full-length SSID and a 64-hex PSK.

using helix::esp::copy_wifi_field;

TEST_CASE("WiFi station fields: a 64-hex PSK and a 32-character SSID are copied whole",
          "[esp32][wifi]") {
    std::array<std::uint8_t, helix::esp::kWifiPasswordField> password{};
    const std::string raw_key(64, 'a');
    REQUIRE(copy_wifi_field(password.data(), password.size(), raw_key));
    CHECK(std::string(password.begin(), password.end()) == raw_key);

    std::array<std::uint8_t, helix::esp::kWifiSsidField> ssid{};
    const std::string longest(32, 's');
    REQUIRE(copy_wifi_field(ssid.data(), ssid.size(), longest));
    CHECK(std::string(ssid.begin(), ssid.end()) == longest);
}

TEST_CASE("WiFi station fields: a short value is zero-padded, a long one refused",
          "[esp32][wifi]") {
    std::array<std::uint8_t, helix::esp::kWifiPasswordField> password;
    password.fill(0x77);
    REQUIRE(copy_wifi_field(password.data(), password.size(), "hunter22"));
    CHECK(std::string(reinterpret_cast<const char*>(password.data())) == "hunter22");
    CHECK(std::all_of(password.begin() + 8, password.end(), [](std::uint8_t b) { return b == 0; }));

    CHECK_FALSE(copy_wifi_field(password.data(), password.size(), std::string(65, 'a')));
    CHECK(std::all_of(password.begin(), password.end(), [](std::uint8_t b) { return b == 0; }));
}

namespace {
constexpr uint32_t kNormalMs = 10;
}

TEST_CASE("Touch read health: a run of failures logs once per interval and slows the poll",
          "[esp32][touch_health]") {
    touch_read_health h;
    touch_read_health_init(&h);

    // Ten seconds of failures at 10 ms: the first logs at once, the rest wait.
    int logs = 0;
    int64_t now = 1000;
    touch_read_verdict v = touch_read_health_record(&h, false, now, kNormalMs);
    CHECK(v.log);
    CHECK(v.failures == 1);
    for (int i = 2; i <= 1000; ++i) {
        now += kNormalMs;
        v = touch_read_health_record(&h, false, now, kNormalMs);
        logs += v.log ? 1 : 0;
        CHECK(v.next_period_ms ==
              (i < TOUCH_READ_BACKOFF_AFTER ? kNormalMs : TOUCH_READ_BACKOFF_PERIOD_MS));
    }
    CHECK(logs == 0);

    // The interval has passed: the next failure reports everything since the last log.
    now = 1000 + TOUCH_READ_LOG_INTERVAL_MS;
    v = touch_read_health_record(&h, false, now, kNormalMs);
    CHECK(v.log);
    CHECK(v.failures == 1000);

    v = touch_read_health_record(&h, true, now + 10, kNormalMs);
    CHECK(v.next_period_ms == kNormalMs);
    CHECK_FALSE(v.log);
    // One failure after a success is not a run.
    v = touch_read_health_record(&h, false, now + 20, kNormalMs);
    CHECK(v.next_period_ms == kNormalMs);
}
