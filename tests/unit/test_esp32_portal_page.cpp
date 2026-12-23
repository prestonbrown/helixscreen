// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// TEST_MIRROR_OK: exercises the shipped ESP32 header unmodified (firmware/ is not scanned).
//
// Under test: the K-Touch setup portal's page, as a phone receives it
//             (firmware/helixscreen-esp32/components/helixapp/portal_page.h).

#include "firmware/helixscreen-esp32/components/helixapp/join_confirm_policy.h"
#include "firmware/helixscreen-esp32/components/helixapp/portal_page.h"

#include "../catch_amalgamated.hpp"

using namespace helix::esp::portal_page;

namespace {
bool has(const std::string& page, const std::string& needle) {
    return page.find(needle) != std::string::npos;
}
size_t count(const std::string& page, const std::string& needle) {
    size_t n = 0;
    for (size_t p = page.find(needle); p != std::string::npos; p = page.find(needle, p + 1)) {
        ++n;
    }
    return n;
}
} // namespace

TEST_CASE("portal page lists networks as tappable rows, strongest first and once each",
          "[esp32][portal_page]") {
    const auto page = render_form_page("HelixScreen-AB12",
                                       {{"Weak", 20, false},
                                        {"", 99, true},
                                        {"Strong", 90, true},
                                        {"Strong", 30, true},
                                        {"Mid", 60, true}},
                                       "", 7125);
    CHECK(count(page, "class=pick") == 3);
    CHECK(has(page, "<div class=pick data-ssid=\"Strong\"><span>Strong</span><small>strong "
                    "&middot; secured</small></div>"));
    CHECK(has(page, "<small>good &middot; secured</small>"));
    CHECK(has(page, "<small>weak &middot; open</small>"));
    CHECK(page.find("data-ssid=\"Strong\"") < page.find("data-ssid=\"Mid\""));
    CHECK(page.find("data-ssid=\"Mid\"") < page.find("data-ssid=\"Weak\""));
    CHECK(has(page, "Tap your network:"));

    const auto none = render_form_page("HelixScreen-AB12", {}, "", 7125);
    CHECK(has(none, "No networks found. Type the name below."));
    CHECK(count(none, "class=pick") == 0);
    CHECK(has(none, "<input id=ssid name=ssid required"));
}

TEST_CASE("portal page escapes every name it shows", "[esp32][portal_page]") {
    const auto scanned = render_form_page(
        "HelixScreen-AB12", {{"a\"><script>alert(1)</script>'x", 50, true}}, "", 7125);
    CHECK(has(scanned, "data-ssid=\"a&quot;&gt;&lt;script&gt;alert(1)&lt;/script&gt;&#39;x\""));
    CHECK(has(scanned, "<span>a&quot;&gt;&lt;script&gt;alert(1)&lt;/script&gt;&#39;x</span>"));
    CHECK_FALSE(has(scanned, "<script>alert"));

    CHECK(has(render_form_page("a\"><b>", {}, "", 7125), "data-ap=\"a&quot;&gt;&lt;b&gt;\""));

    // The saved network name is prefilled, and only when there is one.
    CHECK(has(render_form_page("HelixScreen-AB12", {}, "", 7125, "Home\"><b>"),
              "autocomplete=off value=\"Home&quot;&gt;&lt;b&gt;\">"));
    CHECK_FALSE(has(render_form_page("HelixScreen-AB12", {}, "", 7125),
                    "id=ssid name=ssid required autocapitalize=off autocomplete=off value="));
}

TEST_CASE("portal page host field starts blank for loopback and keeps a real host",
          "[esp32][portal_page]") {
    for (const char* loop : {"127.0.0.1", "127.1.2.3", "localhost", "LocalHost", "::1"}) {
        INFO(loop);
        CHECK(has(render_form_page("HelixScreen-AB12", {}, loop, 7125),
                  "placeholder=\"e.g. 192.168.1.50\" value=\"\">"));
    }
    CHECK(has(render_form_page("HelixScreen-AB12", {}, "192.168.1.50", 7125),
              "value=\"192.168.1.50\">"));
    CHECK(has(render_form_page("HelixScreen-AB12", {}, "voron.local", 7125),
              "value=\"voron.local\">"));
    CHECK(has(render_form_page("HelixScreen-AB12", {}, "127example.com", 7125),
              "value=\"127example.com\">"));
}

TEST_CASE("portal page posts the fields the save handler reads", "[esp32][portal_page]") {
    const auto page = render_form_page("HelixScreen-AB12", {}, "", 7125);
    for (const char* name : {"name=ssid", "name=password", "name=host", "name=port", "name=tz>",
                             "name=tz_jan", "name=tz_jul"}) {
        INFO(name);
        CHECK(has(page, name));
    }
    CHECK(has(page, "name=port type=number inputmode=numeric value=\"7125\""));
    CHECK(has(page, "action=\"/save\""));
    CHECK(has(page, "/state"));
}

TEST_CASE("the join state the page polls", "[esp32][portal_page]") {
    CHECK(state_json(JoinPhase::Idle) == "{\"state\":\"idle\",\"error\":\"\"}");
    CHECK(state_json(JoinPhase::Pending) == "{\"state\":\"pending\",\"error\":\"\"}");
    CHECK(state_json(JoinPhase::Connected) == "{\"state\":\"connected\",\"error\":\"\"}");
    CHECK(state_json(JoinPhase::Failed, "bad \"x\" \\") ==
          "{\"state\":\"failed\",\"error\":\"bad \\\"x\\\" \\\\\"}");
}

TEST_CASE("a printer address off the station's network is reported", "[esp32][portal_page]") {
    constexpr uint32_t kIp = (192u << 24) | (168u << 16) | (1u << 8) | 77u;
    constexpr uint32_t kMask24 = 0xFFFFFF00u;
    CHECK(host_outside_subnet("193.168.1.112", kIp, kMask24));
    CHECK(host_outside_subnet("192.168.2.112", kIp, kMask24));
    CHECK_FALSE(host_outside_subnet("192.168.1.112", kIp, kMask24));
    // A wider mask takes the same address in.
    CHECK_FALSE(host_outside_subnet("192.168.2.112", kIp, 0xFFFF0000u));
    // Names, blanks, malformed literals and a station with nothing to compare are left alone.
    for (const char* host : {"", "voron.local", "192.168.1", "192.168.1.256", "256.168.1.5",
                             "192.168.1.1.1", "192.168.1.5x", "1.2.3.4:7125", "::1"}) {
        INFO(host);
        CHECK_FALSE(host_outside_subnet(host, kIp, kMask24));
    }
    CHECK_FALSE(host_outside_subnet("10.0.0.1", 0, kMask24));
    CHECK_FALSE(host_outside_subnet("10.0.0.1", kIp, 0));
}

TEST_CASE("the subnet warning names the network and says what to do", "[esp32][portal_page]") {
    constexpr uint32_t kIp = (192u << 24) | (168u << 16) | (1u << 8) | 77u;
    CHECK(host_subnet_warning("193.168.1.112", kIp, 0xFFFFFF00u) ==
          "The printer address 193.168.1.112 is not on this network (192.168.1.x); check it.");
    CHECK(host_subnet_warning("10.1.1.1", kIp, 0xFFFF0000u) ==
          "The printer address 10.1.1.1 is not on this network (192.168.x.x); check it.");
    CHECK(host_subnet_warning("10.1.1.1", kIp, 0xFFFFFC00u) ==
          "The printer address 10.1.1.1 is not on this network (192.168.0.0/22); check it.");
    CHECK(host_subnet_warning("192.168.1.9", kIp, 0xFFFFFF00u).empty());
    CHECK(host_subnet_warning("voron.local", kIp, 0xFFFFFF00u).empty());
}

TEST_CASE("the connected state carries the address warning and the page shows it",
          "[esp32][portal_page]") {
    CHECK(join_state_json(JoinPhase::Connected, "check it") ==
          "{\"state\":\"connected\",\"error\":\"\",\"warning\":\"check it\"}");
    CHECK(join_state_json(JoinPhase::Connected) == state_json(JoinPhase::Connected));
    // Only a successful join has a warning to give.
    CHECK(join_state_json(JoinPhase::Pending, "x") == state_json(JoinPhase::Pending));
    CHECK(join_state_json(JoinPhase::Failed, "x") == join_state_json(JoinPhase::Failed));
    CHECK(has(render_form_page("HelixScreen-AB12", {}, "", 7125), "(s.warning?' '+s.warning:'')"));
}

TEST_CASE("a join whose result never arrives is given up on", "[esp32][portal_page]") {
    CHECK_FALSE(join_gave_up(JoinPhase::Pending, kJoinGiveUpMs - 1));
    CHECK(join_gave_up(JoinPhase::Pending, kJoinGiveUpMs));
    CHECK_FALSE(join_gave_up(JoinPhase::Connected, kJoinGiveUpMs * 2));
    CHECK_FALSE(join_gave_up(JoinPhase::Failed, kJoinGiveUpMs * 2));
    CHECK_FALSE(join_gave_up(JoinPhase::Idle, kJoinGiveUpMs * 2));
}

namespace {
constexpr uint64_t kSec = 1'000'000;
} // namespace

TEST_CASE("the portal loop lingers for the page, closes and gives up", "[esp32][portal_page]") {
    constexpr uint64_t t0 = 5 * kSec;
    struct Row {
        JoinPhase phase;
        bool connected;
        uint64_t now;
        uint64_t seen;
        uint64_t told;
        uint64_t started;
        LoopStep expected;
    };
    using P = JoinPhase;
    using S = LoopStep;
    const Row rows[] = {
        // Station up while the manager's result is still queued: a success on its way.
        {P::Pending, true, 10 * kSec, 10 * kSec, 0, 0, S::Continue},
        {P::Connected, true, 10 * kSec, 10 * kSec, 0, 0, S::Continue},
        // Told: leaves once the answer has had time to go out, not before.
        {P::Connected, true, 11 * kSec, 10 * kSec, 11 * kSec, 0, S::Continue},
        {P::Connected, true, 11 * kSec + kToldLingerUs, 10 * kSec, 11 * kSec, 0, S::Close},
        // Never told: the cap ends it.
        {P::Connected, true, 10 * kSec + kConnectedShowCapUs - 1, 10 * kSec, 0, 0, S::Continue},
        {P::Pending, true, 10 * kSec + kConnectedShowCapUs, 10 * kSec, 0, 0, S::Close},
        // A join the page did not start, or one that failed but left the station up.
        {P::Idle, true, 10 * kSec, 10 * kSec, 0, 0, S::Close},
        {P::Failed, true, 10 * kSec, 10 * kSec, 0, 0, S::Close},
        {P::Failed, false, 10 * kSec, 0, 0, 0, S::Continue},
        {P::Idle, false, 10 * kSec, 0, 0, 0, S::Continue},
        // A join that never reports; a connected station is not a stall.
        {P::Pending, false, t0 + 59 * kSec, 0, 0, t0, S::Continue},
        {P::Pending, false, t0 + 60 * kSec, 0, 0, t0, S::GiveUp},
        {P::Pending, true, t0 + 60 * kSec, t0 + 59 * kSec, 0, t0, S::Continue},
    };
    int i = 0;
    for (const Row& row : rows) {
        CAPTURE(i++);
        CHECK(portal_loop_step(row.phase, row.connected, row.now, row.seen, row.told,
                               row.started) == row.expected);
    }
}

TEST_CASE("a connect request is taken only while the portal's join still stands",
          "[esp32][portal_page]") {
    // No portal join armed: Settings > Network and everything else connects freely.
    CHECK(join_request_allowed(false, false, "", "", "Home", "pw"));
    // Armed with the page's credentials: that pair connects.
    CHECK(join_request_allowed(true, true, "Home", "pw", "Home", "pw"));
    // A request left over from an earlier attempt (other password or network) does not.
    CHECK_FALSE(join_request_allowed(true, true, "Home", "pw", "Home", "old"));
    CHECK_FALSE(join_request_allowed(true, true, "Home", "pw", "Other", "pw"));
    // After a rollback cleared the credentials, even the same pair is refused.
    CHECK_FALSE(join_request_allowed(true, false, "Home", "pw", "Home", "pw"));
}

TEST_CASE("the boot decision reopens the portal for a network that never joined",
          "[esp32][portal_page]") {
    using helix::esp::join_confirm::confirmed_from_flag_read;
    using helix::esp::join_confirm::decide_boot;
    using helix::esp::join_confirm::FlagRead;
    // An unreadable joined flag counts as confirmed, so that boot is not counted.
    CHECK(confirmed_from_flag_read(FlagRead::Value, 1));
    CHECK_FALSE(confirmed_from_flag_read(FlagRead::Value, 0));
    CHECK_FALSE(confirmed_from_flag_read(FlagRead::NotFound, 0));
    CHECK(confirmed_from_flag_read(FlagRead::Error, 0));

    struct Row {
        bool saved;
        bool confirmed;
        uint32_t boots;
        bool portal;
        uint32_t counted;
    };
    const Row rows[] = {
        // Three boots on a new network retry quietly and are counted; the fourth opens.
        {true, false, 0, false, 1},  {true, false, 1, false, 2},
        {true, false, 2, false, 3},  {true, false, 3, true, 4},
        {true, false, 40, true, 41}, {true, false, UINT32_MAX, true, UINT32_MAX},
        {true, true, 0, false, 0},   {true, true, 100, false, 0},
        {false, false, 0, true, 0},  {false, true, 3, true, 0},
    };
    for (const Row& row : rows) {
        CAPTURE(row.saved, row.confirmed, row.boots);
        const auto d = decide_boot(row.saved, row.confirmed, row.boots);
        CHECK(d.open_portal == row.portal);
        CHECK(d.boots_without_join == row.counted);
    }
}

TEST_CASE("a portal join that fails or is closed under restores or erases the saved network",
          "[esp32][portal_page]") {
    using helix::esp::join_confirm::close_action_for;
    using helix::esp::join_confirm::CloseAction;
    using helix::esp::join_confirm::Rollback;
    using helix::esp::join_confirm::rollback_for;
    // A failed join restores a network the portal opened over, and erases when there was none.
    CHECK(rollback_for(true) == Rollback::Restore);
    CHECK(rollback_for(false) == Rollback::Erase);
    // Closing under a pending join does the same; with no join pending it leaves the namespace.
    CHECK(close_action_for(true, true, true) == CloseAction::Restore);
    CHECK(close_action_for(true, true, false) == CloseAction::Erase);
    CHECK(close_action_for(true, false, false) == CloseAction::Erase);
    CHECK(close_action_for(false, true, true) == CloseAction::None);
    CHECK(close_action_for(false, false, false) == CloseAction::None);
}

TEST_CASE("a restore leaves an unreadable joined flag unwritten", "[esp32][portal_page]") {
    using helix::esp::join_confirm::flag_write_for;
    using helix::esp::join_confirm::FlagWrite;
    CHECK(flag_write_for(true, true) == FlagWrite::Set);
    CHECK(flag_write_for(false, true) == FlagWrite::Erase);
    CHECK(flag_write_for(true, false) == FlagWrite::Leave);
    CHECK(flag_write_for(false, false) == FlagWrite::Leave);
}
