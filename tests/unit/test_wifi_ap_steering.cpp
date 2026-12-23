// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/wifi_5ghz_detection.h"
#include "../../include/wifi_backend.h"
#include "../../include/wifi_ui_utils.h"
#include "wifi_ap_steering.h"

#include <optional>
#include <string>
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

constexpr int64_t STALL = WifiApSteering::kLinkStallSilenceMs;

// Feeds the drops that make the steering want to leave the current access point.
void stall_out(WifiApSteering& s, int64_t start_ms) {
    for (int i = 0; i < WifiApSteering::kLinkStallDrops - 1; ++i) {
        REQUIRE_FALSE(s.on_link_drop(start_ms + i * 30'000, STALL));
    }
    REQUIRE(s.on_link_drop(start_ms + (WifiApSteering::kLinkStallDrops - 1) * 30'000, STALL));
}

} // namespace

TEST_CASE("AP steering: joining a different AP starts the count again", "[wifi][steering]") {
    WifiApSteering s;
    s.on_associated(kApA);
    REQUIRE_FALSE(s.on_link_drop(0, STALL));
    REQUIRE_FALSE(s.on_link_drop(1'000, STALL));
    s.on_associated(kApB);
    CHECK(s.stalled_drops() == 0);
    REQUIRE_FALSE(s.on_link_drop(2'000, STALL));

    // Reassociating to the same AP keeps its record.
    s.on_associated(kApB);
    CHECK(s.stalled_drops() == 1);
}

TEST_CASE("AP steering: picks the strongest other AP of the SSID that is worth moving to",
          "[wifi][steering]") {
    // Stalls caused by the printer side (a reboot, a busy Moonraker) count too,
    // so they must not be able to move a strong link to a marginal one.
    constexpr int kWeakest = WifiApSteering::kMinRssi;
    constexpr int kMargin = WifiApSteering::kMaxRssiLossDb;
    struct Row {
        const char* name;
        std::vector<WifiApSteering::Candidate> seen;
        std::optional<Bssid> pick;
    };
    const Row rows[] = {
        {"the strongest other", {{kApA, -60}, {kApB, -74}, {kApC, -70}}, kApC},
        {"too weak to use", {{kApB, kWeakest - 1}}, std::nullopt},
        {"just strong enough", {{kApB, kWeakest}}, kApB},
        {"much weaker than the current AP", {{kApA, -45}, {kApB, -45 - kMargin - 1}}, std::nullopt},
        {"within the margin", {{kApA, -45}, {kApB, -45 - kMargin}}, kApB},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        WifiApSteering s;
        s.on_associated(kApA);
        stall_out(s, 0);
        CHECK(s.pick_alternative(row.seen, 100'000) == row.pick);
        CHECK(s.stalled_drops() == 0);
    }
}

TEST_CASE("AP steering: a single-AP network stays put", "[wifi][steering]") {
    WifiApSteering s;
    s.on_associated(kApA);
    stall_out(s, 0);
    CHECK_FALSE(s.pick_alternative({{kApA, -70}}, 100'000).has_value());
    CHECK_FALSE(s.pick_alternative({}, 100'000).has_value());
    // The count starts over, so the next scan waits for another full run of drops.
    CHECK(s.stalled_drops() == 0);
}

TEST_CASE("AP steering: only a scan started for steering, and still recent, answers it",
          "[wifi][steering]") {
    WifiApSteering s;
    s.on_associated(kApA);
    // No request: an unrelated scan (the WiFi settings list) steers nothing.
    CHECK_FALSE(s.take_scan_request(0));

    stall_out(s, 0);
    s.scan_started(100'000);
    CHECK(s.take_scan_request(103'000));
    // Answered once.
    CHECK_FALSE(s.take_scan_request(104'000));

    // A request whose scan never completed expires.
    s.scan_started(200'000);
    CHECK_FALSE(s.take_scan_request(200'000 + WifiApSteering::kScanRequestTtlMs + 1));
    CHECK_FALSE(s.take_scan_request(200'000 + WifiApSteering::kScanRequestTtlMs + 2));
}

// No pick means joining by signal, avoided or not.
TEST_CASE("AP steering: the first join leaves an avoided AP only for one worth having",
          "[wifi][steering]") {
    constexpr int kWeakest = WifiApSteering::kMinRssi;
    constexpr int kMargin = WifiApSteering::kMaxRssiLossDb;
    struct Row {
        const char* name;
        std::vector<Bssid> saved;
        std::vector<WifiApSteering::Candidate> seen;
        std::optional<Bssid> pick;
        int channel;
    };
    const Row rows[] = {
        {"the strongest other", {kApA}, {{kApA, -60, 1}, {kApB, -68, 11}, {kApC, -66, 6}}, kApC, 6},
        {"nothing avoided", {}, {{kApB, -74, 11}, {kApA, -60, 1}, {kApC, -70, 6}}, {}, 0},
        {"only the avoided AP answers", {kApA}, {{kApA, -60, 1}}, {}, 0},
        {"only avoided APs answer", {kApA, kApB}, {{kApA, -60, 1}, {kApB, -62, 6}}, {}, 0},
        {"nothing answers", {kApA}, {}, {}, 0},
        {"much weaker than the avoided AP",
         {kApA},
         {{kApA, -50, 1}, {kApB, -50 - kMargin - 1, 6}},
         {},
         0},
        {"within the margin", {kApA}, {{kApA, -50, 1}, {kApB, -50 - kMargin, 6}}, kApB, 6},
        {"held to the strongest avoided AP, whatever the order",
         {kApA, kApB},
         {{kApA, -50, 1}, {kApB, -70, 6}, {kApC, -50 - kMargin - 1, 11}},
         {},
         0},
        {"too weak to use", {kApA}, {{kApB, kWeakest - 1, 6}}, {}, 0},
        {"just strong enough", {kApA}, {{kApB, kWeakest, 6}}, kApB, 6},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        WifiApSteering s;
        s.avoid_saved(row.saved);
        const auto pick = s.pick_initial(row.seen, 0);
        REQUIRE(pick.has_value() == row.pick.has_value());
        if (pick) {
            CHECK(pick->bssid == *row.pick);
            CHECK(pick->channel == row.channel);
        }
    }
}

TEST_CASE("AP steering: an AP a previous run abandoned is never the alternative",
          "[wifi][steering]") {
    WifiApSteering s;
    s.avoid_saved({kApA});
    s.on_associated(kApC);
    stall_out(s, 0);
    const std::vector<WifiApSteering::Candidate> seen{
        {kApA, -50, 1}, {kApB, -60, 6}, {kApC, -58, 6}};
    REQUIRE(s.pick_alternative(seen, 100'000) == kApB);

    // Long after steering's own avoid window, still skipped this run.
    s.on_associated(kApB);
    stall_out(s, 200'000 + WifiApSteering::kAvoidMs);
    auto pick = s.pick_alternative(seen, 300'000 + WifiApSteering::kAvoidMs);
    REQUIRE(pick.has_value());
    CHECK(*pick == kApC);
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

static const char* kIwOutput24Only = "Band 1:\n"
                                     "    Frequencies:\n"
                                     "        * 2412 MHz [1] (20.0 dBm)\n"
                                     "        * 2417 MHz [2] (20.0 dBm)\n"
                                     "        * 2422 MHz [3] (20.0 dBm)\n"
                                     "        * 2427 MHz [4] (20.0 dBm)\n"
                                     "        * 2432 MHz [5] (20.0 dBm)\n"
                                     "        * 2437 MHz [6] (20.0 dBm)\n"
                                     "        * 2442 MHz [7] (20.0 dBm)\n"
                                     "        * 2447 MHz [8] (20.0 dBm)\n"
                                     "        * 2452 MHz [9] (20.0 dBm)\n"
                                     "        * 2457 MHz [10] (20.0 dBm)\n"
                                     "        * 2462 MHz [11] (20.0 dBm)\n";

TEST_CASE("wifi_parse_iw_phy_has_5ghz: reads the MHz lines", "[wifi][5ghz]") {
    struct Row {
        const char* name;
        const char* output;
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
