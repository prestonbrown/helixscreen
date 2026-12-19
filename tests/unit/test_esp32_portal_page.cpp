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

TEST_CASE("portal page lists each scanned network as a tappable row", "[esp32][portal_page]") {
    const auto page =
        render_form_page("HelixScreen-AB12", {{"Home", 90, true}, {"Cafe", 40, false}}, "", 7125);
    CHECK(has(page, "<div class=pick data-ssid=\"Home\"><span>Home</span><small>strong &middot; "
                    "secured</small></div>"));
    CHECK(has(page, "<div class=pick data-ssid=\"Cafe\"><span>Cafe</span><small>weak &middot; "
                    "open</small></div>"));
    CHECK(has(page, "Tap your network:"));
}

TEST_CASE("portal page orders networks strongest first and drops empty and repeated names",
          "[esp32][portal_page]") {
    const auto page = render_form_page("HelixScreen-AB12",
                                       {{"Weak", 20, true},
                                        {"", 99, true},
                                        {"Strong", 85, true},
                                        {"Strong", 30, true},
                                        {"Mid", 60, true}},
                                       "", 7125);
    CHECK(count(page, "class=pick") == 3);
    CHECK(page.find("data-ssid=\"Strong\"") < page.find("data-ssid=\"Mid\""));
    CHECK(page.find("data-ssid=\"Mid\"") < page.find("data-ssid=\"Weak\""));
    CHECK(has(page, "<small>good &middot; secured</small>"));
}

TEST_CASE("portal page never lets a network name out of its attribute or text",
          "[esp32][portal_page]") {
    const auto page = render_form_page("HelixScreen-AB12",
                                       {{"a\"><script>alert(1)</script>'x", 50, true}}, "", 7125);
    CHECK(has(page, "data-ssid=\"a&quot;&gt;&lt;script&gt;alert(1)&lt;/script&gt;&#39;x\""));
    CHECK(has(page, "<span>a&quot;&gt;&lt;script&gt;alert(1)&lt;/script&gt;&#39;x</span>"));
    CHECK_FALSE(has(page, "<script>alert"));
}

TEST_CASE("portal page with no networks still takes a typed name", "[esp32][portal_page]") {
    const auto page = render_form_page("HelixScreen-AB12", {}, "", 7125);
    CHECK(has(page, "No networks found. Type the name below."));
    CHECK(count(page, "class=pick") == 0);
    CHECK(has(page, "<input id=ssid name=ssid required"));
}

TEST_CASE("portal page has a show password button inside the password field",
          "[esp32][portal_page]") {
    const auto page = render_form_page("HelixScreen-AB12", {}, "", 7125);
    // A type=button: a plain <button> in the form would submit it.
    CHECK(has(page, "<button type=button class=eye id=showpw aria-label=\"Show password\""));
    CHECK(has(page, "name=password type=password"));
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

TEST_CASE("portal page dims the Connect button and relabels it while a join runs",
          "[esp32][portal_page]") {
    const auto page = render_form_page("HelixScreen-AB12", {}, "", 7125);
    CHECK(has(page, "button:disabled{opacity:"));
    CHECK(has(page, "go.disabled=b;go.textContent=b?'Connecting...':'Connect'"));
    // Submitting sets the busy state and a failed join clears it.
    CHECK(has(page, "e.preventDefault();busy(true)"));
    CHECK(has(page, "function fail(t){say(t,1);busy(false)}"));
}

TEST_CASE("portal page escapes the access point name it shows", "[esp32][portal_page]") {
    const auto page = render_form_page("a\"><b>", {}, "", 7125);
    CHECK(has(page, "data-ap=\"a&quot;&gt;&lt;b&gt;\""));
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

TEST_CASE("only a failed join carries text for the page", "[esp32][portal_page]") {
    CHECK(join_state_json(JoinPhase::Failed) != state_json(JoinPhase::Failed));
    CHECK(join_state_json(JoinPhase::Pending) == state_json(JoinPhase::Pending));
    CHECK(join_state_json(JoinPhase::Connected) == state_json(JoinPhase::Connected));
    CHECK(join_state_json(JoinPhase::Idle) == state_json(JoinPhase::Idle));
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
LoopStep step(JoinPhase p, bool connected, uint64_t now, uint64_t seen = 0, uint64_t told = 0,
              uint64_t started = 0) {
    return portal_loop_step(p, connected, now, seen, told, started);
}
} // namespace

TEST_CASE("the portal loop lingers for the page after a join succeeds", "[esp32][portal_page]") {
    // Station up while the manager's result is still queued: a success on its way.
    CHECK(step(JoinPhase::Pending, true, 10 * kSec, 10 * kSec) == LoopStep::Continue);
    CHECK(step(JoinPhase::Connected, true, 10 * kSec, 10 * kSec) == LoopStep::Continue);
    // Told: leaves once the answer has had time to go out, not before.
    CHECK(step(JoinPhase::Connected, true, 11 * kSec, 10 * kSec, 11 * kSec) == LoopStep::Continue);
    CHECK(step(JoinPhase::Connected, true, 11 * kSec + kToldLingerUs, 10 * kSec, 11 * kSec) ==
          LoopStep::Close);
    // Never told: the cap ends it.
    CHECK(step(JoinPhase::Connected, true, 10 * kSec + kConnectedShowCapUs - 1, 10 * kSec) ==
          LoopStep::Continue);
    CHECK(step(JoinPhase::Pending, true, 10 * kSec + kConnectedShowCapUs, 10 * kSec) ==
          LoopStep::Close);
}

TEST_CASE("the portal loop closes at once for a join the page did not start",
          "[esp32][portal_page]") {
    CHECK(step(JoinPhase::Idle, true, 10 * kSec, 10 * kSec) == LoopStep::Close);
    // A failed join whose station came up late: the panel is on WiFi, nothing to retry.
    CHECK(step(JoinPhase::Failed, true, 10 * kSec, 10 * kSec) == LoopStep::Close);
    CHECK(step(JoinPhase::Failed, false, 10 * kSec) == LoopStep::Continue);
    CHECK(step(JoinPhase::Idle, false, 10 * kSec) == LoopStep::Continue);
}

TEST_CASE("the portal loop gives up on a join that never reports", "[esp32][portal_page]") {
    const uint64_t t0 = 5 * kSec;
    CHECK(step(JoinPhase::Pending, false, t0 + 59 * kSec, 0, 0, t0) == LoopStep::Continue);
    CHECK(step(JoinPhase::Pending, false, t0 + 60 * kSec, 0, 0, t0) == LoopStep::GiveUp);
    // A connected station is a success on its way, not a stall.
    CHECK(step(JoinPhase::Pending, true, t0 + 60 * kSec, t0 + 59 * kSec, 0, t0) ==
          LoopStep::Continue);
}

TEST_CASE("a join result from an earlier attempt is not current", "[esp32][portal_page]") {
    CHECK(join_result_is_current(7, 7));
    CHECK_FALSE(join_result_is_current(6, 7));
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

TEST_CASE("a saved network that never joins brings the portal back after three boots",
          "[esp32][portal_page]") {
    using helix::esp::join_confirm::decide_boot;
    // The first three boots on a new, unconfirmed network retry quietly and are counted.
    for (uint32_t before : {0u, 1u, 2u}) {
        INFO(before);
        const auto d = decide_boot(true, false, before);
        CHECK_FALSE(d.open_portal);
        CHECK(d.boots_without_join == before + 1);
    }
    // The fourth boot follows three that ended without a join.
    CHECK(decide_boot(true, false, 3).open_portal);
    CHECK(decide_boot(true, false, 40).open_portal);
    CHECK(decide_boot(true, false, UINT32_MAX).boots_without_join == UINT32_MAX);
}

TEST_CASE("a confirmed network never reopens the portal and a missing one always does",
          "[esp32][portal_page]") {
    using helix::esp::join_confirm::decide_boot;
    for (uint32_t boots : {0u, 3u, 100u}) {
        INFO(boots);
        const auto d = decide_boot(true, true, boots);
        CHECK_FALSE(d.open_portal);
        CHECK(d.boots_without_join == 0);
        CHECK(decide_boot(false, false, boots).open_portal);
        CHECK(decide_boot(false, true, boots).open_portal);
    }
}

TEST_CASE("a failed portal join restores a network the portal opened over and erases none",
          "[esp32][portal_page]") {
    using helix::esp::join_confirm::Rollback;
    using helix::esp::join_confirm::rollback_for;
    CHECK(rollback_for(true) == Rollback::Restore);
    CHECK(rollback_for(false) == Rollback::Erase);
}

TEST_CASE("closing the portal under a pending join rolls the namespace back; otherwise leaves it",
          "[esp32][portal_page]") {
    using helix::esp::join_confirm::close_action_for;
    using helix::esp::join_confirm::CloseAction;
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

TEST_CASE("an unreadable joined flag counts as confirmed, so the boot is not counted",
          "[esp32][portal_page]") {
    using helix::esp::join_confirm::confirmed_from_flag_read;
    using helix::esp::join_confirm::decide_boot;
    using helix::esp::join_confirm::FlagRead;
    CHECK(confirmed_from_flag_read(FlagRead::Value, 1));
    CHECK_FALSE(confirmed_from_flag_read(FlagRead::Value, 0));
    CHECK_FALSE(confirmed_from_flag_read(FlagRead::NotFound, 0));
    const bool confirmed = confirmed_from_flag_read(FlagRead::Error, 0);
    const auto d = decide_boot(true, confirmed, 7);
    CHECK_FALSE(d.open_portal);
    CHECK(d.boots_without_join == 0);
}

TEST_CASE("portal page prefills the saved network name, escaped", "[esp32][portal_page]") {
    CHECK(has(render_form_page("HelixScreen-AB12", {}, "", 7125, "Home\"><b>"),
              "autocomplete=off value=\"Home&quot;&gt;&lt;b&gt;\">"));
    CHECK_FALSE(has(render_form_page("HelixScreen-AB12", {}, "", 7125),
                    "id=ssid name=ssid required autocapitalize=off autocomplete=off value="));
}
