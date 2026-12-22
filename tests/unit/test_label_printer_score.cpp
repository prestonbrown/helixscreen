// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "label_printer_utils.h"

#include "../catch_amalgamated.hpp"

static helix::DiscoveredPrinter make_printer(const std::string& name,
                                             const std::string& hostname = "printer.local") {
    return {name, hostname, "192.168.1.100", 9100, ""};
}

TEST_CASE("label_printer_score ranks a printer by its name and hostname", "[label]") {
    struct Row {
        const char* name;
        const char* hostname;
        int score;
    };
    const Row rows[] = {
        {"Brother QL-820NWB", "printer.local", 100},
        {"QL-800", "printer.local", 100},
        {"brother ql-820nwb", "printer.local", 100},
        {"BROTHER QL-820NWB", "printer.local", 100},
        {"Brother TD-4550DNWB", "printer.local", 100},
        {"DYMO LabelWriter 450", "printer.local", 90},
        {"Zebra ZD421", "printer.local", 80},
        {"Some Label Maker", "printer.local", 70},
        {"Unknown Printer", "BRW123456.local", 50},
        {"Random Device", "printer.local", 10},
        {"HP LaserJet Pro", "printer.local", 0},
        {"Canon PIXMA G7020", "printer.local", 0},
    };
    for (const Row& row : rows) {
        CAPTURE(row.name, row.hostname);
        CHECK(helix::label_printer_score(make_printer(row.name, row.hostname)) == row.score);
    }
}

TEST_CASE("pick_discovered_printer only replaces an automatic pick", "[label]") {
    const std::vector<helix::RankedNetworkPrinter> ranked = {
        {"192.168.1.205", "raw"}, // a label printer ranks first
        {"192.168.1.239", "ipp"},
        {"192.168.1.88", "ipp"},
    };
    struct Row {
        const char* name;
        const char* saved;
        const char* protocol;
        bool automatic;
        bool empty_list;
        int select, show;
    };
    const Row rows[] = {
        // IPP answered first and its printer was saved; the label printer ranks above it now.
        {"automatic pick beaten", "192.168.1.239", "ipp", true, false, 0, 0},
        {"nothing saved", "", "raw", true, false, 0, 0},
        {"automatic pick already best", "192.168.1.205", "raw", true, false, -1, 0},
        {"the user's choice stays", "192.168.1.88", "ipp", false, false, -1, 2},
        {"same address, other protocol", "192.168.1.205", "ipp", false, false, -1, -1},
        {"empty list", "", "raw", true, true, -1, -1},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const auto pick = helix::pick_discovered_printer(
            row.empty_list ? std::vector<helix::RankedNetworkPrinter>{} : ranked, row.saved,
            row.protocol, row.automatic);
        CHECK(pick.select == row.select);
        CHECK(pick.show == row.show);
    }
}
