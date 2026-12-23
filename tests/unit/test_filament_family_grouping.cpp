// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Display-only material family grouping for the filament catalog picker.
//
// Two invariants are load-bearing here:
//  1. Grouping is PRESENTATION. The `type` string a selection emits must be
//     byte-identical to what it was before grouping — OrcaSlicer matches
//     presets by that string verbatim, and MaterialSettingsManager keys user
//     temperature overrides by material name.
//  2. Grouping is not merging. ASA-CF and ASA-GF share a heading but remain
//     separately selectable entries with their own temperatures, and the user
//     must be able to tell which one they picked.

#include "ui_filament_catalog_selector.h"

#include "../test_fixtures.h"
#include "../test_helpers/sample_checks.h"
#include "ams_backend_ad5x_ifs.h"
#include "core/update_queue.h"
#include "filament_catalog.h"
#include "filament_database.h"
#include "filament_mapper.h"
#include "filament_variants.h"
#include "material_settings_manager.h"

#include <algorithm>
#include <fstream>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::printer::EffectiveFilament;
using helix::printer::FilamentCatalog;
using helix::ui::FilamentCatalogSelector;

namespace {

lv_obj_t* make_fragment() {
    FilamentCatalogSelector::register_callbacks();
    lv_xml_register_component_from_file("A:ui_xml/components/filament_catalog_selector.xml");
    return static_cast<lv_obj_t*>(
        lv_xml_create(lv_screen_active(), "filament_catalog_selector", nullptr));
}

/// Ordered product list for a vendor + family heading, driven through the real
/// dropdown path so tests exercise what the UI actually renders.
std::vector<const EffectiveFilament*> products_under(FilamentCatalogSelector& sel,
                                                     const std::string& family) {
    // type_options() is "\n"-joined; find the family's index and select it.
    std::string opts = sel.type_options();
    uint32_t idx = 0;
    size_t start = 0;
    bool found = false;
    while (start <= opts.size()) {
        size_t end = opts.find('\n', start);
        std::string entry =
            opts.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (entry == family) {
            found = true;
            break;
        }
        if (end == std::string::npos)
            break;
        start = end + 1;
        ++idx;
    }
    REQUIRE(found);
    sel.change_type_for_test(idx);
    return sel.products_for_test();
}

std::vector<std::string> types_of(const std::vector<const EffectiveFilament*>& ps) {
    std::vector<std::string> out;
    for (const auto* p : ps)
        out.push_back(p->type);
    return out;
}

// TEST_MIRROR_OK: contains() is vector membership, not logic under test
bool contains(const std::vector<std::string>& v, const std::string& s) {
    return std::find(v.begin(), v.end(), s) != v.end();
}

} // namespace

TEST_CASE("display_family reduces a material name to its base polymer",
          "[filament][family][derivation]") {
    const std::pair<const char*, const char*> rows[] = {
        {"PLA-CF", "PLA"},
        {"PLA-GF", "PLA"},
        {"PLA-AERO", "PLA"},
        {"ASA-CF", "ASA"},
        {"ASA-GF", "ASA"},
        {"ASA-AERO", "ASA"},
        {"PETG-CF", "PETG"},
        {"PETG-GF", "PETG"},
        {"PPS-CF", "PPS"},
        {"PP-GF", "PP"},
        {"PP-CF", "PP"},
        {"ABS-CF", "ABS"},
        {"PC-GF", "PC"},
        // Prefixes, and variant words on either side; "SILK" is an alias of "Silk PLA".
        {"HT-PLA-GF", "PLA"},
        {"HT-PLA", "PLA"},
        {"HS-PLA", "PLA"},
        {"Silk PLA", "PLA"},
        {"PLA Silk", "PLA"},
        {"Matte PLA", "PLA"},
        {"Wood PLA", "PLA"},
        {"SILK", "PLA"},
        // No variants: their own family.
        {"TPU", "TPU"},
        {"PC", "PC"},
        {"PLA", "PLA"},
        {"PETG", "PETG"},
        {"PVA", "PVA"},
        // Numbered nylon grades and PAHT file under PA.
        {"PA", "PA"},
        {"PA-CF", "PA"},
        {"PA-GF", "PA"},
        {"PA6", "PA"},
        {"PA6-CF", "PA"},
        {"PA6-GF", "PA"},
        {"PA12", "PA"},
        {"PA12-CF", "PA"},
        {"PA612-CF", "PA"},
        {"PA66", "PA"},
        {"PAHT", "PA"},
        {"PAHT-CF", "PA"},
        // PPA is another processing regime; an unseparated affix is part of the name.
        {"PPA", "PPA"},
        {"PPA-CF", "PPA"},
        {"PPA-GF", "PPA"},
        {"CoPE", "CoPE"},
        {"SBS", "SBS"},
        {"PCTG", "PCTG"},
        {"HIPS", "HIPS"},
        {"PC-ABS", "PC-ABS"},
        // PE (a polyolefin) and PET are unrelated.
        {"PE", "PE"},
        {"PE-CF", "PE"},
        {"PET", "PET"},
        {"PET-CF", "PET"},
        {"PET-GF", "PET"},
        // Brand decoration resolves by the shortest known prefix; unknown stays as typed.
        {"PLA SnapSpeed", "PLA"},
        {"PETG Pro", "PETG"},
        {"Unobtainium", "Unobtainium"},
        {"", ""},
    };
    for (const auto& [name, family] : rows) {
        INFO(name);
        CHECK(filament::display_family(name) == family);
    }

    // A trailing "+" strips too, and composes with the affixes; a bare "+" stays.
    const std::pair<const char*, const char*> bases[] = {
        {"PLA+", "PLA"}, {"ASA+", "ASA"}, {"ABS+", "ABS"}, {"PLA+-CF", "PLA"}, {"+", "+"}};
    for (const auto& [name, base] : bases) {
        INFO(name);
        CHECK(filament::extract_base_material(name) == base);
    }
}

TEST_CASE("display_grade keeps the fillers and drops finishes and ratings",
          "[filament][family][derivation][short-label]") {
    const std::pair<const char*, const char*> rows[] = {
        // Fillers the variant table marks filled stay: they change how the lane prints.
        {"PLA-CF", "PLA-CF"},
        {"PA-GF", "PA-GF"},
        {"PETG-CF", "PETG-CF"},
        {"Silk PLA-CF", "PLA-CF"},
        {"Wood PLA", "Wood PLA"},
        {"Silk PLA", "PLA"},
        {"Matte PLA", "PLA"},
        {"PLA-HS", "PLA"},
        {"PLA", "PLA"},
        {"", ""},
        // Hand-typed names are read once, filler and all.
        {"silk pla-cf", "PLA-CF"},
        {"pla-cf", "PLA-CF"},
        {"PETG CF", "PETG-CF"},
        {"CF", "CF"},
        {"Silk CF", "CF"},
        {"Wood-CF", "Wood-CF"},
        {"Foo-CF", "Foo-CF"},
    };
    for (const auto& [name, grade] : rows) {
        INFO(name);
        CHECK(filament::display_grade(name) == grade);
    }
}

TEST_CASE("a unit's short labels keep its lanes apart", "[filament][family][short-label]") {
    using V = std::vector<std::string>;
    // Alone, each reads its grade.
    CHECK(filament::short_labels({"Silk PLA", "PETG", "PLA-CF"}) == V{"PLA", "PETG", "PLA-CF"});
    // Names that would read alike read what sets each apart.
    CHECK(filament::short_labels({"PLA", "Silk PLA", "PLA+"}) == V{"PLA", "Silk", "PLA+"});
    // The same name twice is the same filament: both read the grade.
    CHECK(filament::short_labels({"Silk PLA", "Silk PLA"}) == V{"PLA", "PLA"});
    // A variant that would still read like another's reads its whole name.
    const V three = filament::short_labels({"Silk PLA", "Silk PLA-HS", "PLA"});
    CHECK(three == V{"Silk", "Silk PLA-HS", "PLA"});
    CHECK(filament::short_labels({"", "PLA"}) == V{"", "PLA"});
}

TEST_CASE("grades_match differs only on fillers", "[filament][family][grade]") {
    struct Row {
        const char* a;
        const char* b;
        bool match;
    };
    const Row rows[] = {
        // "+", speed and temperature ratings, Silk and Matte are the same grade.
        {"PLA", "PLA+", true},
        {"ABS+", "ABS", true},
        {"PLA", "PLA-HS", true},
        {"PETG-HF", "PETG", true},
        {"HT-PLA", "PLA", true},
        {"Silk PLA", "PLA", true},
        {"Matte PLA", "PLA", true},
        {"ASA-GF", "asa-gf", true},
        {"", "", true},
        // Fiber, foaming and particle fills are not: Glow wears a nozzle faster than CF.
        {"ASA", "ASA-GF", false},
        {"PLA-CF", "PLA", false},
        {"ASA-CF", "ASA-GF", false},
        {"PLA-AERO", "PLA", false},
        {"PLA-LW", "PLA", false},
        {"Glow PLA", "PLA", false},
        {"Wood PLA", "PLA", false},
        {"Metal PLA", "PLA", false},
        {"Marble PLA", "PLA", false},
        // Benign affixes are transparent and do not launder a filler.
        {"HT-PLA-GF", "PLA-GF", true},
        {"PLA+-CF", "PLA-CF", true},
        {"HT-PLA-GF", "HT-PLA", false},
        {"PA6-CF", "PA6", false},
        {"PA6-CF", "PA-CF", true},
        // Names the affix table cannot parse carry no filler.
        {"PLA SnapSpeed", "PLA", true},
        {"Unobtainium", "PLA", true},
    };
    for (const auto& row : rows) {
        INFO(row.a << " / " << row.b);
        CHECK(filament::grades_match(row.a, row.b) == row.match);
    }
    // Which of the two directional warnings the dialog shows.
    for (const char* filled : {"ASA-GF", "PLA-CF", "Glow PLA", "PLA-AERO"}) {
        INFO(filled);
        CHECK(filament::is_filled_grade(filled));
    }
    for (const char* plain : {"ASA", "PLA+", "Silk PLA", ""}) {
        INFO(plain);
        CHECK_FALSE(filament::is_filled_grade(plain));
    }
}

TEST_CASE("every filled database material reads as filled", "[filament][family][grade]") {
    // The affix table and the `types` table are edited independently. Any row whose
    // NAME advertises a filler must be visible to is_filled_grade(), or the
    // warning silently skips that material.
    for (const auto& mat : *filament::shipped_materials()) {
        std::string name = mat.name;
        const bool advertises_filler =
            name.find("-CF") != std::string::npos || name.find("-GF") != std::string::npos ||
            name.find("-AERO") != std::string::npos || name.find("Wood") != std::string::npos ||
            name.find("Metal") != std::string::npos || name.find("Marble") != std::string::npos ||
            name.find("Glow") != std::string::npos;
        if (!advertises_filler) {
            continue;
        }
        INFO("material=" << name);
        CHECK(filament::is_filled_grade(name));
    }
}

// FilamentMapper::materials_match() is materials_compatible(), the one answer to "same
// polymer?" that the mapper and endless spool both ask.
TEST_CASE("materials_match reduces names before comparing compat groups",
          "[filament][family][compat][filament_mapper]") {
    struct Row {
        const char* a;
        const char* b;
        bool match;
    };
    const Row rows[] = {
        {"PLA", "PLA-CF", true},
        {"PLA", "PLA+", true},
        {"ABS", "ASA", true},
        {"ASA-CF", "ASA-GF", true},
        {"PLA", "PETG", false},
        {"PLA", "ABS", false},
        {"PETG", "TPU", false},
        {"PLA", "PA", false},
        // PC-ABS keeps its ABS_ASA group rather than collapsing to PC.
        {"PC-ABS", "ABS", true},
        {"PC-ABS", "PC", false},
        // A name the reducer can read never falls through to "unknown, matches anything".
        {"PLA SnapSpeed", "ABS", false},
        {"PLA SnapSpeed", "PLA", true},
        {"HT-PLA-GF", "PETG", false},
        {"HT-PLA-GF", "PLA-CF", true},
        // Genuinely unknown names block nothing.
        {"Unobtainium", "PLA", true},
        {"Unobtainium", "Unobtainium", true},
    };
    for (const auto& row : rows) {
        INFO(row.a << " / " << row.b);
        CHECK(helix::FilamentMapper::materials_match(row.a, row.b) == row.match);
    }
}

TEST_CASE("base extraction preserves compat group for every database material",
          "[filament][family][derivation][regression]") {
    // extract_base_material() feeds FilamentMapper::materials_match(), which
    // only ever consults the compat group of the result. If reducing a material
    // to its base kept the same compat group, every materials_match() outcome
    // is provably unchanged by the affix table. This guards the whole
    // endless-spool / preflight / slot-picker surface at once.
    for (const auto& mat : *filament::shipped_materials()) {
        std::string base = filament::extract_base_material(mat.name);
        const char* g_orig = filament::get_compatibility_group(mat.name);
        const char* g_base = filament::get_compatibility_group(base);
        INFO("material=" << mat.name << " base=" << base);
        REQUIRE(g_orig != nullptr);
        REQUIRE(g_base != nullptr);
        CHECK(std::string(g_orig) == std::string(g_base));
    }
}

// OrcaSlicer matches presets by the emitted `material` string verbatim, and
// MaterialSettingsManager keys user temperature overrides by it: grouping changes the heading a
// product is filed under and nothing else.
TEST_CASE("grouping never alters the type string a product emits",
          "[filament][family][regression][orca]") {
    std::ifstream f("assets/filaments.json");
    REQUIRE(f.is_open());
    nlohmann::json doc = nlohmann::json::parse(f);
    REQUIRE(doc.contains("filaments"));
    FilamentCatalog raw = FilamentCatalog::load_full();

    size_t checked = 0;
    helix::test::SampleChecks samples;
    for (const auto& jp : doc["filaments"]) {
        const std::string id = jp.value("id", "");
        if (id.empty())
            continue;
        const auto* p = raw.resolve_id(id);
        SAMPLE_REQUIRE(samples, p != nullptr, id);
        SAMPLE_CHECK(samples, p->type == jp.value("type", ""), id);
        ++checked;
    }
    CHECK(checked > 300);
    samples.done(2 * checked);
}

TEST_CASE_METHOD(XMLTestFixture, "the ASA heading holds distinct rows that emit their own types",
                 "[filament][family][regression][orca][catalog_selector]") {
    lv_obj_t* root = make_fragment();
    REQUIRE(root != nullptr);

    FilamentCatalogSelector sel;
    sel.attach(root);
    sel.configure(std::string("ASA"), std::nullopt);
    sel.populate();
    REQUIRE(sel.current_vendor() == "Generic");
    REQUIRE(sel.current_type() == "ASA"); // family heading
    const std::string opts = sel.type_options();
    CHECK(opts.find("ASA-CF") == std::string::npos);
    CHECK(opts.find("ASA-GF") == std::string::npos);

    // The plain base material comes first, is preselected and carries no chip.
    const auto products = sel.products_for_test();
    REQUIRE(products.size() >= 3);
    CHECK(products.front()->type == "ASA");
    sel.preselect_first();
    REQUIRE(sel.highlighted() != nullptr);
    CHECK(sel.highlighted()->name == "ASA");
    CHECK(sel.row_label_for_test(sel.highlighted()) == "ASA");

    // Every row emits its OWN type when tapped, never the heading, and a variant row says so.
    std::string emitted_type;
    sel.set_selection_changed(
        [&](const EffectiveFilament* ef) { emitted_type = ef ? ef->type : std::string("<none>"); });
    std::set<std::string> labels;
    for (const auto* p : products) {
        INFO("product id=" << p->id);
        emitted_type.clear();
        sel.select_product_for_test(p->id);
        CHECK(emitted_type == p->type);
        CHECK(filament::display_family(p->type) == "ASA");
        const std::string label = sel.row_label_for_test(p);
        if (p->type != "ASA")
            CHECK(label.find(p->type) != std::string::npos);
        labels.insert(label);
    }
    const auto types = types_of(products);
    CHECK(contains(types, "ASA-CF"));
    CHECK(contains(types, "ASA-GF"));
    CHECK(labels.size() == products.size());

    sel.detach();
    helix::ui::UpdateQueue::instance().drain();
}

#if HELIX_HAS_IFS
TEST_CASE_METHOD(XMLTestFixture, "AD5X whitelist filters entries, not just headings",
                 "[filament][family][whitelist][catalog_selector]") {
    lv_obj_t* root = make_fragment();
    REQUIRE(root != nullptr);

    FilamentCatalogSelector sel;
    sel.attach(root);
    // Stock AD5X firmware whitelist, derived from the backend rather than re-typed.
    sel.configure(std::nullopt,
                  std::vector<std::string>(helix::AmsBackendAd5xIfs::kStockWhitelist.begin(),
                                           helix::AmsBackendAd5xIfs::kStockWhitelist.end()));
    sel.populate();

    // Headings collapse to the four allowed families.
    CHECK(sel.type_options() == "ABS\nPETG\nPLA\nTPU");

    // The PLA heading is only as permissive as the variants behind it: PLA-CF
    // and SILK are whitelisted and appear, PLA-GF and PLA-AERO are NOT
    // whitelisted and must not be reachable just because PLA is allowed.
    auto pla_types = types_of(products_under(sel, "PLA"));
    INFO("PLA entries: " << pla_types.size());
    CHECK(contains(pla_types, "PLA"));
    CHECK(contains(pla_types, "PLA-CF"));
    CHECK(contains(pla_types, "SILK"));
    CHECK_FALSE(contains(pla_types, "PLA-GF"));
    CHECK_FALSE(contains(pla_types, "PLA-AERO"));

    // Same for PETG: PETG-CF allowed, PETG-GF not.
    auto petg_types = types_of(products_under(sel, "PETG"));
    CHECK(contains(petg_types, "PETG"));
    CHECK(contains(petg_types, "PETG-CF"));
    CHECK_FALSE(contains(petg_types, "PETG-GF"));

    // And ABS: the whitelist has no ABS-CF, so it must not leak in.
    auto abs_types = types_of(products_under(sel, "ABS"));
    CHECK(contains(abs_types, "ABS"));
    CHECK_FALSE(contains(abs_types, "ABS-CF"));
    CHECK_FALSE(contains(abs_types, "ABS-GF"));

    sel.detach();
    helix::ui::UpdateQueue::instance().drain();
}
#endif // HELIX_HAS_IFS
