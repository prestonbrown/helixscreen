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
    const auto page = render_form_page({{"Home", 90, true}, {"Cafe", 40, false}}, "", "", 7125);
    CHECK(has(page, "<div class=pick data-ssid=\"Home\"><span>Home</span><small>strong &middot; "
                    "secured</small></div>"));
    CHECK(has(page, "<div class=pick data-ssid=\"Cafe\"><span>Cafe</span><small>weak &middot; "
                    "open</small></div>"));
    CHECK(has(page, "Tap your network:"));
}

TEST_CASE("portal page orders networks strongest first and drops empty and repeated names",
          "[esp32][portal_page]") {
    const auto page = render_form_page({{"Weak", 20, true},
                                        {"", 99, true},
                                        {"Strong", 85, true},
                                        {"Strong", 30, true},
                                        {"Mid", 60, true}},
                                       "", "", 7125);
    CHECK(count(page, "class=pick") == 3);
    CHECK(page.find("data-ssid=\"Strong\"") < page.find("data-ssid=\"Mid\""));
    CHECK(page.find("data-ssid=\"Mid\"") < page.find("data-ssid=\"Weak\""));
    CHECK(has(page, "<small>good &middot; secured</small>"));
}

TEST_CASE("portal page never lets a network name out of its attribute or text",
          "[esp32][portal_page]") {
    const auto page =
        render_form_page({{"a\"><script>alert(1)</script>'x", 50, true}}, "", "", 7125);
    CHECK(has(page, "data-ssid=\"a&quot;&gt;&lt;script&gt;alert(1)&lt;/script&gt;&#39;x\""));
    CHECK(has(page, "<span>a&quot;&gt;&lt;script&gt;alert(1)&lt;/script&gt;&#39;x</span>"));
    CHECK_FALSE(has(page, "<script>alert"));
}

TEST_CASE("portal page with no networks still takes a typed name", "[esp32][portal_page]") {
    const auto page = render_form_page({}, "", "", 7125);
    CHECK(has(page, "No networks found. Type the name below."));
    CHECK(count(page, "class=pick") == 0);
    CHECK(has(page, "<input id=ssid name=ssid required"));
}

TEST_CASE("portal page has a show password checkbox for the password field",
          "[esp32][portal_page]") {
    const auto page = render_form_page({}, "", "", 7125);
    CHECK(has(page, "<label class=chk><input type=checkbox id=showpw>Show password</label>"));
    CHECK(has(page, "name=password type=password"));
    CHECK(has(page, "this.checked?'text':'password'"));
}

TEST_CASE("portal page host field starts blank for loopback and keeps a real host",
          "[esp32][portal_page]") {
    for (const char* loop : {"127.0.0.1", "127.1.2.3", "localhost", "LocalHost", "::1"}) {
        INFO(loop);
        CHECK(has(render_form_page({}, "", loop, 7125),
                  "placeholder=\"e.g. 192.168.1.50\" value=\"\">"));
    }
    CHECK(has(render_form_page({}, "", "192.168.1.50", 7125), "value=\"192.168.1.50\">"));
    CHECK(has(render_form_page({}, "", "voron.local", 7125), "value=\"voron.local\">"));
    CHECK_FALSE(is_loopback_host("127example.com"));
    CHECK_FALSE(is_loopback_host(""));
}

TEST_CASE("portal page shows an error escaped and keeps the form fields", "[esp32][portal_page]") {
    const auto page = render_form_page({}, "bad <b>", "", 7125);
    CHECK(has(page, "<p class=\"msg err\">bad &lt;b&gt;</p>"));
    CHECK(has(page, "<form method=\"POST\" action=\"/save\">"));
    CHECK(has(page, "name=tz_jan"));
    CHECK(has(page, "name=port type=number inputmode=numeric value=\"7125\""));
}
