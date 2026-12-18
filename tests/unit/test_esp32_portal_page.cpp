// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// TEST_MIRROR_OK: exercises the shipped ESP32 header unmodified (firmware/ is not scanned).
//
// Under test: the K-Touch setup portal's page, as a phone receives it
//             (firmware/helixscreen-esp32/components/helixapp/portal_page.h).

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

TEST_CASE("portal page has a show password checkbox for the password field",
          "[esp32][portal_page]") {
    const auto page = render_form_page("HelixScreen-AB12", {}, "", 7125);
    CHECK(has(page, "<label class=chk><input type=checkbox id=showpw>Show password</label>"));
    CHECK(has(page, "name=password type=password"));
    CHECK(has(page, "this.checked?'text':'password'"));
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
    CHECK_FALSE(is_loopback_host("127example.com"));
    CHECK_FALSE(is_loopback_host(""));
}

TEST_CASE("portal page keeps the fields the save needs and submits by fetch",
          "[esp32][portal_page]") {
    const auto page = render_form_page("HelixScreen-AB12", {}, "", 7125);
    CHECK(has(page, "<form id=f method=\"POST\" action=\"/save\">"));
    CHECK(has(page, "name=tz_jan"));
    CHECK(has(page, "name=port type=number inputmode=numeric value=\"7125\""));
    CHECK(has(page, "f.onsubmit=function(e){e.preventDefault();go.disabled=true;"
                    "say('Connecting...');"));
    CHECK(has(page, "fetch('/save'"));
    CHECK(has(page, "fetch('/state')"));
    CHECK(has(page, "if(s.state=='failed'){fail(s.error)}else poll(0,0)"));
    CHECK(has(page, "function fail(t){say(t,1);go.disabled=false}"));
    CHECK(has(page, "<button type=submit id=go>Connect</button>"));
}

TEST_CASE("portal page says what happened to the join", "[esp32][portal_page]") {
    const auto page = render_form_page("HelixScreen-AB12", {}, "", 7125);
    CHECK(has(page, "Connected. The panel is on your network now."));
    CHECK(has(page, "Lost the panel. Rejoin '+d.querySelector('main').getAttribute('data-ap')+' "
                    "and reload."));
    CHECK(has(page, "<main class=wrap data-ap=\"HelixScreen-AB12\">"));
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

TEST_CASE("a failed join names what to check", "[esp32][portal_page]") {
    CHECK(std::string(failure_message(JoinFailure::BadCredentials)) ==
          "Could not connect. Check the name and password.");
    CHECK(std::string(failure_message(JoinFailure::Other)) ==
          "Could not connect. Check the name and password.");
    CHECK(std::string(failure_message(JoinFailure::NetworkNotFound)) ==
          "Could not find that network. Check the name.");
}

TEST_CASE("a join whose result never arrives is given up on", "[esp32][portal_page]") {
    CHECK_FALSE(join_gave_up(JoinPhase::Pending, kJoinGiveUpMs - 1));
    CHECK(join_gave_up(JoinPhase::Pending, kJoinGiveUpMs));
    CHECK_FALSE(join_gave_up(JoinPhase::Connected, kJoinGiveUpMs * 2));
    CHECK_FALSE(join_gave_up(JoinPhase::Failed, kJoinGiveUpMs * 2));
    CHECK_FALSE(join_gave_up(JoinPhase::Idle, kJoinGiveUpMs * 2));
}
