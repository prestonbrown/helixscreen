// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Whether the spool just inserted into a lane is the one that was there
// (prestonbrown/helixscreen#1710).

#include "lane_binding.h"

#include <optional>
#include <string>

#include "../catch_amalgamated.hpp"

namespace {

using helix::ams::classify_insert;
using helix::ams::InsertVerdict;
using helix::ams::SpoolEvidence;

SpoolEvidence tag(std::string uid, std::string material = "", std::optional<uint32_t> rgb = {}) {
    return SpoolEvidence{std::move(uid), std::move(material), rgb};
}

SpoolEvidence read(std::string material, std::optional<uint32_t> rgb) {
    return SpoolEvidence{"", std::move(material), rgb};
}

SpoolEvidence untagged_read(std::string material, std::optional<uint32_t> rgb) {
    SpoolEvidence e{"", std::move(material), rgb};
    e.tag_read_complete = true;
    return e;
}

} // namespace

TEST_CASE("an inserted spool is the same, a different one, or unknown", "[lane][insert_rule]") {
    constexpr auto kSame = InsertVerdict::SameSpool;
    constexpr auto kDifferent = InsertVerdict::DifferentSpool;
    constexpr auto kNoEvidence = InsertVerdict::NoEvidence;
    const auto red = read("PLA", 0xFF0000);
    const auto tagged = tag("04A1", "PLA", 0xFF0000);
    const auto untagged = untagged_read("PLA", 0xFF0000);

    struct Row {
        const char* name;
        std::optional<SpoolEvidence> before;
        SpoolEvidence now;
        InsertVerdict want;
    };
    const Row rows[] = {
        {"no spool read before", std::nullopt, tag("04A1"), kNoEvidence},
        {"nothing read now", red, SpoolEvidence{}, kNoEvidence},
        {"same tag, rewritten", tagged, tag("04A1", "PETG", 0x0000FF), kSame},
        {"new tag, same contents", tagged, tag("04B2", "PLA", 0xFF0000), kDifferent},
        {"tag before only, same look", tagged, red, kSame},
        {"tag now only, other material", red, tag("04A1", "PETG", 0xFF0000), kDifferent},
        {"tag alone against a read", tag("04A1"), red, kNoEvidence},
        {"same material and color", red, red, kSame},
        {"material case", read("petg", 0x00FF00), read("PETG", 0x00FF00), kSame},
        {"material whitespace", read(" PLA ", 0xFF0000), read("pla", 0xFF0000), kSame},
        {"blank material", read("  ", 0xFF0000), read("", 0xFF0000), kNoEvidence},
        {"alpha byte ignored", read("PLA", 0xFF00FF00u), read("PLA", 0x0000FF00u), kSame},
        {"other material", red, read("PETG", 0xFF0000), kDifferent},
        {"one step of color", red, read("PLA", 0xFF0001), kDifferent},
        {"color unread, material differs", read("PLA", std::nullopt), read("PETG", 0xFF0000),
         kDifferent},
        {"material unread, color differs", read("", 0xFF0000), read("PLA", 0x00FF00), kDifferent},
        {"similar material family", red, read("PLA-CF", 0xFF0000), kDifferent},
        {"only material matches", read("PLA", std::nullopt), red, kNoEvidence},
        {"only color matches", read("", 0xFF0000), read("", 0xFF0000), kNoEvidence},
        {"finished read, tag appears", untagged, tagged, kDifferent},
        {"finished read, tag gone", tagged, untagged, kDifferent},
        {"unfinished read, tag appears", red, tagged, kSame},
        {"two finished untagged reads", untagged, untagged, kSame},
        {"two finished reads, other material", untagged, untagged_read("ABS", 0xFF0000),
         kDifferent},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(classify_insert(row.before, row.now) == row.want);
    }
}
