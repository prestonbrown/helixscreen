// SPDX-License-Identifier: GPL-3.0-or-later
#include "settings_root_status.h"

#include "../catch_amalgamated.hpp"

using namespace helix::settings;

TEST_CASE("status::display", "[settings][root_status]") {
    CHECK(status::display(80, 600, true) == "80% · sleep 10 min");
    CHECK(status::display(80, 0, true) == "80% · never sleeps");
    CHECK(status::display(100, 60, false) == "Sleep 1 min");
    CHECK(status::display(100, 0, false) == "Never sleeps");
}

TEST_CASE("status::appearance", "[settings][root_status]") {
    CHECK(status::appearance(true, "Ocean") == "Dark Mode · Ocean");
    CHECK(status::appearance(false, "Ocean") == "Light Mode · Ocean");
    CHECK(status::appearance(true, "") == "Dark Mode");
}

TEST_CASE("status::sound", "[settings][root_status]") {
    CHECK(status::sound(true, 60) == "Volume 60%");
    CHECK(status::sound(true, 0) == "Muted");
    CHECK(status::sound(false, 60) == "Muted");
}

TEST_CASE("status::devices", "[settings][root_status]") {
    CHECK(status::devices(0) == "All healthy");
    CHECK(status::devices(1) == "Needs attention");
    CHECK(status::devices(2) == "Problem found");
    CHECK(status::devices(7) == "All healthy");
}

TEST_CASE("status::connection", "[settings][root_status][wifi_dhcp_pending]") {
    using helix::ui::wifi::LinkPhase;
    CHECK(status::connection(true, LinkPhase::GettingAddress, "HomeNet") == "Ethernet");
    CHECK(status::connection(false, LinkPhase::Online, "HomeNet") == "Wi-Fi HomeNet");
    CHECK(status::connection(false, LinkPhase::Online, "") == "Wi-Fi");
    CHECK(status::connection(false, LinkPhase::GettingAddress, "HomeNet") ==
          "Connected, getting address…");
    CHECK(status::connection(false, LinkPhase::Disconnected, "HomeNet") == "Not connected");
    CHECK(status::wifi_address(LinkPhase::Online, "10.0.0.5") == "10.0.0.5");
    CHECK(status::wifi_address(LinkPhase::GettingAddress, "") == "Getting address…");
    CHECK(status::connection(false, LinkPhase::NoAddress, "HomeNet") ==
          "No address from the network");
    CHECK(status::wifi_address(LinkPhase::NoAddress, "") == "No address from the network");
}

TEST_CASE("wifi::link_phase classifies a status", "[wifi][wifi_dhcp_pending]") {
    using helix::ui::wifi::LinkPhase;
    const auto [connected, awaiting, overdue, phase] = GENERATE(table<bool, bool, bool, LinkPhase>({
        {false, false, false, LinkPhase::Disconnected},
        {true, false, false, LinkPhase::Online},
        {true, true, false, LinkPhase::GettingAddress},
        {true, true, true, LinkPhase::NoAddress},
        {true, false, true, LinkPhase::Online},        // the address came after all
        {false, true, false, LinkPhase::Disconnected}, // a stale flag on a dropped link
        {false, true, true, LinkPhase::Disconnected},
    }));
    WifiBackend::ConnectionStatus s;
    s.connected = connected;
    s.awaiting_ipv4 = awaiting;
    s.ipv4_overdue = overdue;
    CHECK(helix::ui::wifi::link_phase(s) == phase);
}

TEST_CASE("wifi::AddressWait turns a joined link with no address overdue after 30 s",
          "[wifi][wifi_dhcp_pending][wifi_dhcp]") {
    using helix::ui::wifi::AddressWait;
    using std::chrono::seconds;
    const auto t0 = AddressWait::Clock::time_point{} + seconds(1000);
    WifiBackend::ConnectionStatus waiting;
    waiting.connected = true;
    WifiBackend::ConnectionStatus online = waiting;
    online.ip_address = "10.0.0.5";
    WifiBackend::ConnectionStatus dropped;

    AddressWait wait;
    CHECK_FALSE(wait.remaining(t0).has_value());
    CHECK_FALSE(wait.observe(waiting, t0));
    CHECK(wait.remaining(t0 + seconds(10)) == seconds(20));
    CHECK_FALSE(wait.observe(waiting, t0 + seconds(29)));
    CHECK(wait.observe(waiting, t0 + seconds(30)));
    CHECK(wait.remaining(t0 + seconds(45)) == seconds(0));

    SECTION("an address that arrives late clears it") {
        CHECK_FALSE(wait.observe(online, t0 + seconds(40)));
        CHECK_FALSE(wait.remaining(t0 + seconds(40)).has_value());
    }
    SECTION("a new join between two reads starts the wait from zero") {
        wait.reset();
        CHECK_FALSE(wait.observe(waiting, t0 + seconds(40)));
        CHECK(wait.remaining(t0 + seconds(40)) == seconds(30));
    }
    SECTION("a dropped link starts the next wait from zero") {
        CHECK_FALSE(wait.observe(dropped, t0 + seconds(40)));
        CHECK_FALSE(wait.observe(waiting, t0 + seconds(41)));
        CHECK_FALSE(wait.observe(waiting, t0 + seconds(70)));
        CHECK(wait.observe(waiting, t0 + seconds(71)));
    }
}

TEST_CASE("wifi::display_ssid keeps a name with control characters on one line", "[wifi][2218]") {
    using helix::ui::wifi::display_ssid;
    CHECK(display_ssid("Caf\xc3\xa9") == "Caf\xc3\xa9");
    CHECK(display_ssid("a\"b\\c") == "a\"b\\c");
    CHECK(display_ssid("two\nlines\there\x1b\x7f\x01") == "two\\nlines\\there\\e\\x7f\\x01");
}

TEST_CASE("status::language_time", "[settings][root_status]") {
    CHECK(status::language_time("English", 1) == "English · 24-hour");
    CHECK(status::language_time("Deutsch", 0) == "Deutsch · 12-hour");
}

TEST_CASE("status::updates", "[settings][root_status]") {
    CHECK(status::updates(2, "1.1.1", "1.1.0", false) == "1.1.1 available");
    CHECK(status::updates(3, "", "1.1.0", false) == "Up to date");
    CHECK(status::updates(1, "", "1.1.0", false) == "Checking…");
    CHECK(status::updates(4, "", "1.1.0", false) == "Check failed");
    CHECK(status::updates(0, "", "1.1.0", false) == "Version 1.1.0");
    CHECK(status::updates(2, "1.1.1", "1.1.0", true) == "Managed by firmware");
}
