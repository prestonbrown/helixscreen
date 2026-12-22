// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../mocks/mock_mdns_discovery.h"
#include "core/update_queue.h"
#include "lan_sweep.h"
#include "printer_discovery_list.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

constexpr uint32_t ip(uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    return (a << 24) | (b << 16) | (c << 8) | d;
}

LocalIpv4 net(uint32_t address, uint32_t netmask) {
    return LocalIpv4{address, netmask};
}

void drain() {
    helix::ui::UpdateQueue::instance().drain();
}

/// Drain the UI queue until @p done or two seconds pass.
template <typename F> bool pump_until(F done) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!done()) {
        if (std::chrono::steady_clock::now() > deadline) {
            return false;
        }
        drain();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    drain();
    return true;
}

} // namespace

// Which addresses a sweep asks

TEST_CASE("LAN sweep: asks every host of our private /24 or narrower network", "[lan_sweep]") {
    struct Row {
        uint32_t address, netmask;
        const char* first; ///< nullptr: not swept
        const char* last;
        size_t count;
    };
    const uint32_t m24 = ip(255, 255, 255, 0);
    const Row rows[] = {
        {ip(192, 168, 1, 42), m24, "192.168.1.1", "192.168.1.254", 254},
        // A wider network is narrowed to our /24.
        {ip(10, 4, 7, 9), ip(255, 0, 0, 0), "10.4.7.1", "10.4.7.254", 254},
        {ip(172, 16, 5, 9), ip(255, 255, 0, 0), "172.16.5.1", "172.16.5.254", 254},
        {ip(192, 168, 1, 42), ip(255, 255, 255, 128), "192.168.1.1", "192.168.1.126", 126},
        {ip(8, 8, 8, 8), m24, nullptr, nullptr, 0},
        {ip(172, 32, 0, 5), m24, nullptr, nullptr, 0},
        {ip(192, 169, 1, 5), m24, nullptr, nullptr, 0},
        {0, 0, nullptr, nullptr, 0},
    };
    for (const Row& row : rows) {
        CAPTURE(row.address, row.netmask);
        const auto hosts = lan_sweep_hosts(net(row.address, row.netmask));
        REQUIRE(hosts.size() == row.count);
        if (row.first) {
            CHECK(hosts.front() == row.first);
            CHECK(hosts.back() == row.last);
        }
    }
    // A printer running HelixScreen lists its own Moonraker.
    const auto ours = lan_sweep_hosts(net(ip(192, 168, 1, 42), m24));
    CHECK(std::find(ours.begin(), ours.end(), "192.168.1.42") != ours.end());
}

// What counts as Moonraker

TEST_CASE("LAN sweep: only Moonraker's /server/info answer counts", "[lan_sweep]") {
    const std::string moonraker = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n\r\n"
                                  R"({"result":{"klippy_connected":true,"klippy_state":"ready",)"
                                  R"("components":["file_manager"],"moonraker_version":"v0.9.3"}})";
    CHECK(is_moonraker_server_info_response(moonraker));

    // A printer firmware that blanks the version still carries Moonraker's fields.
    CHECK(is_moonraker_server_info_response(
        "HTTP/1.0 200 OK\r\n\r\n"
        R"({"result":{"klippy_state":"ready","components":[],"moonraker_version":"?"}})"));

    CHECK_FALSE(is_moonraker_server_info_response(
        "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\n\r\n<html>Router login</html>"));
    CHECK_FALSE(is_moonraker_server_info_response(
        "HTTP/1.1 404 Not Found\r\n\r\n"
        R"({"result":{"klippy_state":"ready","components":[],"moonraker_version":"x"}})"));
    CHECK_FALSE(is_moonraker_server_info_response("HTTP/1.1 200 OK\r\n\r\n"
                                                  R"({"result":{"status":"ok"}})"));
    CHECK_FALSE(is_moonraker_server_info_response("HTTP/1.1 200 OK\r\n\r\n"
                                                  R"({"result":"moonraker_version"})"));
    CHECK_FALSE(is_moonraker_server_info_response(""));

    // Moonraker behind its login still counts; another server's 401 does not.
    CHECK(is_moonraker_server_info_response(
        "HTTP/1.1 401 Unauthorized\r\n\r\n"
        R"({"error": {"code": 401, "message": "Unauthorized", "traceback": ""}})"));
    CHECK(is_moonraker_server_info_response("HTTP/1.1 403 Forbidden\r\n\r\n"
                                            R"({"error":{"code":403,"message":"Forbidden"}})"));
    CHECK(read_server_info_response("HTTP/1.1 401 Unauthorized\r\n\r\n"
                                    R"({"error": {"code": 401, "message": "Unauthorized"}})")
              .login_required);
    CHECK_FALSE(read_server_info_response(moonraker).login_required);
    CHECK_FALSE(is_moonraker_server_info_response(
        "HTTP/1.1 401 Unauthorized\r\n\r\n<html>Router login</html>"));
    CHECK_FALSE(
        is_moonraker_server_info_response("HTTP/1.1 404 Not Found\r\n\r\n"
                                          R"({"error":{"code":404,"message":"Not Found"}})"));

    // Only the result object's own keys count.
    CHECK_FALSE(
        is_moonraker_server_info_response("HTTP/1.1 200 OK\r\n\r\n"
                                          R"({"result":{"inner":{"moonraker_version":"x"}}})"));
    CHECK_FALSE(is_moonraker_server_info_response(
        "HTTP/1.1 200 OK\r\n\r\n"
        R"({"result":{"inner":{"a":1,"moonraker_version":"x"}}})"));
    CHECK_FALSE(is_moonraker_server_info_response(
        "HTTP/1.1 200 OK\r\n\r\n"
        R"({"result":{"note":"moonraker_version","list":["klippy_state","components"]}})"));
    CHECK_FALSE(
        is_moonraker_server_info_response("HTTP/1.1 200 OK\r\n\r\n"
                                          R"({"other":{"moonraker_version":"x"},"result":{}})"));
    CHECK(is_moonraker_server_info_response(
        "HTTP/1.1 200 OK\r\n\r\n"
        R"({"result":{"note":"a \"quoted\" {brace}","moonraker_version":"v1"}})"));
    CHECK_FALSE(is_moonraker_server_info_response("HTTP/1.1 200 OK\r\n\r\n{\"result\":"));
}

// Merging with mDNS, and the dropdown

TEST_CASE("Printer discovery: one entry per address, mDNS's name kept", "[lan_sweep]") {
    const std::vector<DiscoveredPrinter> mdns = {
        {"voron", "voron.local", "192.168.1.112", 7125, ""}};
    const std::vector<DiscoveredPrinter> sweep = {{"", "", "192.168.1.112", 7125, ""},
                                                  {"", "", "192.168.1.52", 80, ""},
                                                  {"", "", "192.168.1.52", 80, ""}};
    const auto merged = merge_discovered_printers(mdns, sweep);
    REQUIRE(merged.size() == 2);
    CHECK(merged[0].name == "voron");
    CHECK(merged[1].ip_address == "192.168.1.52");
    CHECK(merged[1].port == 80);

    CHECK(discovered_printer_label(merged[0]) == "voron (192.168.1.112)");
    CHECK(discovered_printer_label(merged[1]) == "192.168.1.52:80");
}

TEST_CASE("Printer discovery: a row names the host, then the model, then the address",
          "[lan_sweep][discovery_dropdown]") {
    MdnsTxtFields txt;
    txt.model_name = "Voron 2.4";
    // mDNS names a printer that advertises a model after the model; the row still leads
    // with its host.
    CHECK(discovered_printer_label(
              make_discovered_printer("Voron 2.4", "voron.local", "192.168.1.50", 7125, txt)) ==
          "voron \u00b7 Voron 2.4 (192.168.1.50)");
    MdnsTxtFields product;
    product.product = "(Voron 2.4)";
    CHECK(discovered_printer_label(make_discovered_printer("(Voron 2.4)", "voron.local.",
                                                           "192.168.1.50", 7126, product)) ==
          "voron \u00b7 (Voron 2.4) (192.168.1.50:7126)");

    struct Case {
        DiscoveredPrinter printer;
        const char* want;
    };
    auto row = [](const char* name, const char* hostname, uint16_t port, const char* model) {
        DiscoveredPrinter p{name, hostname, "192.168.1.50", port, ""};
        p.model = model;
        return p;
    };
    const Case cases[] = {
        {row("voron", "voron.local", 7125, ""), "voron (192.168.1.50)"},
        // A sweep row: Klipper's hostname, no ".local".
        {row("", "voron", 7125, ""), "voron (192.168.1.50)"},
        {row("voron", "Voron.local", 7125, "voron"), "Voron (192.168.1.50)"},
        {row("Voron 2.4", "", 7125, "Voron 2.4"), "Voron 2.4 (192.168.1.50)"},
        {row("", "", 7125, "Voron 2.4"), "Voron 2.4 (192.168.1.50)"},
        {row("", "", 7126, ""), "192.168.1.50:7126"},
        {row("", "", 7125, ""), "192.168.1.50"},
    };
    for (const Case& c : cases) {
        CAPTURE(c.want);
        CHECK(discovered_printer_label(c.printer) == c.want);
    }
}

TEST_CASE("LAN sweep: Klipper's /printer/info gives the host's name", "[lan_sweep]") {
    const std::string info =
        "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n\r\n"
        "{\"result\": {\"state\": \"ready\", \"state_message\": \"Printer is ready\", "
        "\"hostname\": \"voron\", \"software_version\": \"v0.12.0\", "
        "\"cpu_info\": \"4 core ARMv7\", \"klipper_path\": \"/home/pi/klipper\"}}";
    CHECK(read_printer_info_hostname(info) == "voron");
    // Klipper not connected: Moonraker answers with an error, and there is no name.
    CHECK(read_printer_info_hostname("HTTP/1.1 503 Service Unavailable\r\n\r\n"
                                     "{\"error\": {\"code\": 503, \"message\": \"Klippy "
                                     "Disconnected\", \"hostname\": \"voron\"}}")
              .empty());
    // A refusal is not Klipper's answer, even with a body shaped like one.
    CHECK(read_printer_info_hostname("HTTP/1.1 401 Unauthorized\r\n\r\n"
                                     "{\"result\": {\"hostname\": \"voron\"}}")
              .empty());
    CHECK(read_printer_info_hostname("{\"result\": {\"hostname\": \"voron\"}}").empty());
    // Only result's own key counts, not one nested deeper.
    CHECK(read_printer_info_hostname("HTTP/1.1 200 OK\r\n\r\n"
                                     "{\"result\": {\"app\": {\"hostname\": \"x\"}}}")
              .empty());
}

TEST_CASE("Printer discovery: dropdown row 0 is the prompt, row i+1 is printer i", "[lan_sweep]") {
    const std::vector<DiscoveredPrinter> found = {{"", "", "192.168.1.52", 80, ""}};
    CHECK(discovered_printer_options(found, true) ==
          std::string(lv_tr("Choose a discovered printer")) + "\n192.168.1.52:80");
    CHECK(discovered_printer_options({}, true) == lv_tr("Scanning..."));
    CHECK(discovered_printer_options({}, false) == lv_tr("No printers found"));

    CHECK(discovered_printer_at(found, 0) == nullptr);
    REQUIRE(discovered_printer_at(found, 1) != nullptr);
    CHECK(discovered_printer_at(found, 1)->port == 80);
    CHECK(discovered_printer_at(found, 2) == nullptr);
}

namespace {

DiscoveredPrinter found_at(const std::string& ip, uint16_t port = 7125) {
    return {"", "", ip, port, ""};
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "Printer discovery: a refresh keeps the chosen printer, wherever its row moves",
                 "[lan_sweep][discovery_dropdown]") {
    lv_obj_t* dropdown = lv_dropdown_create(test_screen());
    DiscoveredPrinterDropdown rows;
    rows.update(dropdown, {found_at("192.168.1.10"), found_at("192.168.1.20")}, true);
    lv_dropdown_set_selected(dropdown, 2);
    REQUIRE(rows.selected(dropdown) != nullptr);
    REQUIRE(rows.selected(dropdown)->ip_address == "192.168.1.20");

    // Another printer ahead of it and the order changed: still .20, now on row 3.
    rows.update(dropdown,
                {found_at("192.168.1.5"), found_at("192.168.1.10"), found_at("192.168.1.20")},
                true);
    CHECK(lv_dropdown_get_option_count(dropdown) == 4);
    CHECK(lv_dropdown_get_selected(dropdown) == 3);
    REQUIRE(rows.selected(dropdown) != nullptr);
    CHECK(rows.selected(dropdown)->ip_address == "192.168.1.20");

    // The same address on another port is another printer: gone, so back to the prompt.
    rows.update(dropdown, {found_at("192.168.1.10"), found_at("192.168.1.20", 80)}, false);
    CHECK(lv_dropdown_get_selected(dropdown) == 0);
    CHECK(rows.selected(dropdown) == nullptr);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "Printer discovery: results arriving with the list open wait for it to close",
                 "[lan_sweep][discovery_dropdown]") {
    lv_obj_t* dropdown = lv_dropdown_create(test_screen());
    DiscoveredPrinterDropdown rows;
    AsyncLifetimeGuard owner;
    const auto close = [&] {
        lv_dropdown_close(dropdown);
        rows.closed(owner.token(), [dropdown]() { return dropdown; });
    };
    rows.update(dropdown, {found_at("192.168.1.10"), found_at("192.168.1.20")}, true);
    lv_dropdown_open(dropdown);
    REQUIRE(lv_dropdown_is_open(dropdown));

    rows.update(dropdown,
                {found_at("192.168.1.5"), found_at("192.168.1.20"), found_at("192.168.1.30")},
                true);
    CHECK(lv_dropdown_get_option_count(dropdown) == 3);
    REQUIRE(rows.selected(dropdown) == nullptr);
    lv_dropdown_set_selected(dropdown, 1);
    REQUIRE(rows.selected(dropdown) != nullptr);
    CHECK(rows.selected(dropdown)->ip_address == "192.168.1.10");

    close();
    // The pick that closed the list is handled against the rows it was made on.
    CHECK(lv_dropdown_get_option_count(dropdown) == 3);
    // Reopened before the held results show: they stay held.
    lv_dropdown_open(dropdown);
    drain();
    CHECK(lv_dropdown_get_option_count(dropdown) == 3);
    close();
    drain();
    // .10 is gone from the new results, so nothing stays picked.
    CHECK(lv_dropdown_get_selected(dropdown) == 0);
    CHECK(lv_dropdown_get_option_count(dropdown) == 4);
    REQUIRE(rows.shown().size() == 3);
    CHECK(rows.shown()[0].ip_address == "192.168.1.5");
    lv_dropdown_set_selected(dropdown, 1);
    REQUIRE(rows.selected(dropdown) != nullptr);
    CHECK(rows.selected(dropdown)->ip_address == "192.168.1.5");

    // A fresh result landing before the held one is shown wins.
    lv_dropdown_open(dropdown);
    rows.update(dropdown, {found_at("192.168.1.10"), found_at("192.168.1.20")}, true);
    close();
    rows.update(dropdown, {found_at("192.168.1.30")}, false);
    drain();
    REQUIRE(rows.shown().size() == 1);
    CHECK(rows.shown()[0].ip_address == "192.168.1.30");
    CHECK(lv_dropdown_get_option_count(dropdown) == 2);
}

TEST_CASE_METHOD(LVGLTestFixture, "Printer discovery: a newline in a host's name cannot add a row",
                 "[lan_sweep][discovery_dropdown]") {
    DiscoveredPrinter forged = found_at("192.168.1.66");
    forged.hostname = "voron (192.168.1.50)\nx";
    forged.model = "a\r\x7f\tb";
    DiscoveredPrinter voron = found_at("192.168.1.50");
    voron.hostname = "voron.local";

    CHECK(discovered_printer_label(forged) == "voron (192.168.1.50) x \u00b7 a   b (192.168.1.66)");

    lv_obj_t* dropdown = lv_dropdown_create(test_screen());
    DiscoveredPrinterDropdown rows;
    rows.update(dropdown, {forged, voron}, false);
    REQUIRE(lv_dropdown_get_option_count(dropdown) == 3);
    lv_dropdown_set_selected(dropdown, 1);
    REQUIRE(rows.selected(dropdown) != nullptr);
    CHECK(rows.selected(dropdown)->ip_address == "192.168.1.66");
    lv_dropdown_set_selected(dropdown, 2);
    REQUIRE(rows.selected(dropdown) != nullptr);
    CHECK(rows.selected(dropdown)->ip_address == "192.168.1.50");
}

TEST_CASE("Printer discovery: row text is cut on a character boundary",
          "[lan_sweep][discovery_dropdown]") {
    std::string accents;
    for (int i = 0; i < 40; ++i) {
        accents += "\u00e9"; // two bytes each
    }
    // 63 bytes would split the 32nd character: 31 whole ones are kept.
    CHECK(discovered_printer_text(accents) == accents.substr(0, 62));
    CHECK(discovered_printer_text(std::string(100, 'a')) == std::string(63, 'a'));
    CHECK(discovered_printer_text("voron") == "voron");

    const std::string info =
        "HTTP/1.1 200 OK\r\n\r\n{\"result\": {\"hostname\": \"" + std::string(200, 'h') + "\"}}";
    CHECK(read_printer_info_hostname(info) == std::string(63, 'h'));
}

TEST_CASE_METHOD(LVGLTestFixture, "Printer discovery: mDNS and sweep updates merge as they arrive",
                 "[lan_sweep]") {
    auto mdns = std::make_unique<MockMdnsDiscovery>();
    auto sweep = std::make_unique<MockMdnsDiscovery>();
    MockMdnsDiscovery* mdns_raw = mdns.get();
    MockMdnsDiscovery* sweep_raw = sweep.get();
    MoonrakerDiscovery discovery(std::move(mdns), std::move(sweep));

    std::vector<std::vector<DiscoveredPrinter>> updates;
    discovery.start_discovery(
        [&](const std::vector<DiscoveredPrinter>& p) { updates.push_back(p); });

    sweep_raw->add_fake_printer("", "", "192.168.1.52", 80);
    sweep_raw->add_fake_printer("", "", "192.168.1.112", 7125);
    sweep_raw->simulate_discovery();
    REQUIRE_FALSE(updates.empty());
    CHECK(updates.back().size() == 2);

    mdns_raw->add_fake_printer("voron", "voron.local", "192.168.1.112", 7125);
    mdns_raw->simulate_discovery();
    REQUIRE(updates.back().size() == 2);
    CHECK(updates.back()[0].name == "voron");
    CHECK(discovery.is_discovering());

    discovery.stop_discovery();
    CHECK_FALSE(discovery.is_discovering());
}

// The sweep itself, with the network faked at the probe

namespace {

/// A probe that answers as Moonraker on the given host:port pairs and records the load.
struct FakeProbe {
    std::set<std::pair<std::string, uint16_t>> moonraker;
    std::atomic<int> in_flight{0};
    std::atomic<int> max_in_flight{0};
    std::atomic<int> started{0};
    std::atomic<int> finished{0};
    std::chrono::milliseconds delay{2};
    std::mutex mu;
    std::vector<std::pair<std::string, uint16_t>> asked;

    bool operator()(const std::string& host, uint16_t port) {
        started++;
        const int now = ++in_flight;
        int prev = max_in_flight.load();
        while (now > prev && !max_in_flight.compare_exchange_weak(prev, now)) {
        }
        {
            std::lock_guard<std::mutex> lock(mu);
            asked.emplace_back(host, port);
        }
        std::this_thread::sleep_for(delay);
        --in_flight;
        const bool hit = moonraker.count({host, port}) > 0;
        finished++;
        return hit;
    }

    bool was_asked(const std::string& host, uint16_t port) {
        std::lock_guard<std::mutex> lock(mu);
        return std::find(asked.begin(), asked.end(), std::make_pair(host, port)) != asked.end();
    }
};

LanSweepDiscovery::LocalNetFn on_192_168_1() {
    return [] { return std::optional<LocalIpv4>(net(ip(192, 168, 1, 42), ip(255, 255, 255, 0))); };
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "LAN sweep: finds Moonraker on 7125 or 80, never more than the cap at once",
                 "[lan_sweep][discovery_dropdown]") {
    FakeProbe probe;
    probe.moonraker = {{"192.168.1.2", 80}, {"192.168.1.9", 7125}, {"192.168.1.9", 80}};
    LanSweepLimits limits;
    limits.max_concurrent = 4;
    // A /28: fourteen host addresses, ours (.5) among them.
    LanSweepDiscovery sweep(
        limits,
        [] { return std::optional<LocalIpv4>(net(ip(192, 168, 1, 5), ip(255, 255, 255, 240))); },
        [&probe](const std::string& h, uint16_t p) {
            MoonrakerProbe answer(probe(h, p));
            if (answer.moonraker && h == "192.168.1.9") {
                answer.hostname = "voron";
            }
            return answer;
        });

    std::vector<DiscoveredPrinter> latest;
    int updates = 0;
    sweep.start_discovery([&](const std::vector<DiscoveredPrinter>& p) {
        latest = p;
        ++updates;
    });
    REQUIRE(sweep.is_discovering());
    REQUIRE(pump_until([&] { return !sweep.is_discovering(); }));

    CHECK(probe.max_in_flight.load() <= 4);
    CHECK(probe.max_in_flight.load() >= 2);
    REQUIRE(latest.size() == 2);
    std::vector<std::string> rows;
    for (const auto& p : latest) {
        rows.push_back(discovered_printer_label(p));
    }
    std::sort(rows.begin(), rows.end());
    CHECK(rows == std::vector<std::string>{"192.168.1.2:80", "voron (192.168.1.9)"});
    // One update per find, then one when the sweep ends.
    CHECK(updates == 3);

    // Each address is asked 7125 first and 80 only when 7125 is silent.
    CHECK(probe.was_asked("192.168.1.2", 7125));
    CHECK_FALSE(probe.was_asked("192.168.1.9", 80));
    CHECK(probe.was_asked("192.168.1.5", 7125));
    CHECK(probe.started.load() == 14 * 2 - 1);
}

TEST_CASE_METHOD(LVGLTestFixture, "LAN sweep: stopping drops results in flight and asks no more",
                 "[lan_sweep]") {
    std::atomic<bool> release{false};
    std::atomic<int> started{0};
    std::atomic<int> finished{0};
    LanSweepLimits limits;
    limits.max_concurrent = 2;
    auto sweep = std::make_unique<LanSweepDiscovery>(
        limits, on_192_168_1(), [&](const std::string&, uint16_t) {
            started++;
            while (!release.load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            finished++;
            return true;
        });

    int updates = 0;
    sweep->start_discovery([&](const std::vector<DiscoveredPrinter>&) { ++updates; });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (started.load() < 2 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(started.load() == 2);

    // The screen closes with two probes running, both about to report Moonraker.
    sweep.reset();
    release = true;
    const auto settle = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (finished.load() < 2 && std::chrono::steady_clock::now() < settle) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(finished.load() == 2);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    drain();

    CHECK(updates == 0);
    CHECK(started.load() == 2);
}

TEST_CASE_METHOD(LVGLTestFixture, "LAN sweep: no private network means no sweep", "[lan_sweep]") {
    int probes = 0;
    LanSweepDiscovery sweep(
        LanSweepLimits{},
        [] { return std::optional<LocalIpv4>(net(ip(8, 8, 8, 8), ip(255, 255, 255, 0))); },
        [&](const std::string&, uint16_t) {
            ++probes;
            return false;
        });
    sweep.start_discovery([](const std::vector<DiscoveredPrinter>&) {});
    CHECK_FALSE(sweep.is_discovering());
    CHECK(probes == 0);
}

TEST_CASE_METHOD(LVGLTestFixture, "LAN sweep: a worker rests after every probe", "[lan_sweep]") {
    LanSweepLimits limits;
    limits.max_concurrent = 1;
    limits.pause_between_probes = std::chrono::milliseconds(40);
    std::vector<std::chrono::steady_clock::time_point> asked;
    std::mutex mu;
    // A /30 holds two host addresses, ours among them, each asked on 7125 and then 80.
    LanSweepDiscovery sweep(
        limits,
        [] { return std::optional<LocalIpv4>(net(ip(192, 168, 1, 42), ip(255, 255, 255, 252))); },
        [&](const std::string&, uint16_t) {
            std::lock_guard<std::mutex> lock(mu);
            asked.push_back(std::chrono::steady_clock::now());
            return false;
        });
    sweep.start_discovery([](const std::vector<DiscoveredPrinter>&) {});
    REQUIRE(pump_until([&] { return !sweep.is_discovering(); }));

    std::lock_guard<std::mutex> lock(mu);
    REQUIRE(asked.size() == 4);
    for (size_t i = 1; i < asked.size(); ++i) {
        CHECK(asked[i] - asked[i - 1] >= std::chrono::milliseconds(40));
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "LAN sweep: workers that never start do not hold it open",
                 "[lan_sweep]") {
    const size_t runs = GENERATE(size_t{0}, size_t{1});
    LanSweepLimits limits;
    limits.max_concurrent = 3;
    // Starts `runs` of the bodies asked for, on this thread, and reports only those.
    auto start_some = [runs](size_t, const LanSweepLimits&, std::function<void()> body) {
        for (size_t i = 0; i < runs; ++i) {
            body();
        }
        return LanSweepWorkers{nullptr, runs};
    };
    LanSweepDiscovery sweep(
        limits, on_192_168_1(), [](const std::string&, uint16_t) { return false; }, start_some);
    int updates = 0;
    sweep.start_discovery([&](const std::vector<DiscoveredPrinter>&) { ++updates; });
    drain();

    CHECK_FALSE(sweep.is_discovering());
    CHECK(updates == 1);
}

// Test Connection

namespace {

/// Runs the test's worker body when the test says so, so a test can act in between.
struct HeldWorker {
    std::function<void()> body;
    StartWorkersFn starter() {
        return [this](size_t, const LanSweepLimits&, std::function<void()> b) {
            body = std::move(b);
            return LanSweepWorkers{nullptr, 1};
        };
    }
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "Connection test: asks each port until Moonraker answers, and says what it found",
                 "[lan_sweep][connection_test][api-key]") {
    struct Row {
        const char* name;
        uint16_t answers_on; ///< 0: nothing answers
        bool login_required;
        const char* key;
        std::vector<int> tried;
        const char* status; ///< the whole text, or nullptr
    };
    const Row row = GENERATE(values<Row>({
        {"answers on the second port", 80, false, "", {7125, 80}, nullptr},
        {"nothing answers", 0, false, "", {7125, 80, 8080}, nullptr},
        {"key rejected",
         7125,
         true,
         "k3y",
         {7125},
         "Moonraker at 10.9.9.9:7125 rejected the API key."},
        {"key required", 7125, true, "", {7125}, "Moonraker at 10.9.9.9:7125 requires an API key."},
    }));
    INFO(row.name);
    std::vector<int> asked;
    std::vector<std::string> keys;
    HeldWorker worker;
    set_connection_test_seams_for_test(
        [&](const std::string&, uint16_t port, const std::string& key) {
            asked.push_back(port);
            keys.push_back(key);
            if (port == row.answers_on && !row.login_required) {
                return read_server_info_response(
                    "HTTP/1.1 200 OK\r\n\r\n"
                    R"({"result":{"klippy_state":"startup","components":[],)"
                    R"("moonraker_version":"v1"}})");
            }
            MoonrakerProbe answer(port == row.answers_on);
            answer.login_required = answer.moonraker;
            answer.failure =
                port == 8080 ? ConnectFailureKind::Timeout : ConnectFailureKind::Refused;
            return answer;
        },
        worker.starter());
    MoonrakerConnectionTest test;
    std::optional<MoonrakerConnectionTest::Result> got;
    test.start("10.9.9.9", {7125, 80, 8080}, [&](const auto& r) { got = r; }, row.key);
    REQUIRE(test.running());
    worker.body();
    drain();
    set_connection_test_seams_for_test(nullptr, nullptr);

    REQUIRE(got.has_value());
    CHECK_FALSE(test.running());
    CHECK(asked == row.tried);
    CHECK(got->tried == row.tried);
    CHECK(keys == std::vector<std::string>(row.tried.size(), row.key));
    CHECK(got->reached == (row.answers_on != 0));
    CHECK(got->login_required == row.login_required);
    CHECK(got->key_sent == (std::string(row.key) != ""));
    if (row.answers_on) {
        CHECK(got->port == row.answers_on);
    } else {
        CHECK(got->failure == ConnectFailureKind::Timeout); // the last port's
    }
    if (row.answers_on && !row.login_required) {
        CHECK(got->klippy_state == "startup");
        CHECK(connection_test_status("10.9.9.9", *got).find("10.9.9.9:80") != std::string::npos);
    }
    if (row.status) {
        CHECK(connection_test_status("10.9.9.9", *got) == row.status);
    }
    CHECK(read_server_info_response("HTTP/1.1 200 OK\r\n\r\n<html></html>").klippy_state.empty());
}

TEST_CASE_METHOD(LVGLTestFixture, "Connection test: cancel and a new start drop the old answer",
                 "[lan_sweep][connection_test]") {
    HeldWorker first;
    set_connection_test_seams_for_test(
        [](const std::string&, uint16_t, const std::string&) { return MoonrakerProbe(true); },
        first.starter());
    MoonrakerConnectionTest test;
    int old_answers = 0;
    test.start("10.9.9.1", {7125}, [&](const auto&) { ++old_answers; });
    std::function<void()> stale = first.body;

    SECTION("cancel before the worker ran") {
        test.cancel();
        CHECK_FALSE(test.running());
    }
    SECTION("cancel after the worker answered, before the answer arrived") {
        stale();
        stale = [] {};
        test.cancel();
    }
    SECTION("a second start") {
        HeldWorker second;
        set_connection_test_seams_for_test(
            [](const std::string&, uint16_t, const std::string&) { return MoonrakerProbe(true); },
            second.starter());
        // The first test has answered, and its answer is still on its way, when the second
        // starts.
        stale();
        stale = [] {};
        int new_answers = 0;
        test.start("10.9.9.2", {7125}, [&](const auto&) { ++new_answers; });
        drain();
        CHECK(new_answers == 0);
        second.body();
        drain();
        CHECK(new_answers == 1);
    }
    stale();
    drain();
    set_connection_test_seams_for_test(nullptr, nullptr);
    CHECK(old_answers == 0);
}

// Moonraker behind its login (prestonbrown/helixscreen#1929)

TEST_CASE("Connection test: the request carries the key only when there is one",
          "[lan_sweep][api-key]") {
    const std::string bare = server_info_request("10.9.9.9", 7125);
    CHECK(bare.rfind("GET /server/info HTTP/1.0\r\n", 0) == 0);
    CHECK(bare.find("X-Api-Key") == std::string::npos);
    CHECK(bare.substr(bare.size() - 4) == "\r\n\r\n");

    const std::string keyed = server_info_request("10.9.9.9", 7125, "abc123");
    CHECK(keyed.find("\r\nX-Api-Key: abc123\r\n") != std::string::npos);
    CHECK(keyed.substr(keyed.size() - 4) == "\r\n\r\n");
}

TEST_CASE_METHOD(LVGLTestFixture, "API key: blank or 32 hex digits, anything else is explained",
                 "[lan_sweep][api-key]") {
    CHECK(api_key_problem("").empty());
    CHECK(api_key_problem("0123456789abcdef0123456789ABCDEF").empty());
    CHECK_FALSE(api_key_problem("0123456789abcdef0123456789abcde").empty());   // 31
    CHECK_FALSE(api_key_problem("0123456789abcdef0123456789abcdef0").empty()); // 33
    CHECK_FALSE(api_key_problem("0123456789abcdef0123456789abcdeg").empty());  // not hex
}
