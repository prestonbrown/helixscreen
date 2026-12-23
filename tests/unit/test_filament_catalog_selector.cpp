// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui_filament_catalog_selector.h"

#include "../test_fixtures.h"
#include "config.h"
#include "core/update_queue.h"
#include "filament_database.h"
#include "filament_favorites.h"
#include "filament_variants.h"
#include "material_settings_manager.h"
#include "theme_manager.h"

#include <algorithm>
#include <sstream>

#include "../catch_amalgamated.hpp"

using helix::printer::EffectiveFilament;
using helix::ui::FilamentCatalogSelector;

namespace {
lv_obj_t* make_fragment() {
    FilamentCatalogSelector::register_callbacks();
    lv_xml_register_component_from_file("A:ui_xml/components/filament_catalog_selector.xml");
    return static_cast<lv_obj_t*>(
        lv_xml_create(lv_screen_active(), "filament_catalog_selector", nullptr));
}

/// The star toggle writes the Config singleton shared by every test in the
/// shard; snapshot and restore the id list so a starred product cannot leak
/// into another test's vendor-view ordering.
struct FavoriteIdsGuard {
    std::vector<std::string> saved;

    FavoriteIdsGuard() {
        Config* cfg = Config::get_instance();
        saved = cfg->get_string_array(helix::filament_favorites::kFavoriteIdsPath);
    }
    ~FavoriteIdsGuard() {
        Config* cfg = Config::get_instance();
        cfg->set(helix::filament_favorites::kFavoriteIdsPath, saved);
    }
};

/// A selector attached to a freshly created fragment, detached on teardown.
class SelectorFixture : public XMLTestFixture {
  public:
    lv_obj_t* root = make_fragment();
    FilamentCatalogSelector sel;

    SelectorFixture() {
        REQUIRE(root != nullptr);
        sel.attach(root);
    }
    ~SelectorFixture() override {
        sel.detach();
        helix::ui::UpdateQueue::instance().drain();
    }
};
} // namespace

TEST_CASE_METHOD(SelectorFixture, "selector populates and reports a highlighted product",
                 "[filament_picker][catalog_selector]") {
    sel.configure(std::string("PLA"), std::nullopt);
    sel.populate();

    REQUIRE(sel.current_vendor() == "Generic");
    REQUIRE(sel.current_type() == "PLA");
    REQUIRE(sel.highlighted() == nullptr);

    const EffectiveFilament* got = nullptr;
    sel.set_selection_changed([&](const EffectiveFilament* ef) { got = ef; });
    sel.select_first_product_for_test();
    REQUIRE(sel.highlighted() != nullptr);
    REQUIRE(got != nullptr);
    CHECK(got->type == "PLA");

    // The highlighted row (after the add-custom row) shows its check and
    // takes the accent; the next row's check stays transparent.
    lv_obj_t* list = lv_obj_find_by_name(root, "product_list");
    REQUIRE(lv_obj_get_child_count(list) > 2);
    auto part = [&](int row, const char* name) {
        lv_obj_t* obj = lv_obj_find_by_name(lv_obj_get_child(list, row), name);
        REQUIRE(obj != nullptr);
        return obj;
    };
    CHECK(lv_obj_get_style_text_opa(part(1, "check_indicator"), LV_PART_MAIN) == LV_OPA_COVER);
    CHECK(lv_obj_get_style_text_opa(part(2, "check_indicator"), LV_PART_MAIN) == LV_OPA_TRANSP);
    CHECK(lv_color_eq(lv_obj_get_style_text_color(part(1, "name_label"), LV_PART_MAIN),
                      theme_manager_get_color("primary")));
    CHECK(std::string(lv_label_get_text(part(1, "name_label"))) == got->name);
}

TEST_CASE_METHOD(SelectorFixture,
                 "selector merges host additional vendors and seeds a Spoolman-only one",
                 "[filament_picker][catalog_selector][preselect][spoolman]") {
    // Seed the vendor to a brand absent from the bundled catalog. The seed is
    // the slot's own brand, so it lists itself before any merge arrives.
    sel.configure(std::nullopt, std::nullopt, std::string("PolyTerra"));
    sel.populate();
    REQUIRE(sel.current_vendor() == "PolyTerra");

    // The host supplies the live (e.g. Spoolman) vendor list; the seed still
    // resolves.
    sel.set_additional_vendors({"PolyTerra"});
    CHECK(sel.current_vendor() == "PolyTerra");

    // Generic stays pinned right after the Favorites pseudo-vendor — the merge
    // appends, never reorders.
    sel.change_vendor_for_test(1);
    CHECK(sel.current_vendor() == "Generic");
}

TEST_CASE_METHOD(SelectorFixture,
                 "selector additional-vendor merge dedups against the catalog case-insensitively",
                 "[filament_picker][catalog_selector][spoolman]") {
    sel.configure(std::nullopt, std::nullopt);
    sel.populate();

    // "Overture" is a catalog brand; a differently-cased duplicate must NOT be
    // appended, and "Generic" (already pinned) must not double up either.
    sel.set_additional_vendors({"overture", "Generic", "PolyTerra"});

    // Walk the dropdown and count occurrences via the index-aligned order.
    lv_obj_t* dd = lv_obj_find_by_name(root, "vendor_dropdown");
    REQUIRE(dd != nullptr);
    std::string opts = lv_dropdown_get_options(dd);
    auto count_token = [&](const std::string& name) {
        int n = 0;
        std::string line;
        std::stringstream ss(opts);
        while (std::getline(ss, line)) {
            if (line == name)
                ++n;
        }
        return n;
    };
    CHECK(count_token("Overture") == 1);  // catalog entry kept, dup dropped
    CHECK(count_token("overture") == 0);  // lowercased dup not appended
    CHECK(count_token("Generic") == 1);   // pinned once
    CHECK(count_token("PolyTerra") == 1); // genuinely new -> appended
}

TEST_CASE_METHOD(SelectorFixture, "selector offers the allowed types as family headings",
                 "[filament_picker][catalog_selector][whitelist][family]") {
    struct Row {
        std::vector<std::string> allowed;
        const char* options;
    };
    const Row rows[] = {
        {{"pla"}, "PLA"},
        // PEEK has no Generic product: a subtract-only filter would lock users out of a
        // firmware-supported material. Headings sort first, whitelist-only entries follow.
        {{"PLA", "PEEK", "PETG"}, "PETG\nPLA\nPEEK"},
        // SILK's Generic product is stocked, so it folds under PLA.
        {{"PLA", "SILK", "PETG"}, "PETG\nPLA"},
    };
    for (const auto& row : rows) {
        INFO(row.options);
        sel.configure(std::nullopt, row.allowed);
        sel.populate();
        CHECK(sel.type_options() == row.options);
    }
}

TEST_CASE_METHOD(SelectorFixture, "selector clears highlight when vendor changes",
                 "[filament_picker][catalog_selector]") {
    sel.configure(std::string("PLA"), std::nullopt);
    sel.populate();
    sel.select_first_product_for_test();
    REQUIRE(sel.highlighted() != nullptr);

    sel.change_vendor_for_test(2); // first catalog brand after Favorites + Generic
    CHECK(sel.highlighted() == nullptr);
}

TEST_CASE_METHOD(SelectorFixture, "a type change keeps a checked product and restores the anchor",
                 "[filament_picker][catalog_selector][preselect][ordering]") {
    sel.set_preselect_on_change(true);
    // The type options are the alphabetical intersection "PETG\nPLA": index 0 PETG, 1 PLA.
    sel.configure(std::string("PETG"), std::vector<std::string>{"PLA", "PETG"});
    sel.populate();
    REQUIRE(sel.type_options() == "PETG\nPLA");

    // With no anchor from another type, PLA lands on the plain product, not the file order.
    sel.change_type_for_test(1);
    REQUIRE(sel.highlighted() != nullptr);
    CHECK(sel.highlighted()->name == "PLA");

    // A saved variant is the anchor: away to PETG and back restores it, never leaving an
    // unchecked list.
    REQUIRE(sel.preselect_product_id("sunlu-pla-plus-2-0"));
    sel.change_type_for_test(0);
    CHECK(sel.current_type() == "PETG");
    REQUIRE(sel.highlighted() != nullptr);
    CHECK(sel.highlighted()->type == "PETG");
    sel.change_type_for_test(1);
    CHECK(sel.current_type() == "PLA");
    REQUIRE(sel.highlighted() != nullptr);
    CHECK(sel.highlighted()->id == "sunlu-pla-plus-2-0");
}

TEST_CASE_METHOD(SelectorFixture, "preselect_first checks the first product but keeps a prior pick",
                 "[filament_picker][catalog_selector]") {
    sel.configure(std::string("ABS"), std::nullopt);
    sel.populate();
    REQUIRE(sel.highlighted() == nullptr);

    sel.preselect_first();
    const EffectiveFilament* first = sel.highlighted();
    REQUIRE(first != nullptr);
    CHECK(first->type == "ABS");

    // Idempotent: a second call must not clobber the existing selection.
    std::string kept_id = first->id;
    sel.preselect_first();
    REQUIRE(sel.highlighted() != nullptr);
    CHECK(sel.highlighted()->id == kept_id);
}

TEST_CASE_METHOD(SelectorFixture, "preselect_product_id lands on the exact product or does nothing",
                 "[filament_picker][catalog_selector][preselect]") {
    sel.configure(std::nullopt, std::nullopt);
    sel.populate();

    // "PLA+ 2.0" is not SUNLU's first row, so only the id seed can reach it.
    CHECK(sel.preselect_product_id("sunlu-pla-plus-2-0"));
    REQUIRE(sel.highlighted() != nullptr);
    CHECK(sel.product_names_for_test().front() == "PLA+");
    CHECK(sel.highlighted()->name == "PLA+ 2.0");
    CHECK(sel.current_vendor() == "SUNLU");
    CHECK(sel.current_type() == "PLA");

    // A deleted or retired id returns false (the host falls back to preselect_first()) and
    // leaves the selection alone. An empty id never resolves.
    CHECK_FALSE(sel.preselect_product_id("no-such-product-id"));
    CHECK_FALSE(sel.preselect_product_id(""));
    REQUIRE(sel.highlighted() != nullptr);
    CHECK(sel.highlighted()->id == "sunlu-pla-plus-2-0");
    CHECK(sel.current_vendor() == "SUNLU");
}

// A live Spoolman vendor the bundled catalog lacks must still offer a type, or the slot's
// material cannot be set, or is silently reassigned to whatever sorts first.
TEST_CASE_METHOD(SelectorFixture, "an off-catalog vendor still seeds a material type",
                 "[filament_picker][catalog_selector]") {
    struct Row {
        std::optional<std::string> material;
        std::string shown; ///< "" for any type
    };
    const Row rows[] = {
        {std::nullopt, ""},
        {"ASA-GF", filament::display_family("ASA-GF")}, // headings are families
        {"Ambrosia House Blend", "Ambrosia House Blend"},
    };
    for (const auto& row : rows) {
        INFO(row.material.value_or("(none)"));
        // AmsEditOverlay's order: configure() clears the extra vendors, the host re-supplies
        // them after populate() once the Spoolman fetch lands.
        sel.configure(row.material, std::nullopt, std::string("Ambrosia"));
        sel.populate();
        sel.set_additional_vendors({"Ambrosia"});
        REQUIRE(sel.current_vendor() == "Ambrosia");
        CHECK_FALSE(sel.current_type().empty());
        if (!row.shown.empty())
            CHECK(sel.current_type() == row.shown);
    }
}

// Favorites / starred filaments (#1100)

TEST_CASE_METHOD(XMLTestFixture, "starring a product floats it to the top, also on a later open",
                 "[filament_picker][catalog_selector][favorites]") {
    FavoriteIdsGuard guard;
    lv_obj_t* root = make_fragment();
    REQUIRE(root != nullptr);

    std::vector<std::string> before, starred;
    std::string matte_id;
    {
        FilamentCatalogSelector sel;
        sel.attach(root);
        sel.configure(std::string("PLA"), std::nullopt);
        sel.populate();
        before = sel.product_names_for_test();
        REQUIRE(before.size() > 2);
        REQUIRE(before.front() != "Matte PLA");
        const auto products = sel.products_for_test();
        const auto matte =
            std::find_if(products.begin(), products.end(),
                         [](const EffectiveFilament* p) { return p->name == "Matte PLA"; });
        REQUIRE(matte != products.end());
        matte_id = (*matte)->id;

        // The row's star toggle is the user-facing entry point.
        sel.toggle_star_for_test(matte_id);
        // Everything below the starred row keeps the display ranking.
        starred = before;
        starred.erase(std::find(starred.begin(), starred.end(), "Matte PLA"));
        starred.insert(starred.begin(), "Matte PLA");
        CHECK(sel.product_names_for_test() == starred);
        lv_obj_t* star = lv_obj_find_by_name(
            lv_obj_get_child(lv_obj_find_by_name(root, "product_list"), 1), "star_icon");
        REQUIRE(star != nullptr);
        CHECK(lv_color_eq(lv_obj_get_style_text_color(star, LV_PART_MAIN),
                          theme_manager_get_color("primary")));
        sel.detach();
    }

    FilamentCatalogSelector sel;
    sel.attach(root);
    sel.configure(std::string("PLA"), std::nullopt);
    sel.populate();
    CHECK(sel.product_names_for_test() == starred);

    // Unstarring restores the pre-star order.
    sel.toggle_star_for_test(matte_id);
    CHECK(sel.product_names_for_test() == before);

    sel.detach();
    helix::ui::UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(SelectorFixture,
                 "the favorites view lists allowed starred products flat and drops unstarred ones",
                 "[filament_picker][catalog_selector][favorites][whitelist]") {
    FavoriteIdsGuard guard;
    sel.configure(std::nullopt, std::vector<std::string>{"PLA"});
    sel.populate();
    for (const char* id : {"generic-pla", "sunlu-pla-plus-2-0", "generic-abs"})
        CHECK(helix::filament_favorites::toggle_favorite(id));

    // Favorites is the first vendor entry, and the Type dropdown is bypassed there.
    sel.change_vendor_for_test(0);
    CHECK(FilamentCatalogSelector::is_favorites_vendor(sel.current_vendor()));
    lv_obj_t* type_group = lv_obj_find_by_name(root, "type_group");
    REQUIRE(type_group != nullptr);
    CHECK(lv_obj_is_hidden(type_group));
    // Across brands, alphabetical, with the disallowed ABS hidden.
    CHECK(sel.product_names_for_test() == std::vector<std::string>{"PLA", "PLA+ 2.0"});

    bool notified_clear = false;
    sel.set_selection_changed(
        [&](const EffectiveFilament* ef) { notified_clear = (ef == nullptr); });
    sel.select_product_for_test("generic-pla");
    REQUIRE(sel.highlighted() != nullptr);
    REQUIRE_FALSE(notified_clear);

    // Unstarring the picked row drops it, clears the highlight and tells the host.
    sel.toggle_star_for_test("generic-pla");
    CHECK(sel.product_names_for_test() == std::vector<std::string>{"PLA+ 2.0"});
    CHECK(sel.highlighted() == nullptr);
    CHECK(notified_clear);
    CHECK_FALSE(helix::filament_favorites::is_favorite("generic-pla"));

    sel.toggle_star_for_test("sunlu-pla-plus-2-0");
    CHECK(sel.product_names_for_test().empty());
    CHECK(lv_obj_find_by_name(root, "empty_label") != nullptr);

    sel.change_vendor_for_test(1);
    CHECK_FALSE(lv_obj_is_hidden(type_group));
    CHECK(sel.current_vendor() == "Generic");
}

TEST_CASE_METHOD(SelectorFixture, "browsing to favorites leaves an unstarred entry pick unchecked",
                 "[filament_picker][catalog_selector][favorites]") {
    FavoriteIdsGuard guard;
    sel.configure(std::nullopt, std::nullopt);
    sel.populate();

    // One starred product the slot never used; the slot's own product stays
    // unstarred, so it does not survive into the flat favorites list.
    CHECK(helix::filament_favorites::toggle_favorite("generic-abs"));

    // Host entry state: a specific product highlighted and anchored, and
    // preselect-on-change enabled, the way the spool editor hosts the
    // selector (the standalone picker keeps the opt-out default).
    REQUIRE(sel.preselect_product_id("generic-pla"));
    REQUIRE(sel.highlighted() != nullptr);
    REQUIRE(sel.highlighted()->id == "generic-pla");
    sel.set_preselect_on_change(true);

    sel.change_vendor_for_test(0);
    REQUIRE(FilamentCatalogSelector::is_favorites_vendor(sel.current_vendor()));
    // The favorites list is non-empty (the starred ABS is there) and does not
    // contain the anchored product.
    CHECK(sel.product_names_for_test() == std::vector<std::string>{"ABS"});

    // Browsing is not picking: nothing may be highlighted, so a Save keeps
    // the slot's identity instead of adopting whichever favorite sorts first.
    CHECK(sel.highlighted() == nullptr);

    // An explicit tap still selects, and that pick is the user's to save.
    sel.select_product_for_test("generic-abs");
    REQUIRE(sel.highlighted() != nullptr);
    CHECK(sel.highlighted()->name == "ABS");
}
