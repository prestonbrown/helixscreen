// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/wifi_5ghz_detection.h"
#include "../../include/wifi_backend.h"
#include "../../include/wifi_ui_utils.h"
#include "wifi_ap_steering.h"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::WifiApSteering;
using Bssid = WifiApSteering::Bssid;
using helix::ui::wifi::wifi_format_band_label;
using helix::ui::wifi::wifi_scan_spans_multiple_bands;

namespace {

const Bssid kApA{0x76, 0x83, 0xc2, 0x9c, 0xac, 0x2a};
const Bssid kApB{0x7e, 0x45, 0x58, 0xf7, 0xae, 0x34};
const Bssid kApC{0x7e, 0x45, 0x58, 0xf7, 0xa2, 0x7c};
constexpr int64_t kStallSilence = WifiApSteering::kLinkStallSilenceMs;
constexpr int64_t kMinute = 60'000;
constexpr int kWeakest = WifiApSteering::kMinRssi;
constexpr int kMargin = WifiApSteering::kMaxRssiLossDb;
using Seen = std::vector<WifiApSteering::Candidate>;
using Step = WifiApSteering::Step;

struct SteerRow {
    const char* name;
    std::vector<Bssid> saved;
    Seen seen;
    std::optional<Bssid> pick;
    int channel = 0;
};

// Three silences 30 s apart, the last one at @p end_ms.
void stall_out(WifiApSteering& s, int64_t end_ms, int router_replies = 0) {
    for (int i = WifiApSteering::kStalls - 1; i >= 0; --i) {
        s.on_stall(end_ms - i * 30'000, router_replies);
    }
}

// What the station does with @p seen at @p now_ms: where it moves to, or nothing.
std::optional<Bssid> steer(WifiApSteering& s, const Seen& seen, int64_t now_ms) {
    const auto d = s.decide(&seen, false, now_ms);
    s.settle(d, now_ms);
    return d.step == Step::Move ? std::optional<Bssid>(d.target.bssid) : std::nullopt;
}

} // namespace

TEST_CASE("AP steering: three stalls move the station, and little else does", "[wifi][steering]") {
    const Seen seen{{kApA, -60, 1}, {kApB, -65, 11}};
    WifiApSteering s;
    s.on_associated(kApA);
    // Too few, too far apart, or with the router answering: the printer's own silence.
    for (int minute : {0, 1, 5}) {
        s.on_stall(minute * kMinute, 0);
    }
    CHECK(s.decide(nullptr, false, 5 * kMinute).step == Step::Stay);
    stall_out(s, 20 * kMinute, WifiApSteering::kRouterPings - WifiApSteering::kMaxGoodPathLosses);
    for (int i = 0; i < 3; ++i) { // the drops that end such a silence are the printer's too
        s.on_link_drop(20 * kMinute + 1'000, kStallSilence);
    }
    CHECK(s.decide(nullptr, false, 20 * kMinute + 1'000).step == Step::Stay);

    stall_out(s, 30 * kMinute,
              WifiApSteering::kRouterPings - WifiApSteering::kMaxGoodPathLosses - 1);
    CHECK(s.decide(nullptr, true, 30 * kMinute).step == Step::Stay); // an update is running
    CHECK(s.decide(nullptr, false, 30 * kMinute).step == Step::Scan);
    REQUIRE(steer(s, seen, 30 * kMinute) == kApB);

    s.on_associated(kApB);
    const int64_t held_until = 30 * kMinute + WifiApSteering::kHoldMs;
    stall_out(s, held_until - 1);
    CHECK(s.decide(nullptr, false, held_until - 1).step == Step::Stay);
    CHECK(s.decide(nullptr, false, held_until).step == Step::Scan);
    CHECK(s.decide(nullptr, false, held_until + 60 * kMinute).step == Step::Stay); // long over
}

TEST_CASE("AP steering: three long drops move the station, counted per AP", "[wifi][steering]") {
    WifiApSteering s;
    s.on_associated(kApA);
    s.on_link_drop(0, kStallSilence);
    s.on_link_drop(1'000, kStallSilence - 1);
    CHECK(s.stalled_drops() == 1);
    s.on_associated(kApB);
    CHECK(s.stalled_drops() == 0);
    for (int i = 1; i <= WifiApSteering::kLinkStallDrops; ++i) {
        s.on_link_drop(i * 1'000, kStallSilence);
        s.on_associated(kApB); // Reassociating to the same AP keeps its record.
        const bool enough = i == WifiApSteering::kLinkStallDrops;
        CHECK((s.decide(nullptr, false, i * 1'000).step == Step::Scan) == enough);
    }
}

TEST_CASE("AP steering: ranks by stall history, then usable signal", "[wifi][steering]") {
    const SteerRow rows[] = {
        {"the strongest other", {}, {{kApA, -60}, {kApB, -74}, {kApC, -70}}, kApC},
        {"a clean one over a stronger", {kApC}, {{kApA, -60}, {kApB, -70}, {kApC, -50}}, kApB},
        {"no other", {}, {{kApA, -70}}, {}},
        {"nothing seen", {}, {}, {}},
        {"too weak to use", {}, {{kApB, kWeakest - 1}}, {}},
        {"just strong enough", {}, {{kApB, kWeakest}}, kApB},
        {"much weaker than the current AP", {}, {{kApA, -45}, {kApB, -45 - kMargin - 1}}, {}},
        {"within the margin", {}, {{kApA, -45}, {kApB, -45 - kMargin}}, kApB},
    };
    for (const SteerRow& row : rows) {
        INFO(row.name);
        WifiApSteering s;
        s.avoid_saved(row.saved, 0);
        s.on_associated(kApA);
        stall_out(s, kMinute);
        CHECK(steer(s, row.seen, kMinute) == row.pick);
        CHECK(s.stalls() == 0);
    }
}

TEST_CASE("AP steering: with no better AP the wait doubles, and history fades",
          "[wifi][steering]") {
    WifiApSteering s;
    s.on_associated(kApA);
    int64_t now = 2 * kMinute;
    for (int minutes : {10, 20, 40, 80, 160, 160}) {
        stall_out(s, now);
        REQUIRE_FALSE(steer(s, {{kApA, -60}}, now).has_value());
        now += minutes * kMinute;
        stall_out(s, now - 1);
        CHECK(s.decide(nullptr, false, now - 1).step == Step::Stay);
        CHECK(s.decide(nullptr, false, now).step == Step::Scan);
    }
    CHECK(s.is_avoided(kApA, now));
    CHECK_FALSE(s.is_avoided(kApA, now + 8 * WifiApSteering::kHistoryHalfLifeMs));
}

TEST_CASE("AP steering: only a scan started for steering, and still recent, answers it",
          "[wifi][steering]") {
    WifiApSteering s;
    s.on_associated(kApA);
    // No request: an unrelated scan (the WiFi settings list) steers nothing.
    CHECK_FALSE(s.take_scan_request(0));
    s.scan_started(100'000);
    CHECK(s.take_scan_request(103'000));
    CHECK_FALSE(s.take_scan_request(104'000)); // answered once
    // A request whose scan never completed expires.
    s.scan_started(200'000);
    CHECK_FALSE(s.take_scan_request(200'000 + WifiApSteering::kScanRequestTtlMs + 1));
    CHECK_FALSE(s.take_scan_request(200'000 + WifiApSteering::kScanRequestTtlMs + 2));
}

// No pick means joining by signal, avoided or not.
TEST_CASE("AP steering: the first join leaves an avoided AP only for one worth having",
          "[wifi][steering]") {
    const SteerRow rows[] = {
        {"the strongest other", {kApA}, {{kApA, -60, 1}, {kApB, -68, 11}, {kApC, -66, 6}}, kApC, 6},
        {"nothing avoided", {}, {{kApB, -74, 11}, {kApA, -60, 1}, {kApC, -70, 6}}, {}, 0},
        {"only the avoided AP answers", {kApA}, {{kApA, -60, 1}}, {}, 0},
        {"only avoided APs answer", {kApA, kApB}, {{kApA, -60, 1}, {kApB, -62, 6}}, {}, 0},
        {"nothing answers", {kApA}, {}, {}, 0},
        {"much weaker", {kApA}, {{kApA, -50, 1}, {kApB, -51 - kMargin, 6}}, {}, 0},
        {"within the margin", {kApA}, {{kApA, -50, 1}, {kApB, -50 - kMargin, 6}}, kApB, 6},
        // Held to the strongest avoided one, whatever the order.
        {"far", {kApA, kApB}, {{kApA, -50}, {kApB, -70}, {kApC, -51 - kMargin}}, {}, 0},
        {"too weak to use", {kApA}, {{kApB, kWeakest - 1, 6}}, {}, 0},
        {"just strong enough", {kApA}, {{kApB, kWeakest, 6}}, kApB, 6},
    };
    for (const SteerRow& row : rows) {
        INFO(row.name);
        WifiApSteering s;
        s.avoid_saved(row.saved, 0);
        const auto pick = s.pick_initial(row.seen, 0);
        REQUIRE(pick.has_value() == row.pick.has_value());
        if (pick) {
            CHECK(pick->bssid == *row.pick);
            CHECK(pick->channel == row.channel);
        }
    }
}

TEST_CASE("AP memory: an abandoned AP is avoided for kApAvoidStarts starts, then joined again",
          "[wifi][steering]") {
    auto records = helix::remember_avoided_ap({}, kApA);
    int starts_avoided = 0;
    for (int start = 0; start < helix::kApAvoidStarts + 3; ++start) {
        // A start avoids what it reads back, then stores the aged records.
        auto stored = helix::parse_ap_avoid_records(helix::format_ap_avoid_records(records));
        if (!stored.empty() && stored.front().bssid == kApA) {
            ++starts_avoided;
        }
        records = helix::age_ap_avoid_records(stored);
    }
    CHECK(starts_avoided == helix::kApAvoidStarts);
    CHECK(records.empty());

    // A spent record is dropped by the aging itself, not left for the reader to skip.
    auto direct = helix::remember_avoided_ap({}, kApA);
    for (int start = 1; start < helix::kApAvoidStarts; ++start) {
        direct = helix::age_ap_avoid_records(direct);
    }
    REQUIRE(direct.size() == 1);
    CHECK(direct.front().starts == 1);
    CHECK(helix::age_ap_avoid_records(direct).empty());
}

TEST_CASE("AP memory: abandoning an AP again restarts its count and keeps the newest few",
          "[wifi][steering]") {
    auto records = helix::remember_avoided_ap({}, kApA);
    records = helix::age_ap_avoid_records(helix::age_ap_avoid_records(records));
    REQUIRE(records.size() == 1);
    REQUIRE(records.front().starts == helix::kApAvoidStarts - 2);

    records = helix::remember_avoided_ap(records, kApB);
    records = helix::remember_avoided_ap(records, kApA);
    REQUIRE(records.size() == 2);
    CHECK(records[0] == helix::ApAvoidRecord{kApA, helix::kApAvoidStarts});
    CHECK(records[1] == helix::ApAvoidRecord{kApB, helix::kApAvoidStarts});

    const Bssid kApD{0x02, 0, 0, 0, 0, 4};
    const Bssid kApE{0x02, 0, 0, 0, 0, 5};
    records = helix::remember_avoided_ap(records, kApC);
    records = helix::remember_avoided_ap(records, kApD);
    records = helix::remember_avoided_ap(records, kApE);
    REQUIRE(records.size() == helix::kMaxApAvoidRecords);
    CHECK(records.front().bssid == kApE);
    // The oldest, B, is the one forgotten.
    for (const auto& r : records) {
        CHECK(r.bssid != kApB);
    }
}

TEST_CASE("AP memory: reads the stored record and skips what it cannot read", "[wifi][steering]") {
    auto records = helix::parse_ap_avoid_records("76:83:c2:9c:ac:2a=2,7E:45:58:F7:A2:7C=1");
    REQUIRE(records.size() == 2);
    CHECK(records[0] == helix::ApAvoidRecord{kApA, 2});
    CHECK(records[1] == helix::ApAvoidRecord{kApC, 1});
    CHECK(helix::format_ap_avoid_records(records) == "76:83:c2:9c:ac:2a=2,7e:45:58:f7:a2:7c=1");

    CHECK(helix::parse_ap_avoid_records("").empty());
    const std::string over_limit = "76:83:c2:9c:ac:2a=" + std::to_string(helix::kApAvoidStarts + 1);
    for (const std::string bad :
         {"76:83:c2:9c:ac:2a", "76:83:c2:9c:ac:2a=", "76:83:c2:9c:ac:2a=0", over_limit.c_str(),
          "76:83:c2:9c:ac:2a=-1", "76:83:c2:9c:ac=3", "76-83-c2-9c-ac-2a=3", "76:83:c2:9c:ac:zz=3",
          "76:83:c2:9c:ac:2a=3x"}) {
        INFO(bad);
        CHECK(helix::parse_ap_avoid_records(bad).empty());
    }
    // A bad entry does not cost the good ones around it.
    auto mixed = helix::parse_ap_avoid_records("junk,76:83:c2:9c:ac:2a=2,,7e:45:58:f7:a2:7c=x");
    REQUIRE(mixed.size() == 1);
    CHECK(mixed[0] == helix::ApAvoidRecord{kApA, 2});
}

TEST_CASE("wifi_parse_freq_list_has_5ghz: any frequency of 5000 or above means 5 GHz",
          "[wifi][5ghz]") {
    struct Row {
        const char* text;
        bool has_5ghz;
    };
    const Row rows[] = {
        {"2412 2417 2422 2427 2432 2437 2442 2447 2452 2457 2462", false},
        {"2412 2437 5180 5240", true},
        {"5180", true},
        {"", false},
        {"FAIL", false},
        {"UNKNOWN COMMAND", false},
        {"2412 abc 5180 xyz", true},
        {"2412 abc 2437 xyz", false},
        {"2412\t5180\t5240", true},
        {"2412   5180   5240", true},
        {"  2412 5180  \n", true},
        {"\t 2412 \t 2437 \n", false},
    };
    for (const Row& row : rows) {
        INFO("\"" << row.text << "\"");
        CHECK(wifi_parse_freq_list_has_5ghz(row.text) == row.has_5ghz);
    }
}

// wifi_parse_iw_phy_has_5ghz Tests

static const char* kIwOutputDualBand = "Band 1:\n"
                                       "    Frequencies:\n"
                                       "        * 2412 MHz [1] (20.0 dBm)\n"
                                       "        * 2437 MHz [6] (20.0 dBm)\n"
                                       "        * 2462 MHz [11] (20.0 dBm)\n"
                                       "Band 2:\n"
                                       "    Frequencies:\n"
                                       "        * 5180 MHz [36] (20.0 dBm)\n"
                                       "        * 5240 MHz [48] (20.0 dBm)\n";

static const std::string kIwOutput24Only =
    std::string(kIwOutputDualBand, std::string_view(kIwOutputDualBand).find("Band 2"));

TEST_CASE("wifi_parse_iw_phy_has_5ghz: reads the MHz lines", "[wifi][5ghz]") {
    struct Row {
        const char* name;
        std::string output;
        bool has_5ghz;
    };
    const Row rows[] = {
        {"dual band", kIwOutputDualBand, true},
        {"2.4 GHz only", kIwOutput24Only, false},
        {"empty", "", false},
        {"truncated", "Band 1:\n    Frequenc", false},
        {"no MHz markers", "some random text\nwithout frequency data\n", false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(wifi_parse_iw_phy_has_5ghz(row.output) == row.has_5ghz);
    }
}

TEST_CASE("wifi_parse_nm_wifi_properties_has_5ghz: only a 5 GHz yes counts", "[wifi][5ghz]") {
    struct Row {
        const char* props;
        bool has_5ghz;
    };
    const Row rows[] = {
        {"WIFI-PROPERTIES.FREQ:5GHZ:yes", true},
        {"WIFI-PROPERTIES.FREQ:2GHZ:yes\nWIFI-PROPERTIES.FREQ:5GHZ:yes\nWIFI-PROPERTIES.WFD:no\n",
         true},
        {"Supports 5 GHz band", true},
        {"WIFI-PROPERTIES.FREQ:5GHZ:no", false},
        {"", false},
        {"WIFI-PROPERTIES.FREQ:2GHZ:yes\nWIFI-PROPERTIES.WFD:no\n", false},
    };
    for (const Row& row : rows) {
        INFO(row.props);
        CHECK(wifi_parse_nm_wifi_properties_has_5ghz(row.props) == row.has_5ghz);
    }
}

// Band preservation across scan-result deduplication (helixscreen#1189)
//
// A dual-band router broadcasts one SSID twice and 2.4GHz usually wins on RSSI.
// The list shows one row per SSID carrying the union of every band it was seen on.

TEST_CASE("wifi_format_band_label renders a compact badge", "[wifi][band][1189]") {
    CHECK(wifi_format_band_label(WIFI_BAND_NONE).empty());
    CHECK(wifi_format_band_label(WIFI_BAND_2_4GHZ) == "2.4G");
    CHECK(wifi_format_band_label(WIFI_BAND_5GHZ) == "5G");
    CHECK(wifi_format_band_label(WIFI_BAND_6GHZ) == "6G");
    CHECK(wifi_format_band_label(WIFI_BAND_2_4GHZ | WIFI_BAND_5GHZ) == "2.4/5G");
    CHECK(wifi_format_band_label(WIFI_BAND_5GHZ | WIFI_BAND_6GHZ) == "5/6G");
    CHECK(wifi_format_band_label(WIFI_BAND_2_4GHZ | WIFI_BAND_5GHZ | WIFI_BAND_6GHZ) == "2.4/5/6G");
}

TEST_CASE("Band badges are only offered when the scan spans bands", "[wifi][band][1189]") {
    struct Row {
        const char* name;
        std::vector<WiFiNetwork> scan;
        bool offered;
    };
    std::vector<WiFiNetwork> one_dual = {{"Only", 80, true, "WPA2", 2412}};
    one_dual[0].band_mask = WIFI_BAND_2_4GHZ | WIFI_BAND_5GHZ;
    const Row rows[] = {
        {"2.4GHz only", {{"A", 80, true, "WPA2", 2412}, {"B", 60, true, "WPA2", 2437}}, false},
        {"two bands", {{"A", 80, true, "WPA2", 2412}, {"B", 60, true, "WPA2", 5180}}, true},
        {"one dual-band SSID", one_dual, true},
        {"no frequency reported", {{"A", 80, true, "WPA2"}, {"B", 60, true, "WPA2"}}, false},
        {"empty scan", {}, false},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CHECK(wifi_scan_spans_multiple_bands(row.scan) == row.offered);
    }
}
