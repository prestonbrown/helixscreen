// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_nav_manager.h"
#include "ui_overlay_ipv4_settings.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/scoped_runtime_config.h"
#include "../ui_test_utils.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "ipv4_config.h"
#include "runtime_config.h"

#include <array>
#include <cstdlib>
#include <lvgl.h>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix::net;

namespace {

Ipv4Form form(const char* address, const char* mask, const char* gateway, const char* dns) {
    return Ipv4Form{address, mask, gateway, dns};
}

Ipv4Config static_config(const char* address, int prefix, const char* gateway,
                         std::vector<std::string> dns) {
    Ipv4Config c;
    c.dhcp = false;
    c.address = address;
    c.prefix = prefix;
    c.gateway = gateway;
    c.dns = std::move(dns);
    return c;
}

} // namespace

// Address arithmetic

TEST_CASE("parse_netmask takes a dotted mask or CIDR", "[ipv4]") {
    REQUIRE(parse_netmask("255.255.255.0") == 24);
    REQUIRE(parse_netmask("255.255.254.0") == 23);
    REQUIRE(parse_netmask("255.255.255.255") == 32);
    REQUIRE(parse_netmask("128.0.0.0") == 1);
    REQUIRE(parse_netmask("0.0.0.0") == 0);
    REQUIRE(parse_netmask("/24") == 24);
    REQUIRE(parse_netmask("24") == 24);
    REQUIRE(parse_netmask(" /16 ") == 16);
    REQUIRE(parse_netmask("/32") == 32);
    REQUIRE(parse_netmask("/0") == 0);

    SECTION("non-contiguous masks are refused") {
        REQUIRE_FALSE(parse_netmask("255.0.255.0"));
        REQUIRE_FALSE(parse_netmask("255.255.255.1"));
        REQUIRE_FALSE(parse_netmask("0.255.255.255"));
    }
    SECTION("malformed CIDR is refused") {
        REQUIRE_FALSE(parse_netmask("/33"));
        REQUIRE_FALSE(parse_netmask("/"));
        REQUIRE_FALSE(parse_netmask("/-1"));
        REQUIRE_FALSE(parse_netmask("/2a"));
        REQUIRE_FALSE(parse_netmask(""));
        REQUIRE_FALSE(parse_netmask("255.255.255"));
    }
}

// Form validation

TEST_CASE("validate_ipv4_form builds the config or names the first bad field", "[ipv4]") {
    using P = Ipv4Problem;
    using F = Ipv4Field;
    struct Case {
        Ipv4Form form;
        P problem;
        F field;
    };
    constexpr const char* kDns = "1.1.1.1";
    const Case cases[] = {
        {form("192.168.1.50", "255.255.255.0", "192.168.1.1", kDns), P::None, F::None},
        {form("192.168.1.50", "/24", "192.168.1.1", "127.0.0.53"), P::None, F::None},
        // A DNS server outside the subnet is fine.
        {form("192.168.1.50", "/24", "192.168.1.1", "8.8.8.8"), P::None, F::None},
        {form("", "/24", "192.168.1.1", kDns), P::Empty, F::Address},
        {form("192.168.1", "/24", "192.168.1.1", kDns), P::NotAnAddress, F::Address},
        {form("127.0.0.5", "/8", "127.0.0.1", kDns), P::NotUsable, F::Address},
        {form("0.1.2.3", "/8", "0.0.0.1", kDns), P::NotUsable, F::Address},
        {form("224.0.0.5", "/24", "224.0.0.1", kDns), P::NotUsable, F::Address},
        {form("240.0.0.5", "/24", "240.0.0.1", kDns), P::NotUsable, F::Address},
        {form("192.168.1.50", "", "192.168.1.1", kDns), P::Empty, F::Netmask},
        {form("192.168.1.50", "255.0.255.0", "192.168.1.1", kDns), P::NotAMask, F::Netmask},
        {form("192.168.1.50", "/0", "192.168.1.1", kDns), P::NotAMask, F::Netmask},
        {form("192.168.1.0", "/24", "192.168.1.1", kDns), P::NetworkAddress, F::Address},
        {form("192.168.1.255", "/24", "192.168.1.1", kDns), P::BroadcastAddress, F::Address},
        {form("192.168.1.50", "/24", "", kDns), P::Empty, F::Gateway},
        {form("192.168.1.50", "/24", "192.168.2.1", kDns), P::GatewayOutsideSubnet, F::Gateway},
        {form("192.168.1.50", "/24", "192.168.1.255", kDns), P::BroadcastAddress, F::Gateway},
        {form("192.168.1.50", "/24", "192.168.1.0", kDns), P::NetworkAddress, F::Gateway},
        {form("192.168.1.50", "/24", "192.168.1.50", kDns), P::GatewayIsAddress, F::Gateway},
        {form("192.168.1.50", "/24", "192.168.1.1", ""), P::Empty, F::Dns},
        {form("192.168.1.50", "/24", "192.168.1.1", "dns.example"), P::NotAnAddress, F::Dns},
        {form("192.168.1.50", "/24", "192.168.1.1", "0.0.0.0"), P::NotUsable, F::Dns},
        {form("192.168.1.50", "/24", "192.168.1.1", "255.255.255.255"), P::NotUsable, F::Dns},
        // /32 has no room for a gateway; /31 is two hosts; /30 two between network and
        // broadcast; /1 is very wide and still bounds the gateway.
        {form("192.168.1.50", "/32", "192.168.1.1", kDns), P::GatewayOutsideSubnet, F::Gateway},
        {form("10.0.0.0", "/31", "10.0.0.1", kDns), P::None, F::None},
        {form("10.0.0.1", "/31", "10.0.0.0", kDns), P::None, F::None},
        {form("10.0.0.1", "/30", "10.0.0.2", kDns), P::None, F::None},
        {form("10.0.0.3", "/30", "10.0.0.2", kDns), P::BroadcastAddress, F::Address},
        {form("10.0.0.5", "/1", "100.0.0.1", kDns), P::None, F::None},
        {form("10.0.0.5", "/1", "192.168.0.1", kDns), P::GatewayOutsideSubnet, F::Gateway},
    };
    for (const auto& c : cases) {
        CAPTURE(c.form.address, c.form.netmask, c.form.gateway, c.form.dns);
        const auto v = validate_ipv4_form(c.form);
        CHECK(v.ok() == (c.problem == P::None));
        CHECK(v.problem == c.problem);
        CHECK(v.field == c.field);
    }

    const auto built =
        validate_ipv4_form(form("192.168.1.50", "255.255.255.0", "192.168.1.1", kDns));
    CHECK(built.config == static_config("192.168.1.50", 24, "192.168.1.1", {kDns}));
    // A CIDR mask and surrounding whitespace normalize.
    const auto trimmed = validate_ipv4_form(form(" 10.0.0.9", "/8", "10.0.0.1 ", " 10.0.0.1"));
    CHECK(trimmed.config == static_config("10.0.0.9", 8, "10.0.0.1", {"10.0.0.1"}));
}

TEST_CASE("ipv4_form_from_config pre-fills the dotted mask and first DNS", "[ipv4]") {
    const auto f =
        ipv4_form_from_config(static_config("10.1.2.3", 16, "10.1.0.1", {"9.9.9.9", "1.1.1.1"}));
    REQUIRE(f.address == "10.1.2.3");
    REQUIRE(f.netmask == "255.255.0.0");
    REQUIRE(f.gateway == "10.1.0.1");
    REQUIRE(f.dns == "9.9.9.9");

    const auto d = ipv4_form_from_config(Ipv4Config{});
    REQUIRE(d.address.empty());
    REQUIRE(d.netmask.empty());
    REQUIRE(d.dns.empty());
}

TEST_CASE("Ipv4Config equality compares every field", "[ipv4]") {
    const auto a = static_config("10.0.0.2", 24, "10.0.0.1", {"1.1.1.1"});
    REQUIRE(a == a);
    auto b = a;
    b.prefix = 23;
    REQUIRE(a != b);
    b = a;
    b.dns.push_back("8.8.8.8");
    REQUIRE(a != b);
    b = a;
    b.dhcp = true;
    REQUIRE(a != b);
    // Static fields are noise on a DHCP config, but DNS is kept.
    Ipv4Config d1, d2;
    d1.address = "1.2.3.4";
    REQUIRE(d1 == d2);
    d2.dns = {"1.1.1.1"};
    REQUIRE(d1 != d2);
}

// NetworkManager

TEST_CASE("nm_active_uuid_for_device and nm_uuid_is_active read the active rows", "[ipv4]") {
    const std::string out = "aaaa-1111:eth0\n"
                            "bbbb-2222:wlan0\n"
                            "cccc-3333:\n";
    REQUIRE(nm_active_uuid_for_device(out, "wlan0") == "bbbb-2222");
    REQUIRE(nm_active_uuid_for_device(out, "eth0") == "aaaa-1111");
    REQUIRE(nm_active_uuid_for_device(out, "eth1").empty());
    REQUIRE(nm_active_uuid_for_device("", "wlan0").empty());
    REQUIRE(nm_active_uuid_for_device(out, "").empty());
    CHECK(nm_uuid_is_active(out, "bbbb-2222"));
    CHECK_FALSE(nm_uuid_is_active(out, "cccc-3333"));
    CHECK_FALSE(nm_uuid_is_active(out, "dddd-4444"));
    CHECK_FALSE(nm_uuid_is_active(out, ""));
}

TEST_CASE("nm_parse_ipv4 reads manual and auto profiles", "[ipv4]") {
    SECTION("manual") {
        const auto c = nm_parse_ipv4("ipv4.method:manual\n"
                                     "ipv4.addresses:192.168.1.50/24\n"
                                     "ipv4.gateway:192.168.1.1\n"
                                     "ipv4.dns:1.1.1.1,8.8.8.8\n");
        REQUIRE(c);
        REQUIRE(*c == static_config("192.168.1.50", 24, "192.168.1.1", {"1.1.1.1", "8.8.8.8"}));
    }
    SECTION("auto with no DNS, in both empty spellings") {
        const auto c =
            nm_parse_ipv4("ipv4.method:auto\nipv4.addresses:\nipv4.gateway:--\nipv4.dns:\n");
        REQUIRE(c);
        REQUIRE(c->dhcp);
        REQUIRE(c->dns.empty());
    }
    SECTION("auto keeps a manual DNS override") {
        const auto c = nm_parse_ipv4("ipv4.method:auto\nipv4.dns:9.9.9.9\n");
        REQUIRE(c);
        REQUIRE(c->dhcp);
        REQUIRE(c->dns == std::vector<std::string>{"9.9.9.9"});
    }
    SECTION("only the first of several addresses is the config") {
        const auto c = nm_parse_ipv4("ipv4.method:manual\nipv4.addresses:10.0.0.2/8, 10.0.0.3/8\n"
                                     "ipv4.gateway:10.0.0.1\n");
        REQUIRE(c);
        REQUIRE(c->address == "10.0.0.2");
        REQUIRE(c->prefix == 8);
    }
    SECTION("other methods and broken profiles are not a config") {
        REQUIRE_FALSE(nm_parse_ipv4("ipv4.method:shared\n"));
        REQUIRE_FALSE(nm_parse_ipv4("ipv4.method:disabled\n"));
        REQUIRE_FALSE(nm_parse_ipv4("ipv4.method:manual\nipv4.addresses:\n"));
        REQUIRE_FALSE(nm_parse_ipv4("ipv4.method:manual\nipv4.addresses:10.0.0.2\n"));
        REQUIRE_FALSE(nm_parse_ipv4(""));
    }
}

TEST_CASE("nm_ipv4_modify_argv writes manual and auto", "[ipv4]") {
    using V = std::vector<std::string>;
    REQUIRE(nm_ipv4_show_argv("u-1") == V{"-t", "-f",
                                          "ipv4.method,ipv4.addresses,ipv4.gateway,ipv4.dns",
                                          "connection", "show", "uuid", "u-1"});

    REQUIRE(nm_ipv4_modify_argv(
                "u-1", static_config("192.168.1.50", 24, "192.168.1.1", {"1.1.1.1", "8.8.8.8"})) ==
            V{"connection", "modify", "uuid", "u-1", "ipv4.method", "manual", "ipv4.addresses",
              "192.168.1.50/24", "ipv4.gateway", "192.168.1.1", "ipv4.dns", "1.1.1.1,8.8.8.8"});

    Ipv4Config dhcp;
    dhcp.dns = {"9.9.9.9"};
    REQUIRE(nm_ipv4_modify_argv("u-1", dhcp) == V{"connection", "modify", "uuid", "u-1",
                                                  "ipv4.method", "auto", "ipv4.addresses", "",
                                                  "ipv4.gateway", "", "ipv4.dns", "9.9.9.9"});
}

// Confirm-or-revert

TEST_CASE("Ipv4RevertCountdown counts whole seconds on the caller's clock", "[ipv4]") {
    Ipv4RevertCountdown c;
    REQUIRE_FALSE(c.running());
    REQUIRE(c.seconds_left(0) == 0);
    REQUIRE_FALSE(c.expired(0));

    c.start(1000);
    REQUIRE(c.running());
    REQUIRE(c.seconds_left(1000) == kIpv4ConfirmSeconds);
    REQUIRE(c.seconds_left(1001) == kIpv4ConfirmSeconds);
    REQUIRE(c.seconds_left(2000) == kIpv4ConfirmSeconds - 1);
    REQUIRE(c.seconds_left(1000 + 59'001) == 1);
    REQUIRE_FALSE(c.expired(1000 + 59'999));
    REQUIRE(c.expired(1000 + 60'000));
    REQUIRE(c.seconds_left(1000 + 60'000) == 0);

    c.stop();
    REQUIRE_FALSE(c.expired(1000 + 90'000));

    SECTION("a tick wrap mid-countdown is harmless") {
        Ipv4RevertCountdown w;
        w.start(0xFFFFFC18u, 5); // 1000 ms before the wrap
        REQUIRE(w.seconds_left(0xFFFFFFFFu) == 5);
        REQUIRE(w.seconds_left(3000) == 1);
        REQUIRE_FALSE(w.expired(3999));
        REQUIRE(w.expired(4000));
    }
}

TEST_CASE("PendingIpv4Revert encodes and decodes", "[ipv4]") {
    PendingIpv4Revert p;
    p.link = Ipv4Link::Ethernet;
    p.previous = static_config("10.0.0.2", 8, "10.0.0.1", {"10.0.0.1", "1.1.1.1"});
    p.owner = "run-1";
    p.snapshot = {"networkmanager", "eth0", "u-1", "ipv4.method:manual\n", "w"};
    const auto back = decode_pending_ipv4_revert(encode_pending_ipv4_revert(p));
    REQUIRE(back);
    REQUIRE(back->link == Ipv4Link::Ethernet);
    REQUIRE(back->previous == p.previous);
    REQUIRE(back->owner == "run-1");
    REQUIRE(back->snapshot.profile == "u-1");
    REQUIRE(back->snapshot.iface == "eth0");
    REQUIRE(back->snapshot.original == p.snapshot.original);

    SECTION("configs the form refuses but a system holds come back") {
        for (const auto& held :
             {static_config("10.0.0.5", 24, "", {}), static_config("10.0.0.5", 32, "", {"1.1.1.1"}),
              static_config("10.0.0.5", 24, "192.168.9.1", {})}) {
            p.previous = held;
            const auto again = decode_pending_ipv4_revert(encode_pending_ipv4_revert(p));
            REQUIRE(again);
            CHECK(again->previous == held);
        }
    }
    SECTION("what the previous config holds never decides whether it loads") {
        p.previous = static_config("10.0.0.5", 0, "", {"192.168.0.1", "fd51:42f8:caae:d92e::1"});
        const auto again = decode_pending_ipv4_revert(encode_pending_ipv4_revert(p));
        REQUIRE(again);
        CHECK(again->previous == p.previous);
    }
    SECTION("a record from a store this build lacks goes unused, never half-read") {
        CHECK_FALSE(decode_pending_ipv4_revert(
            R"({"link":"wifi","store":"dhcpcd","iface":"wlan0","original_b64":"aG9zdG5hbWUK"})"));
        CHECK_FALSE(decode_pending_ipv4_revert(
            R"({"link":"ethernet","store":"networkmanager","iface":"eth0","profile":"u-1",)"
            R"("original_b64":"aXB2NC5tZXRob2Q6bWFudWFsCg=="})"));
        CHECK(decode_pending_ipv4_revert(R"({"link":"wifi","store":"dhcpcd","failed":true})"));
    }

    PendingIpv4Revert d;
    d.previous.dns = {"9.9.9.9"};
    d.snapshot = mock_ipv4_snapshot(Ipv4Link::Wifi);
    const auto dback = decode_pending_ipv4_revert(encode_pending_ipv4_revert(d));
    REQUIRE(dback);
    REQUIRE(dback->link == Ipv4Link::Wifi);
    REQUIRE(dback->previous == d.previous);

    SECTION("anything unreadable is no record") {
        REQUIRE_FALSE(decode_pending_ipv4_revert(""));
        REQUIRE_FALSE(decode_pending_ipv4_revert("{not json"));
        REQUIRE_FALSE(decode_pending_ipv4_revert("[]"));
        REQUIRE_FALSE(decode_pending_ipv4_revert(R"({"link":"bluetooth","dhcp":true})"));
        REQUIRE_FALSE(decode_pending_ipv4_revert(R"({"link":"wifi"})"));
        // A record with nothing a restore could use.
        REQUIRE_FALSE(decode_pending_ipv4_revert(R"({"link":"wifi","store":"networkmanager"})"));
        REQUIRE_FALSE(decode_pending_ipv4_revert(R"({"link":"wifi","store":"zeroconf"})"));
    }
}

// Restore targets (prestonbrown/helixscreen#1900 review)

TEST_CASE("nm_inactive_profile_for_link picks the newest idle profile of the link's type",
          "[ipv4]") {
    const std::string out = "e-old:802-3-ethernet:100:\n"
                            "e-new:802-3-ethernet:300:\n"
                            "e-up:802-3-ethernet:900:eth1\n"
                            "w-1:802-11-wireless:500:\n";
    CHECK(nm_inactive_profile_for_link(out, Ipv4Link::Ethernet) == "e-new");
    CHECK(nm_inactive_profile_for_link(out, Ipv4Link::Wifi) == "w-1");
    CHECK(nm_inactive_profile_for_link("", Ipv4Link::Wifi).empty());
}

TEST_CASE("NetworkManager values restore exactly, lists intact", "[ipv4]") {
    const std::string shown = "ipv4.method:manual\n"
                              "ipv4.addresses:10.0.0.2/8,10.0.0.3/8\n"
                              "ipv4.gateway:--\n"
                              "ipv4.dns:1.1.1.1,9.9.9.9\n";
    const NmIpv4Values v = nm_decode_values(nm_encode_values(nm_parse_ipv4_values(shown)));
    using V = std::vector<std::string>;
    CHECK(nm_ipv4_restore_argv("u-1", v) == V{"connection", "modify", "uuid", "u-1", "ipv4.method",
                                              "manual", "ipv4.addresses", "10.0.0.2/8,10.0.0.3/8",
                                              "ipv4.gateway", "", "ipv4.dns", "1.1.1.1,9.9.9.9"});
}

TEST_CASE("Ipv4RevertRetry ends: retries fast failures, then gives up", "[ipv4]") {
    using Step = Ipv4RevertRetry::Step;
    Ipv4RevertRetry r;
    r.start(1000);
    CHECK(r.tick(1000, false) == Step::Attempt);
    CHECK(r.tick(1000 + kIpv4RetryEveryMs - 1, false) == Step::Wait);
    // Every attempt failing at once: the window still ends in GiveUp.
    uint32_t now = 1000;
    Step last = Step::Wait;
    while (now < 1000 + kIpv4RetryForMs + 2 * kIpv4RetryEveryMs && last != Step::GiveUp) {
        now += 1000;
        last = r.tick(now, false);
    }
    CHECK(last == Step::GiveUp);
    CHECK(now <= 1000 + kIpv4RetryForMs);

    SECTION("nothing is tried while a job holds the machine, and the window restarts") {
        Ipv4RevertRetry j;
        j.start(0);
        CHECK(j.tick(0, true) == Step::Wait);
        CHECK(j.tick(kIpv4RetryForMs + 10, true) == Step::Wait);
        CHECK(j.tick(kIpv4RetryForMs + 20, false) == Step::Attempt);
    }
}

TEST_CASE("Ipv4JobHold: a job stops counting once the connection has been down a while", "[ipv4]") {
    Ipv4JobHold h;
    h.sample(true, 0);
    CHECK(h.holds(true, 0));
    CHECK_FALSE(h.holds(false, 0));

    h.sample(false, 1000);
    // A later sample of the same outage does not restart its clock.
    h.sample(false, 1000 + kIpv4StaleJobMs / 2);
    CHECK(h.holds(true, 1000 + kIpv4StaleJobMs - 1));
    CHECK_FALSE(h.holds(true, 1000 + kIpv4StaleJobMs));

    SECTION("a reconnect trusts the print state again") {
        h.sample(true, 1000 + kIpv4StaleJobMs);
        CHECK(h.holds(true, 1000 + kIpv4StaleJobMs));
        h.sample(false, 5 * kIpv4StaleJobMs);
        CHECK(h.holds(true, 5 * kIpv4StaleJobMs));
    }
}

TEST_CASE("nm_restore_step writes only over what the change wrote", "[ipv4]") {
    const NmIpv4Values original{"manual", "10.0.0.2/24,10.0.0.3/24", "10.0.0.1", "1.1.1.1"};
    const NmIpv4Values written = nm_values_for(Ipv4Config{});
    CHECK(nm_restore_step(written, original, written) == RestoreStep::Write);
    CHECK(nm_restore_step({"manual", "10.0.0.2/24, 10.0.0.3/24", "10.0.0.1", "1.1.1.1"}, original,
                          written) == RestoreStep::AlreadyThere);
    CHECK(nm_restore_step({"manual", "10.9.9.9/24", "10.9.9.1", ""}, original, written) ==
          RestoreStep::Refuse);
}

TEST_CASE("Ipv4ChangeFlow: Keep makes a change final, everything else reverts", "[ipv4]") {
    using A = Ipv4ChangeFlow::Action;
    const auto was = static_config("10.0.0.2", 24, "10.0.0.1", {"1.1.1.1"});
    const auto next = static_config("10.0.0.9", 24, "10.0.0.1", {"1.1.1.1"});
    Ipv4ChangeFlow f;
    CHECK(f.begin(was, was) == A::Close);
    REQUIRE(f.begin(was, next) == A::Apply);
    CHECK(f.begin(was, next) == A::None); // one change at a time

    SECTION("keep") {
        REQUIRE(f.applied(Ipv4Result::Status::Ok, 0, false) == A::ShowKeepPrompt);
        CHECK(f.keep() == A::Kept);
        CHECK(f.state() == Ipv4ChangeFlow::State::Idle);
        CHECK(f.reject() == A::None);
    }
    SECTION("the countdown runs out") {
        REQUIRE(f.applied(Ipv4Result::Status::Ok, 1000, false) == A::ShowKeepPrompt);
        CHECK(f.tick(1000 + kIpv4ConfirmSeconds * 1000 - 1) == A::None);
        CHECK(f.tick(1000 + kIpv4ConfirmSeconds * 1000) == A::Revert);
        CHECK(f.keep() == A::None); // too late
        CHECK(f.reverted(true) == A::Restored);
    }
    SECTION("Revert now or a dismissal") {
        REQUIRE(f.applied(Ipv4Result::Status::Ok, 0, false) == A::ShowKeepPrompt);
        CHECK(f.reject() == A::Revert);
        CHECK(f.reject() == A::None);
        CHECK(f.reverted(false) == A::RestoreFailed);
        CHECK(f.state() == Ipv4ChangeFlow::State::Idle);
    }
    SECTION("a failed apply reverts") {
        CHECK(f.applied(Ipv4Result::Status::Failed, 0, false) == A::Revert);
    }
    SECTION("an answer after Back still asks Keep") {
        CHECK(f.applied(Ipv4Result::Status::Ok, 0, false) == A::ShowKeepPrompt);
    }
    SECTION("leaving mid-apply asks for the revert and stops an apply not started") {
        CHECK(f.teardown() == A::Revert);
        CHECK(f.abandoned()->load());
        CHECK(f.applied(Ipv4Result::Status::Ok, 0, false) == A::None);
    }
    SECTION("a refused change reverts nothing") {
        CHECK(f.applied(Ipv4Result::Status::Refused, 0, false) == A::NotApplied);
        CHECK(f.state() == Ipv4ChangeFlow::State::Idle);
    }
    SECTION("an answer while a print holds the machine keeps it, no dialog") {
        CHECK(f.applied(Ipv4Result::Status::Ok, 0, true) == A::KeptForJob);
    }
    SECTION("a print starting while asked keeps the change") {
        CHECK(f.job_started() == A::None); // still applying
        REQUIRE(f.applied(Ipv4Result::Status::Ok, 0, false) == A::ShowKeepPrompt);
        CHECK(f.job_started() == A::KeptForJob);
        CHECK(f.tick(kIpv4ConfirmSeconds * 1000) == A::None); // no revert after
        CHECK(f.job_started() == A::None);
    }
    SECTION("leaving while asked reverts") {
        REQUIRE(f.applied(Ipv4Result::Status::Ok, 0, false) == A::ShowKeepPrompt);
        CHECK(f.teardown() == A::Revert);
    }
}

// IPv4 settings' Apply in the header: its tap reaches the form check.

using namespace helix;

namespace {

bool shown(lv_obj_t* obj) {
    for (lv_obj_t* p = obj; p != nullptr; p = lv_obj_get_parent(p)) {
        if (lv_obj_is_hidden(p)) {
            return false;
        }
    }
    return true;
}

class Ipv4ApplyFixture : public LVGLUITestFixture {
  protected:
    ScopedRuntimeConfig scoped_config_;

    Ipv4ApplyFixture() {
        get_runtime_config()->test_mode = true;
        get_runtime_config()->use_real_wifi = false;
        get_runtime_config()->use_real_ethernet = false;
        for (auto& p : panels_) {
            p = lv_obj_create(lv_screen_active());
        }
        NavigationManager::instance().set_panels(panels_.data());
    }

    ~Ipv4ApplyFixture() override {
        UITest::cleanup();
        close();
    }

    void settle() {
        for (int i = 0; i < 5; ++i) {
            helix::ui::UpdateQueue::instance().drain();
            process_lvgl(50);
        }
    }

    void close() {
        for (lv_obj_t* orphan : StaticPanelRegistry::instance().destroy_all()) {
            lv_obj_delete(orphan);
        }
        settle();
    }

    lv_obj_t* find(const char* name) {
        lv_obj_t* obj = lv_obj_find_by_name(lv_screen_active(), name);
        REQUIRE(obj != nullptr);
        return obj;
    }

    lv_subject_t* subject(const char* name) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, name);
        REQUIRE(s != nullptr);
        return s;
    }

    /// Opens the Ethernet form and waits for the mock's settings to load.
    void open_form() {
        settings::get_ipv4_settings_overlay().open(lv_screen_active(), net::Ipv4Link::Ethernet,
                                                   "192.168.1.50");
        settle();
        REQUIRE(wait_until([this] { return lv_subject_get_int(subject("ipv4_busy")) == 0; }));
        settle();
        lv_obj_update_layout(lv_screen_active());
        UITest::init(lv_screen_active());
    }

    std::array<lv_obj_t*, kUiPanelCount> panels_{};
};

} // namespace

TEST_CASE_METHOD(Ipv4ApplyFixture, "IPv4 Apply in the header is shown and its tap checks the form",
                 "[ipv4][save_header]") {
    open_form();
    lv_obj_t* apply = find("ipv4_apply_btn");
    CHECK(shown(apply));
    CHECK(shown(find("ipv4_dhcp_btn")));

    // A malformed address: the tap reaches the form check, which names it.
    lv_subject_set_string(subject("ipv4_address"), "999.1.1.1");
    REQUIRE(std::string(lv_subject_get_string(subject("ipv4_error"))).empty());
    REQUIRE(UITest::click(apply));
    settle();
    CHECK_FALSE(std::string(lv_subject_get_string(subject("ipv4_error"))).empty());
}

TEST_CASE("ipv4_keep_unshown keeps the DNS servers the form cannot show", "[ipv4]") {
    const auto current = static_config("10.0.0.2", 24, "10.0.0.1", {"1.1.1.1", "9.9.9.9"});
    CHECK(ipv4_keep_unshown(current, static_config("10.0.0.2", 24, "10.0.0.1", {"1.1.1.1"})) ==
          current);
    CHECK(ipv4_keep_unshown(current, static_config("10.0.0.2", 24, "10.0.0.1", {"8.8.8.8"})).dns ==
          std::vector<std::string>{"8.8.8.8"});
}
