// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_types.h" // SlotInfo, the slot the label is resolved from
#include "core/data_root_resolver.h"
#include "filament_catalog.h"
#include "filament_database.h"
#include "filament_display_name.h"
#include "helix_test_fixture.h"
#include "spoolman_types.h" // apply_spool_to_slot: the picker-side writer

#include <filesystem>
#include <fstream>
#include <optional>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

// The material-type table: shipped rows come from assets/filaments.json's
// `types`, and the user overlay's `types` patches or extends them.

namespace fs = std::filesystem;
using helix::printer::FilamentCatalog;

namespace {

constexpr const char* kAsset = "assets/filaments.json";

struct TypesFixture : HelixTestFixture {
    fs::path dir;

    TypesFixture() {
        dir = fs::temp_directory_path() /
              ("helix-types-" + std::to_string(reinterpret_cast<uintptr_t>(this)));
        fs::create_directories(dir);
    }
    ~TypesFixture() override {
        filament::reload_materials();
        std::error_code ec;
        fs::remove_all(dir, ec);
    }

    std::string write(const std::string& name, const std::string& body) {
        auto p = (dir / name).string();
        std::ofstream(p) << body;
        return p;
    }
};

size_t asset_type_count() {
    std::ifstream f(kAsset);
    return nlohmann::json::parse(f)["types"].size();
}

} // namespace

TEST_CASE_METHOD(TypesFixture, "every shipped type row loads from the asset", "[filament][types]") {
    filament::load_materials_from(kAsset, "");
    const auto table = filament::materials();
    REQUIRE(table->size() == asset_type_count());
    REQUIRE(table->size() > 50);

    auto pla = filament::find_material("pla");
    REQUIRE(pla);
    CHECK(std::string(pla->name) == "PLA");
    CHECK(pla->nozzle_min == 190);
    CHECK(pla->nozzle_max == 220);
    CHECK(pla->bed_temp == 60);
    CHECK(pla->dry_temp_c == 45);
    CHECK(pla->density_g_cm3 == Catch::Approx(1.24f));
    CHECK(std::string(pla->compat_group) == "PLA");
    CHECK_FALSE(pla->user_defined);

    auto abs = filament::find_material("ABS");
    REQUIRE(abs);
    CHECK(abs->chamber_temp_c == 50);
    CHECK(std::string(abs->category) == "Engineering");
}

TEST_CASE_METHOD(TypesFixture, "an overlay patches only the usable fields of the rows it names",
                 "[filament][types][hand_edit]") {
    const struct {
        const char* overlay;
        int bed;
    } rows[] = {
        {R"({"types": [{"name": "pla", "bed": 65, "chamber": 0}]})", 65},
        {R"({"types": [{"bed": 90}, 7, {"name": ""}]})", 60},
        // A bare array carries products and adds no types.
        {R"([{"id": "x", "brand": "B", "name": "N", "type": "PLA"}])", 60},
        // merge_patch reads null as "delete", which would zero the field.
        {R"({"types": [{"name": "PLA", "nozzle_max": null}]})", 60},
        {R"({"types": [{"name": "PLA", "nozzle_min": "205"}]})", 60},
    };
    for (const auto& row : rows) {
        INFO(row.overlay);
        filament::load_materials_from(kAsset, write("user.json", row.overlay));
        auto pla = filament::find_material("PLA");
        REQUIRE(pla);
        CHECK(std::string(pla->name) == "PLA");
        CHECK_FALSE(pla->user_defined);
        CHECK(pla->bed_temp == row.bed);
        CHECK(pla->nozzle_min == 190);
        CHECK(pla->nozzle_max == 220);
        CHECK(pla->nozzle_recommended() == 205);
        CHECK(filament::materials()->size() == asset_type_count());
    }
}

TEST_CASE_METHOD(TypesFixture, "an overlay entry with a new name defines a type",
                 "[filament][types]") {
    auto overlay = write("user.json", R"({"types": [
        {"name": "PEKK", "nozzle_min": 330, "nozzle_max": 360, "bed": 120},
        {"name": "Tough PLA", "nozzle_min": 205, "nozzle_max": 235, "bed": 60,
         "compat_group": "PLA"}
    ]})");
    filament::load_materials_from(kAsset, overlay);

    auto pekk = filament::find_material("pekk");
    REQUIRE(pekk);
    CHECK(pekk->nozzle_min == 330);
    CHECK(pekk->nozzle_max == 360);
    CHECK(pekk->bed_temp == 120);
    CHECK(std::string(pekk->category) == "Custom");
    CHECK(pekk->user_defined);
    // Its own compat group: endless spool must not swap it with anything else.
    CHECK(std::string(pekk->compat_group) == "PEKK");
    CHECK_FALSE(filament::are_materials_compatible("PEKK", "PEEK"));
    CHECK(filament::are_materials_compatible("Tough PLA", "PLA"));
    CHECK(filament::materials()->size() == asset_type_count() + 2);
}

TEST_CASE_METHOD(TypesFixture,
                 "a user type declaring the Support category stands in only for itself",
                 "[filament][types][compat]") {
    auto overlay = write("user.json", R"({"types": [
        {"name": "PolyDissolve", "nozzle_min": 200, "nozzle_max": 220, "bed": 60,
         "category": "Support", "compat_group": "PLA"},
        {"name": "hips", "category": "Engineering"}
    ]})");
    filament::load_materials_from(kAsset, overlay);
    CHECK_FALSE(filament::are_materials_compatible("PolyDissolve", "PLA"));
    CHECK(filament::are_materials_compatible("PolyDissolve", "PolyDissolve"));
    // The category is the user's to change: a HIPS they file as a model
    // material groups with ABS and ASA again.
    CHECK(filament::are_materials_compatible("HIPS", "ASA"));
}

TEST_CASE_METHOD(TypesFixture, "a name handed out survives a reload", "[filament][types]") {
    auto overlay = write(
        "user.json",
        R"({"types": [{"name": "PEKK", "nozzle_min": 330, "nozzle_max": 360, "compat_group": "PAEK"}]})");
    filament::load_materials_from(kAsset, overlay);
    const char* group = filament::get_compatibility_group("PEKK");
    REQUIRE(group != nullptr);

    filament::load_materials_from(kAsset, "");
    CHECK(std::string(group) == "PAEK");
    CHECK_FALSE(filament::find_material("PEKK"));
}

TEST_CASE_METHOD(TypesFixture, "saving types or products keeps the overlay's other half",
                 "[filament][types][filament_catalog]") {
    // The installer seeds the overlay as `[]`; a hand-edited one may be a product list.
    auto list = write("list.json",
                      R"([{"id": "acme-pla", "brand": "Acme", "name": "PLA", "type": "PLA"}])");
    REQUIRE(FilamentCatalog::save_user_types_to({{{"name", "PLA"}, {"bed", 64}}}, list));
    auto products = FilamentCatalog::load_user_products_from(list);
    REQUIRE(products.size() == 1);
    CHECK(products[0]["id"] == "acme-pla");
    auto types = FilamentCatalog::load_user_types_from(list);
    REQUIRE(types.size() == 1);
    CHECK(types[0]["bed"] == 64);

    auto typed = write("typed.json", R"({"types": [{"name": "PLA", "bed": 64}]})");
    REQUIRE(FilamentCatalog::save_user_products_to(
        {{{"id", "acme-pla"}, {"brand", "Acme"}, {"name", "PLA"}, {"type", "PLA"}}}, typed));
    CHECK(FilamentCatalog::load_user_types_from(typed).size() == 1);
    CHECK(FilamentCatalog::load_user_products_from(typed).size() == 1);
}

TEST_CASE_METHOD(TypesFixture, "a new type without a usable nozzle range is skipped",
                 "[filament][types][hand_edit]") {
    // Kept, one with no maximum would preheat to the midpoint of 200 and 0.
    auto overlay = write("user.json", R"({"types": [
        {"name": "MyPLA", "nozzle_min": 200, "bed": 60},
        {"name": "Backwards", "nozzle_min": 260, "nozzle_max": 230, "bed": 60},
        {"name": "MaxOnly", "nozzle_max": 230},
        {"name": "Fine", "nozzle_min": 230, "nozzle_max": 230, "bed": 60}
    ]})");
    filament::load_materials_from(kAsset, overlay);
    for (const char* name : {"MyPLA", "Backwards", "MaxOnly"}) {
        INFO(name);
        CHECK_FALSE(filament::find_material(name));
    }
    CHECK(filament::find_material("Fine"));
    CHECK(filament::materials()->size() == asset_type_count() + 1);
}

TEST_CASE_METHOD(TypesFixture, "an empty overlay file is no overlay, a truncated one is corrupt",
                 "[filament][types][filament_catalog]") {
    for (const char* body : {"", "  \n"}) {
        CAPTURE(body);
        auto overlay = write("user.json", body);
        CHECK(FilamentCatalog::load_user_types_from(overlay).empty());
        CHECK(FilamentCatalog::load_user_products_from(overlay).empty());
        CHECK_FALSE(FilamentCatalog::overlay_file_is_corrupt(overlay));
        REQUIRE(FilamentCatalog::save_user_types_to({{{"name", "PLA"}, {"bed", 64}}}, overlay));
        CHECK_FALSE(fs::exists(overlay + ".bak"));
        CHECK(FilamentCatalog::load_user_types_from(overlay).size() == 1);
    }
    CHECK(FilamentCatalog::overlay_file_is_corrupt(write("cut.json", R"({"types": [ )")));
    CHECK_FALSE(FilamentCatalog::overlay_file_is_corrupt((dir / "absent.json").string()));
}

// The pure filament display-label resolver the AMS "current loaded" card reads.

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
