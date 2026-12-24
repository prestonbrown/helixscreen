// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_filament_product_edit_overlay.h"
#include "ui_modal.h"
#include "ui_nav.h"
#include "ui_nav_manager.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/overlay_nav_scope.h"
#include "filament_catalog.h"
#include "filament_variants.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix_test_fixture.h"
#include "scope_exit.h"
#include "spoolman_types.h"

#include <fstream>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::printer::FilamentCatalog;

namespace {
constexpr const char* kFix = "tests/fixtures/filaments_edit_queries_test.json";

FilamentCatalog load_edit_fixture() {
    return FilamentCatalog::load_from_file(kFix, /*codes_only=*/false, "");
}

std::vector<std::string> labels_of(const std::vector<FilamentCatalog::FamilyVariant>& vs) {
    std::vector<std::string> out;
    out.reserve(vs.size());
    for (const auto& v : vs) {
        out.push_back(v.label);
    }
    return out;
}

SpoolInfo spool_with(const char* vendor, const char* material) {
    SpoolInfo s;
    s.vendor = vendor;
    s.material = material;
    return s;
}

} // namespace

TEST_CASE("a type spelling splits into family and variant, and composes back",
          "[catalog][edit-spool]") {
    struct Row {
        const char* type;
        const char* family;
        const char* label;
        bool canonical; ///< compose_family_type gives this spelling back
    };
    const Row rows[] = {
        {"PLA", "PLA", "Basic", true},
        {"PLA-CF", "PLA", "CF", true},
        {"PLA+", "PLA", "+", true},
        {"Silk PLA", "PLA", "Silk", true},
        {"Glow PLA", "PLA", "Glow", false},
        {"PLA-HS", "PLA", "HS", false},
        {"ASA", "ASA", "Basic", false},
        // Every spelling of a recycled grade files under its polymer.
        {"rPLA", "PLA", "Recycled", true},
        {"RePETG", "PETG", "Recycled", false},
        {"repetg", "PETG", "Recycled", false},
        {"REPETG", "PETG", "Recycled", false},
        {"Re-PETG", "PETG", "Recycled", false},
        {"rPETG", "PETG", "Recycled", false},
        {"R-PLA", "PLA", "Recycled", false},
        {"Recycled PETG", "PETG", "Recycled", false},
        {"recycled-pla", "PLA", "Recycled", false},
        // Only a remainder the database knows is stripped.
        {"Resin", "Resin", "Basic", false},
        {"Recycled", "Recycled", "Basic", false},
        {"Re", "Re", "Basic", false},
        {"PETG", "PETG", "Basic", false},
    };
    for (const auto& row : rows) {
        INFO(row.type);
        CHECK(filament::display_family(row.type) == row.family);
        CHECK(filament::variant_label(row.type) == row.label);
        CHECK(filament::variant_label(row.type, row.family) == row.label);
        if (row.canonical)
            CHECK(filament::compose_family_type(row.family, row.label) == row.type);
    }
    // A hardness suffix is a variant only when the family is given.
    CHECK(filament::variant_label("TPU-85A", "TPU") == "85A");
    CHECK(filament::variant_label("") == "Basic");
    CHECK(filament::compose_family_type("PLA", "") == "PLA");
    // A filler reduces first, then the recycled marker.
    CHECK(filament::display_family("RePETG-CF") == "PETG");
}

TEST_CASE_METHOD(HelixTestFixture, "the catalog groups decorated types into families and variants",
                 "[catalog][edit-spool]") {
    auto cat = load_edit_fixture();
    // The decorated PLA spellings and rPLA collapse to PLA; PETG+HF is a material of its own.
    CHECK(cat.all_families() == std::vector<std::string>{"PETG", "PETG+HF", "PLA", "SnapSpeed"});

    const auto vs = cat.variants_in_family("PLA");
    CHECK(labels_of(vs) == std::vector<std::string>{"Basic", "+", "CF", "HS", "Recycled", "Silk"});
    for (const auto& v : vs) {
        INFO(v.sample_type << " / " << v.label);
        CHECK(filament::variant_label(v.sample_type, "PLA") == v.label);
        CHECK(filament::compose_family_type("PLA", v.label) == v.sample_type);
    }
    CHECK(cat.variants_in_family("pla").size() == 6);

    const auto unknown = cat.variants_in_family("PPS");
    REQUIRE(unknown.size() == 1);
    CHECK(unknown[0].label == "Basic");
    CHECK(unknown[0].sample_type == "PPS");
}

TEST_CASE_METHOD(HelixTestFixture,
                 "families_allowing keeps only the families an allowed type is in",
                 "[catalog][edit-spool]") {
    auto cat = load_edit_fixture();
    REQUIRE(cat.all_families().size() == 4);

    // PETG, PETG+HF and SnapSpeed hold no PLA product.
    CHECK(cat.families_allowing({"PLA"}) == std::vector<std::string>{"PLA"});

    INFO("any allowed variant keeps the family, whatever its case");
    CHECK(cat.families_allowing({"pla-hs"}) == std::vector<std::string>{"PLA"});

    INFO("an allowed type no variant carries is a family of its own, in its list spelling");
    CHECK(cat.families_allowing({"pla-hs", "SILK"}) == std::vector<std::string>{"PLA", "SILK"});
}

TEST_CASE_METHOD(HelixTestFixture, "brands_in_family scopes to the material",
                 "[catalog][edit-spool]") {
    auto cat = load_edit_fixture();
    const auto pla_brands = cat.brands_in_family("PLA");
    REQUIRE(pla_brands.size() == 3);
    CHECK(pla_brands[0] == "Creality");
    CHECK(pla_brands[1] == "Generic");
    CHECK(pla_brands[2] == "Polymaker");
    // eSUN's only product is PETG+HF, which the reducer keeps as its own
    // family, so it does not reach the PETG row.
    const auto petg_brands = cat.brands_in_family("PETG");
    REQUIRE(petg_brands.size() == 1);
    CHECK(petg_brands[0] == "Polymaker");
    CHECK(cat.brands_in_family("PA").empty());
}

TEST_CASE_METHOD(HelixTestFixture, "products_in_family scopes to brand and material",
                 "[catalog][edit-spool]") {
    auto cat = load_edit_fixture();
    const auto generic_pla = cat.products_in_family("Generic", "PLA");
    // Generic's PLA family products: PLA, PLA-CF, PLA+, Silk PLA and the
    // recycled rPLA.
    REQUIRE(generic_pla.size() == 5);
    for (const auto* p : generic_pla) {
        CHECK(p->brand == "Generic");
        CHECK(filament::display_family(p->type) == "PLA");
    }
    // Case-insensitive on both arguments.
    CHECK(cat.products_in_family("generic", "pla").size() == 5);
    CHECK(cat.products_in_family("eSUN", "PLA").empty());
    CHECK(cat.products_in_family("eSUN", "PETG+HF").size() == 1);
}

TEST_CASE("product display order: base, then names extending it, then the rest",
          "[catalog][edit-spool][ordering]") {
    using helix::printer::EffectiveFilament;
    auto make = [](const char* name, const char* type) {
        EffectiveFilament f;
        f.id = name;
        f.brand = "SUNLU";
        f.name = name;
        f.type = type;
        return f;
    };
    std::vector<EffectiveFilament> owned{
        make("Wood PLA", "PLA"),   make("PLA Matte", "PLA"), make("PLA+ 2.0", "PLA"),
        make("Silk PLA+", "PLA"),  make("PLA+", "PLA"),      make("Support for PLA", "PLA"),
        make("PLA Marble", "PLA"), make("PLA", "PLA"),       make("PLA-CF", "PLA-CF")};
    std::vector<const EffectiveFilament*> products;
    for (const auto& f : owned)
        products.push_back(&f);

    helix::printer::sort_for_display(products, "PLA");

    std::vector<std::string> names;
    for (const auto* p : products)
        names.push_back(p->name);
    CHECK(names == std::vector<std::string>{"PLA", "PLA+", "PLA+ 2.0", "PLA-CF", "PLA Marble",
                                            "PLA Matte", "Silk PLA+", "Wood PLA",
                                            "Support for PLA"});
}

TEST_CASE("recent families and brands keep first-seen order", "[catalog][edit-spool]") {
    const std::vector<SpoolInfo> spools{
        spool_with("eSUN", "PLA-CF"),    spool_with("esun", "Silk PLA"),
        spool_with("Polymaker", "PETG"), spool_with("eSUN", "PLA"), // dup family, skipped
        spool_with("", "ABS"),           spool_with("NoBrand", ""), // empty sides skipped
    };
    CHECK(recent_material_families(spools) == std::vector<std::string>{"PLA", "PETG", "ABS"});
    CHECK(recent_brands(spools) == std::vector<std::string>{"eSUN", "Polymaker", "NoBrand"});
}

using helix::ui::FilamentProductEditOverlay;

TEST_CASE_METHOD(
    LVGLUITestFixture,
    "Two filament product panels each title themselves and offer Delete only for an edit",
    "[filament_catalog][modal]") {
    // The Filament panel and the AMS editor each keep one alive all session.
    helix::test::OverlayNavScope nav(test_screen());
    FilamentProductEditOverlay add_panel;
    FilamentProductEditOverlay edit_panel;
    helix::ScopeExit teardown([&] {
        add_panel.destroy_overlay_ui();
        edit_panel.destroy_overlay_ui();
    });
    const auto widget = [](FilamentProductEditOverlay& panel, const char* name) {
        lv_obj_t* obj = lv_obj_find_by_name(panel.get_root(), name);
        REQUIRE(obj != nullptr);
        return obj;
    };
    const auto title = [&](FilamentProductEditOverlay& panel) {
        return std::string(lv_label_get_text(widget(panel, "header_title")));
    };
    const auto delete_shown = [&](FilamentProductEditOverlay& panel) {
        return !lv_obj_is_hidden(widget(panel, "btn_product_delete"));
    };
    const auto close = [&](FilamentProductEditOverlay& panel) {
        panel.close();
        process_lvgl(20);
    };

    // An id the shipped catalog does not hold is the user's own: it can be deleted.
    for (int round = 0; round < 2; ++round) {
        REQUIRE(edit_panel.show_for_edit(test_screen(), "test_user_only_product"));
        process_lvgl(20);
        const std::string edit_title = title(edit_panel);
        CHECK_FALSE(edit_title.empty());
        CHECK(delete_shown(edit_panel));
        close(edit_panel);

        REQUIRE(add_panel.show_for_add(test_screen()));
        process_lvgl(20);
        CHECK_FALSE(title(add_panel).empty());
        CHECK(title(add_panel) != edit_title);
        CHECK_FALSE(delete_shown(add_panel));
        close(add_panel);

        // A shipped product the user never overrode has nothing to delete.
        REQUIRE(edit_panel.show_for_edit(test_screen(), "creality-cr-pla"));
        process_lvgl(20);
        CHECK_FALSE(delete_shown(edit_panel));
        close(edit_panel);
    }
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "A chamber entry of 0 or below saves as 0 and survives reopening",
                 "[filament_catalog][modal]") {
    using helix::printer::FilamentCatalog;
    const auto stored_chamber = [] {
        for (const auto& p : FilamentCatalog::load_user_products()) {
            if (p.value("id", "") == "test_chamber_low") {
                return p.value("chamber", -1);
            }
        }
        return -2;
    };
    helix::test::OverlayNavScope nav(test_screen());
    const auto save = [this](FilamentProductEditOverlay& panel) {
        lv_obj_send_event(lv_obj_find_by_name(panel.get_root(), "btn_product_save"),
                          LV_EVENT_CLICKED, nullptr);
        process_lvgl(20);
    };
    for (const char* entry : {"0", "-18"}) {
        CAPTURE(entry);
        FilamentProductEditOverlay panel;
        helix::ScopeExit teardown([&] { panel.destroy_overlay_ui(); });
        REQUIRE(panel.show_for_add(test_screen()));
        process_lvgl(20);
        lv_textarea_set_text(lv_obj_find_by_name(panel.get_root(), "field_id"), "test_chamber_low");
        lv_textarea_set_text(lv_obj_find_by_name(panel.get_root(), "field_chamber"), entry);
        save(panel);
        CHECK(stored_chamber() == 0);

        REQUIRE(panel.show_for_edit(test_screen(), "test_chamber_low"));
        process_lvgl(20);
        lv_obj_t* field = lv_obj_find_by_name(panel.get_root(), "field_chamber");
        REQUIRE(field != nullptr);
        CHECK(std::string(lv_textarea_get_text(field)) != "");
        save(panel);
        CHECK(stored_chamber() == 0);

        auto products = FilamentCatalog::load_user_products();
        FilamentCatalog::remove_product(products, "test_chamber_low");
        FilamentCatalog::save_user_products(products);
    }
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Back from a filament form with edits asks once, and without edits just goes back",
                 "[filament_catalog][modal]") {
    helix::test::OverlayNavScope nav(test_screen());
    FilamentProductEditOverlay panel;
    helix::ScopeExit teardown([&] { panel.destroy_overlay_ui(); });
    const auto press_back = [this] {
        NavigationManager::instance().mark_user_back();
        helix::nav::go_back();
        process_lvgl(20);
    };
    const auto saved_enabled = [&panel] {
        return !lv_obj_has_state(lv_obj_find_by_name(panel.get_root(), "btn_product_save"),
                                 LV_STATE_DISABLED);
    };

    REQUIRE(panel.show_for_add(test_screen()));
    process_lvgl(20);
    CHECK_FALSE(saved_enabled());
    press_back();
    CHECK_FALSE(panel.is_visible());

    REQUIRE(panel.show_for_add(test_screen()));
    process_lvgl(20);
    lv_textarea_set_text(lv_obj_find_by_name(panel.get_root(), "field_brand"), "Polymaker");
    CHECK(saved_enabled());
    press_back();
    lv_obj_t* question = ModalStack::instance().top_dialog();
    REQUIRE(panel.is_visible());
    REQUIRE(question != nullptr);
    press_back(); // a second Back while the question is up is the same question
    CHECK(ModalStack::instance().top_dialog() == question);

    // Discard goes back without writing anything.
    lv_obj_send_event(lv_obj_find_by_name(question, "btn_primary"), LV_EVENT_CLICKED, nullptr);
    process_lvgl(20);
    CHECK_FALSE(panel.is_visible());
}
