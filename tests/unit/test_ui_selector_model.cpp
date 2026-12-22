// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_selector_model.h"

#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ui::filter_selector_entries;
using helix::ui::group_selector_entries;
using helix::ui::selector_group_name;
using helix::ui::SelectorEntry;

namespace {

// A slice of the real printer list shape: real machines carry a manufacturer,
// the pseudo-machines ("Custom/Other", "Unknown") carry none. "PFA Micron"
// stands in for the vendors whose model names do not contain the vendor
// string (PrintersForAnts, Positron3D): label-only matching misses those.
std::vector<SelectorEntry> sample_entries() {
    return {
        {"Anycubic Kobra 2", "Anycubic", 0},
        {"Creality K1 Max", "Creality", 1},
        {"Creality K2 Plus", "Creality", 2},
        {"FlashForge Adventurer 5M", "FlashForge", 3},
        {"PFA Micron", "PrintersForAnts", 4},
        {"Qidi X-Max 3", "Qidi", 5},
        {"Custom/Other", "", 6},
        {"Unknown", "", 7},
    };
}

std::vector<std::string> labels_of(const std::vector<const SelectorEntry*>& entries) {
    std::vector<std::string> labels;
    labels.reserve(entries.size());
    for (const auto* e : entries) {
        labels.push_back(e->label);
    }
    return labels;
}

} // namespace

// Matching

TEST_CASE("Selector: a query matches label, vendor or description, ignoring case", "[selector]") {
    auto entries = sample_entries();
    CHECK(filter_selector_entries(entries, "").size() == entries.size());
    CHECK(filter_selector_entries(entries, "   ").size() == entries.size());

    // The widget catalog's entries carry a description.
    entries.push_back({"Camera", "Print & Status", 8, "Live view from your webcam"});
    const struct {
        const char* query;
        std::vector<std::string> labels;
    } rows[] = {
        {"K2 PLUS", {"Creality K2 Plus"}},
        {"5m", {"FlashForge Adventurer 5M"}}, // substring, not prefix
        {"creality", {"Creality K1 Max", "Creality K2 Plus"}},
        {"ants", {"PFA Micron"}}, // only in the vendor
        {"custom", {"Custom/Other"}},
        {"webcam", {"Camera"}}, // only in the description
        {"prusa xl", {}},
    };
    for (const auto& row : rows) {
        CAPTURE(row.query);
        CHECK(labels_of(filter_selector_entries(entries, row.query)) == row.labels);
    }
}

// Grouping and the prior-selection drill-in target

TEST_CASE("Selector: entries group by vendor, in alphabetical buckets", "[selector]") {
    using Grouping = std::vector<std::pair<std::string, std::vector<std::string>>>;
    Grouping grouping;
    // The groups point into the entries, so those outlive the loop.
    const auto entries = sample_entries();
    for (const auto& g : group_selector_entries(entries)) {
        grouping.emplace_back(g.name, labels_of(g.entries));
    }
    // An entry with no vendor is a bucket of its own, named for itself.
    CHECK(grouping == Grouping{{"Anycubic", {"Anycubic Kobra 2"}},
                               {"Creality", {"Creality K1 Max", "Creality K2 Plus"}},
                               {"Custom/Other", {"Custom/Other"}},
                               {"FlashForge", {"FlashForge Adventurer 5M"}},
                               {"PrintersForAnts", {"PFA Micron"}},
                               {"Qidi", {"Qidi X-Max 3"}},
                               {"Unknown", {"Unknown"}}});
    CHECK(group_selector_entries({}).empty());
}

TEST_CASE("Selector: a label resolves to the bucket that holds it", "[selector]") {
    const struct {
        const char* label;
        const char* bucket;
    } rows[] = {
        {"Creality K2 Plus", "Creality"},
        {"FlashForge Adventurer 5M", "FlashForge"},
        {"PFA Micron", "PrintersForAnts"},
        {"Custom/Other", "Custom/Other"},
        {"Unknown", "Unknown"},
        {"Bambu X1C", ""}, // absent
    };
    const auto entries = sample_entries();
    for (const auto& row : rows) {
        CAPTURE(row.label);
        CHECK(selector_group_name(entries, row.label) == row.bucket);
    }
    CHECK(selector_group_name({}, "Creality K1").empty());
}
