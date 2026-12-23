// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_filament_display_name.cpp
 * @brief The pure filament display-label resolver the AMS "current loaded" card reads.
 */

#include "ams_types.h" // SlotInfo, the slot the label is resolved from
#include "filament_display_name.h"
#include "spoolman_types.h" // apply_spool_to_slot — the picker-side writer

#include <optional>
#include <string>

#include "../catch_amalgamated.hpp"

using helix::SlotInfo;
using helix::SlotStatus;

using helix::resolve_filament_label;
using helix::SpoolIdentity;

namespace {

/// A slot as AFC reports it: name + material present, brand blocked upstream.
SlotInfo make_afc_slot() {
    SlotInfo slot;
    slot.slot_index = 0;
    slot.status = SlotStatus::LOADED;
    slot.spool_name = "Ambrosia Pink";
    slot.color_name = ""; // never populated on the AFC parse path
    slot.material = "PLA";
    slot.spoolman_id = 42;
    slot.color_rgb = 0xFFB6C1; // describe_color() calls this "Light Pink"
    return slot;
}

} // namespace

namespace {

struct SlotFields {
    const char* spool_name = "";
    const char* brand = "";
    const char* material = "";
    const char* color_name = "";
};

SpoolIdentity identity_of(const char* vendor, const char* name, const char* material) {
    SpoolIdentity id;
    id.vendor = vendor;
    id.filament_name = name;
    id.material = material;
    return id;
}

} // namespace

// Slot fields outrank the Spoolman identity, which fills only what the slot lacks; a spool name
// outranks color_name, which outranks the computed color fallback.
TEST_CASE("resolve_filament_label: layers the slot, the identity and the color name",
          "[filament][label][regression]") {
    const SpoolIdentity polymaker = identity_of("Polymaker", "PolyTerra Ambrosia Pink", "PLA");
    SpoolIdentity ids_only; // ids alone are not a label
    ids_only.filament_id = 7;
    ids_only.color_hex = "#FFB6C1";
    REQUIRE_FALSE(ids_only.valid());
    const SlotFields afc{"Ambrosia Pink", "", "PLA", ""}; // AFC never sets color_name

    struct Row {
        const char* name;
        SlotFields slot;
        std::optional<SpoolIdentity> identity;
        const char* fallback;
        const char* last_resort; ///< nullptr for the default
        const char* label;
    };
    const Row rows[] = {
        {"slot outranks identity",
         {"My Custom Name", "MyBrand", "PETG"},
         polymaker,
         "Light Pink",
         nullptr,
         "MyBrand My Custom Name PETG"},
        {"identity adds the brand", afc, polymaker, "Light Pink", nullptr,
         "Polymaker Ambrosia Pink PLA"},
        {"identity adds name and material",
         {"", "eSUN"},
         polymaker,
         "Light Pink",
         nullptr,
         "eSUN PolyTerra Ambrosia Pink PLA"},
        {"identity adds name and brand",
         {"", "", "PETG"},
         polymaker,
         "Light Pink",
         nullptr,
         "Polymaker PolyTerra Ambrosia Pink PETG"},
        {"identity alone",
         {},
         polymaker,
         "Light Pink",
         nullptr,
         "Polymaker PolyTerra Ambrosia Pink PLA"},
        {"no identity", afc, std::nullopt, "Light Pink", nullptr, "Ambrosia Pink PLA"},
        {"unusable identity", afc, ids_only, "Light Pink", nullptr, "Ambrosia Pink PLA"},
        {"unusable identity, bare slot",
         {"", "", "PLA"},
         ids_only,
         "Light Pink",
         nullptr,
         "Light Pink PLA"},
        {"color_name",
         {"", "", "PLA", "Jet Black"},
         std::nullopt,
         "Dark Gray",
         nullptr,
         "Jet Black PLA"},
        {"spool name over color_name",
         {"Ambrosia Pink", "", "PLA", "Jet Black"},
         std::nullopt,
         "Dark Gray",
         nullptr,
         "Ambrosia Pink PLA"},
        {"identity name over color_name",
         {"", "", "PLA", "Jet Black"},
         identity_of("", "PolyTerra Ambrosia Pink", ""),
         "Dark Gray",
         nullptr,
         "PolyTerra Ambrosia Pink PLA"},
        {"computed color last",
         {"", "eSUN", "PLA"},
         std::nullopt,
         "Light Pink",
         nullptr,
         "eSUN Light Pink PLA"},
        {"blank fallback skipped", {"", "", "PLA"}, std::nullopt, "   ", nullptr, "PLA"},
        {"never empty", {}, std::nullopt, "", nullptr, "Filament"},
        {"whitespace only", {"   ", "\t", "  ", "\n"}, std::nullopt, "   ", nullptr, "Filament"},
        {"caller's last resort", {}, std::nullopt, "", "External", "External"},
        {"blank last resort", {}, std::nullopt, "", "   ", "Filament"},
        {"last resort unused", {"", "", "PLA"}, std::nullopt, "", "External", "PLA"},
        {"vendor already in the spool name",
         {"Polymaker PolyTerra Ambrosia Pink", "", "PLA"},
         polymaker,
         "Light Pink",
         nullptr,
         "Polymaker PolyTerra Ambrosia Pink PLA"},
        {"material already in the identity name",
         {},
         identity_of("Polymaker", "Polymaker PolyTerra Ambrosia Pink PLA", "PLA"),
         "Light Pink",
         nullptr,
         "Polymaker PolyTerra Ambrosia Pink PLA"},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        SlotInfo slot;
        slot.color_rgb = 0; // no color recorded
        slot.spool_name = r.slot.spool_name;
        slot.brand = r.slot.brand;
        slot.material = r.slot.material;
        slot.color_name = r.slot.color_name;
        const SpoolIdentity* identity = r.identity ? &*r.identity : nullptr;
        CHECK((r.last_resort ? resolve_filament_label(slot, identity, r.fallback, r.last_resort)
                             : resolve_filament_label(slot, identity, r.fallback)) == r.label);
    }

    // AFC parses filament_name and never learns the vendor; the Spoolman picker goes through
    // apply_spool_to_slot(). Both write spool_name, so they must agree on what it means.
    SpoolInfo spool;
    spool.id = 42;
    spool.vendor = "Polymaker";
    spool.material = "PLA";
    spool.filament_name = "Ambrosia Pink";
    SlotInfo picked;
    apply_spool_to_slot(picked, spool);
    const SpoolIdentity identity = identity_of("Polymaker", "Ambrosia Pink", "PLA");
    const std::string label = "Polymaker Ambrosia Pink PLA";
    CHECK(resolve_filament_label(picked, &identity, "Light Pink") == label);
    CHECK(resolve_filament_label(make_afc_slot(), &identity, "Light Pink") == label);
    CHECK(resolve_filament_label(picked, nullptr, "Light Pink") == label);
}
