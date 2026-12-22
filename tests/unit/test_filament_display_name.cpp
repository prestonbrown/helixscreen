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

using helix::compose_filament_label;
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

// A brand is deduplicated on word boundaries; a material, a closed vocabulary, by containment.
TEST_CASE("compose_filament_label: joins brand, name and material without repeating",
          "[filament][label]") {
    struct Row {
        const char* brand;
        const char* name;
        const char* material;
        const char* label;
    };
    const Row rows[] = {
        {"", "Ambrosia Pink", "", "Ambrosia Pink"},
        {"", "Ambrosia Pink", "PLA", "Ambrosia Pink PLA"},
        {"Polymaker", "Ambrosia Pink", "PLA", "Polymaker Ambrosia Pink PLA"},
        {"Polymaker", "", "PLA", "Polymaker PLA"},
        {"", "", "PETG", "PETG"},
        {"eSUN", "", "", "eSUN"},
        // Brand already in the name.
        {"Polymaker", "Polymaker PolyTerra Pink", "PLA", "Polymaker PolyTerra Pink PLA"},
        {"Polymaker", "Polymaker", "", "Polymaker"},
        {"Polymaker", "PolyTerra by Polymaker", "", "PolyTerra by Polymaker"},
        {"Polymaker", "Ambrosia by Polymaker", "PLA", "Ambrosia by Polymaker PLA"},
        {"POLYMAKER", "Polymaker PolyTerra", "", "Polymaker PolyTerra"},
        {"polymaker", "POLYMAKER POLYTERRA", "", "POLYMAKER POLYTERRA"},
        {"eSUN", "PolyTerra Pink", "PLA", "eSUN PolyTerra Pink PLA"},
        {"Poly", "Polymaker PolyTerra", "", "Poly Polymaker PolyTerra"},
        {"Sun", "Sunlu Meta", "PLA", "Sun Sunlu Meta PLA"},
        // Material already stated, anywhere, by any spelling that means it.
        {"", "Ambrosia Pink PLA", "PLA", "Ambrosia Pink PLA"},
        {"", "PLA", "PLA", "PLA"},
        {"", "Silk PLA Red", "PLA", "Silk PLA Red"},
        {"", "Ambrosia Pink pla", "PLA", "Ambrosia Pink pla"},
        {"", "Ambrosia Pink PLA", "pla", "Ambrosia Pink PLA"},
        {"", "Elegoo HIPLA", "PLA", "Elegoo HIPLA"},
        {"eSUN", "Silk Blue ePLA", "Silk PLA", "eSUN Silk Blue ePLA"},
        {"", "Ambrosia Pink PLA+", "PLA", "Ambrosia Pink PLA+"},
        {"", "Ambrosia Pink PLA+", "PLA+", "Ambrosia Pink PLA+"},
        {"eSUN", "Fire Engine Red ABS+", "ABS", "eSUN Fire Engine Red ABS+"},
        {"Kingroon", "Yellow PETG", "PETG", "Kingroon Yellow PETG"},
        {"Polymaker", "Ambrosia PLA (Pink)", "PLA", "Polymaker Ambrosia PLA (Pink)"},
        {"", "Blue PETG Translucent", "PETG", "Blue PETG Translucent"},
        {"", "Bambu PA6-CF", "PA6", "Bambu PA6-CF"},
        {"", "Bambu PA6-CF", "PA6-CF", "Bambu PA6-CF"},
        // A compound material needs every word present.
        {"", "Bambu PA6-CF", "PA6 Carbon", "Bambu PA6-CF PA6 Carbon"},
        {"", "Ambrosia PLA (Pink)", "Silk PLA", "Ambrosia PLA (Pink) Silk PLA"},
        {"", "Ambrosia Pink PLA", "PETG", "Ambrosia Pink PLA PETG"},
        {"eSUN", "Ambrosia Pink", "PETG", "eSUN Ambrosia Pink PETG"},
        // Whitespace is trimmed and collapsed before the dedup.
        {"  Polymaker  ", "  Ambrosia Pink ", " PLA ", "Polymaker Ambrosia Pink PLA"},
        {"", "Ambrosia\tPink\nMatte", "PLA", "Ambrosia Pink Matte PLA"},
        {" Polymaker ", "Polymaker   PolyTerra  PLA", "  PLA ", "Polymaker PolyTerra PLA"},
        {"   ", "  ", "\t", ""},
        {"   ", " Ambrosia Pink ", "\t", "Ambrosia Pink"},
        {"", "", "", ""},
    };
    for (const auto& r : rows) {
        INFO("'" << r.brand << "' '" << r.name << "' '" << r.material << "'");
        CHECK(compose_filament_label(r.brand, r.name, r.material) == r.label);
    }
    // A separator joins the parts that remain.
    CHECK(compose_filament_label("Polymaker", "Ambrosia Pink", "PLA", " / ") ==
          "Polymaker / Ambrosia Pink / PLA");
    CHECK(compose_filament_label("eSUN", "eSUN PLA+", "PLA+", " / ") == "eSUN PLA+");
}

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

// The Active Spool home widget prints the material on its own row, so it joins brand and name
// alone; a slot that knows only its color still has a name to show (#1264).
TEST_CASE("resolve_filament_label_parts: exposes brand, name and material separately",
          "[filament][label][regression]") {
    const SpoolIdentity polymaker = identity_of("Polymaker", "PolyTerra Ambrosia Pink", "PLA");
    SlotInfo color_only;
    color_only.status = SlotStatus::LOADED;
    color_only.material = "PLA";
    color_only.color_rgb = 0xFFB6C1;

    struct Row {
        SlotInfo slot;
        const SpoolIdentity* identity;
        const char* fallback;
        const char* brand;
        const char* name;
        const char* joined;
    };
    const Row rows[] = {
        {make_afc_slot(), &polymaker, "Light Pink", "Polymaker", "Ambrosia Pink",
         "Polymaker Ambrosia Pink"},
        {color_only, nullptr, "Light Pink", "", "Light Pink", "Light Pink"},
        // "Polymaker" is not a word inside "PolyTerra", so the brand stays.
        {color_only, &polymaker, "Light Pink", "Polymaker", "PolyTerra Ambrosia Pink",
         "Polymaker PolyTerra Ambrosia Pink"},
        {SlotInfo{}, nullptr, "", "", "", ""},
    };
    for (const auto& r : rows) {
        INFO(r.joined);
        const auto parts = helix::resolve_filament_label_parts(r.slot, r.identity, r.fallback);
        CHECK(parts.brand == r.brand);
        CHECK(parts.name == r.name);
        CHECK(compose_filament_label(parts.brand, parts.name, "") == r.joined);
        CHECK(resolve_filament_label(r.slot, r.identity, r.fallback) ==
              (*r.name ? compose_filament_label(parts.brand, parts.name, parts.material)
                       : std::string("Filament")));
    }
}
