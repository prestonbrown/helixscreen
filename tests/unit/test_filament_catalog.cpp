// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "filament_catalog.h"
#include "filament_database.h"
#include "filament_product_form.h"
#include "helix_test_fixture.h"
#include "test_helpers/unique_temp_dir.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <unistd.h>
#include <utility>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::printer::FilamentCatalog;
using helix::ui::build_product_json;
using helix::ui::derive_product_id;
using helix::ui::FilamentFormValues;
using helix::ui::validate_product_form;

namespace {
constexpr const char* FIX = "tests/fixtures/filaments_test.json";
constexpr const char* kUserFix = "tests/fixtures/user_filaments_test.json";
} // namespace

TEST_CASE_METHOD(HelixTestFixture, "a product takes its type's fields unless it states its own",
                 "[filament_catalog]") {
    auto cat = FilamentCatalog::load_from_file(FIX, false, "");
    struct Row {
        const char* id;
        int nozzle_min, nozzle_max, bed;
    };
    for (const auto& row : {Row{"polymaker-pla-pro", 190, 220, 60},     // thin: inherits PLA
                            Row{"polymaker-abs-pro", 270, 290, 105}}) { // explicit
        INFO(row.id);
        const auto* p = cat.resolve_id(row.id);
        REQUIRE(p != nullptr);
        CHECK(p->nozzle_min == row.nozzle_min);
        CHECK(p->nozzle_max == row.nozzle_max);
        CHECK(p->bed_temp == row.bed);
    }
    CHECK(cat.resolve_id("polymaker-pla-pro")->compat_group == std::string("PLA"));

    auto coded = FilamentCatalog::load_from_file(FIX, /*codes_only=*/true, "cfs");
    CHECK(coded.all_products().size() == 1); // only the cfs-coded entry
    CHECK(coded.resolve_id("polymaker-abs-pro") == nullptr);
    CHECK(coded.resolve_code("cfs", "99999") == nullptr);
    const auto* p = coded.resolve_code("cfs", "01001");
    REQUIRE(p != nullptr);
    CHECK(p->brand == "Creality");
    CHECK(p->type == "PLA");
}

TEST_CASE_METHOD(HelixTestFixture, "orca ids: only an id exactly one product carries",
                 "[filament_catalog][orca]") {
    constexpr const char* kBuiltin = "tests/fixtures/orca_ids_builtin.json";
    constexpr const char* kOverlay = "tests/fixtures/orca_ids_overlay.json";

    SECTION("built-ins alone") {
        const auto ids = FilamentCatalog::orca_id_map_from(kBuiltin, "");
        REQUIRE(ids.count("acme-pla") == 1);
        CHECK(ids.at("acme-pla") == "UNIQUE01");
        CHECK(ids.count("acme-pp") == 0); // SHARED01 names two products
        CHECK(ids.count("acme-petg-cf") == 0);
        CHECK(ids.count("acme-pc") == 0); // no orca_id
        // A Bambu GF code matches no preset on the Moonraker path (Lane Status Surface §5).
        CHECK(ids.count("acme-pla-matte") == 0);
        REQUIRE(ids.count("acme-tpu") == 1);
        CHECK(ids.at("acme-tpu") == "OVERLAY_TAKEN");
    }

    SECTION("with the user overlay") {
        const auto ids = FilamentCatalog::orca_id_map_from(kBuiltin, kOverlay);
        CHECK(ids.at("acme-pla") == "UNIQUE01");
        // An override with no orca_id of its own carries none.
        CHECK(ids.count("acme-abs") == 0);
        // An override with its own orca_id carries that one.
        REQUIRE(ids.count("acme-asa") == 1);
        CHECK(ids.at("acme-asa") == "OVERLAY_ASA");
        // A user product sharing a built-in's id makes it ambiguous for both.
        CHECK(ids.count("acme-tpu") == 0);
        CHECK(ids.count("user-tpu") == 0);
    }
}

// OrcaSlicer 2.5 matches a lane's filament_id only against its OF* product
// hashes; any other id falls back to type matching with a notice. Earlier Orca
// versions never read the field.
TEST_CASE_METHOD(HelixTestFixture, "orca ids: the shipped catalog carries Orca 2.5 product ids",
                 "[filament_catalog][orca]") {
    const auto ids = FilamentCatalog::orca_id_map_from("assets/filaments.json", "");
    REQUIRE(ids.size() > 200);

    // The example Orca's docs/HLSD/filament_id.md derives by hand.
    REQUIRE(ids.count("polymaker-polylite-pla") == 1);
    CHECK(ids.at("polymaker-polylite-pla") == "OF5CgdDq");

    for (const auto& [product, orca_id] : ids) {
        INFO(product << " -> " << orca_id);
        CHECK(orca_id.size() == 8);
        CHECK(orca_id.rfind("OF", 0) == 0);
    }
}

TEST_CASE_METHOD(HelixTestFixture, "queries by brand and type", "[filament_catalog]") {
    auto cat = FilamentCatalog::load_from_file(FIX, false, "");
    CHECK(cat.products_for_brand("Polymaker").size() == 2);
    CHECK(cat.products_for_type("PLA").size() == 2);
}

TEST_CASE_METHOD(HelixTestFixture, "user overlay overrides and adds", "[filament_catalog]") {
    auto cat = FilamentCatalog::load_with_overlay("tests/fixtures/filaments_test.json",
                                                  "tests/fixtures/user_filaments_test.json");
    const auto* abs = cat.resolve_id("polymaker-abs-pro");
    REQUIRE(abs != nullptr);
    CHECK(abs->nozzle_min == 265); // overridden by user
    CHECK(abs->nozzle_max == 285);
    const auto* added = cat.resolve_id("acme-custom-petg");
    REQUIRE(added != nullptr); // new user product
    CHECK(added->brand == "Acme");
    CHECK(added->bed_temp == 80); // inherited from PETG type
}

TEST_CASE_METHOD(HelixTestFixture, "user overlay accepts legacy bare-array product form",
                 "[filament_catalog]") {
    // Backward-compat: a pre-#1120 overlay is a bare JSON array of products with
    // no orca_type_map. The reader must still merge those products — the legacy
    // read path #1120 preserves. The shared fixture is in object form, so this
    // branch needs its own case.
    helix::test::ScopedTempDir overlay("helix_user_bare_array_products_test");
    const std::string TMP = overlay.file("overlay.json");
    {
        std::ofstream out(TMP);
        out << R"([{"id":"legacy-user-petg","brand":"Legacy","name":"Old PETG",)"
            << R"("type":"PETG","nozzle":230}])";
    }
    auto cat = FilamentCatalog::load_with_overlay("tests/fixtures/filaments_test.json", TMP);
    const auto* added = cat.resolve_id("legacy-user-petg");
    REQUIRE(added != nullptr);
    CHECK(added->brand == "Legacy");
    CHECK(added->nozzle_recommended == 230);
}

TEST_CASE_METHOD(HelixTestFixture, "load_user_orca_type_map_from reads the map from object form",
                 "[filament_catalog]") {
    // "" is the suppress entry: orca_match_type() emits nothing for that type, so it must
    // come back verbatim.
    const auto m = FilamentCatalog::load_user_orca_type_map_from(kUserFix);
    REQUIRE(m.size() == 3);
    CHECK(m.at("PLA-BioTough") == "PLA");
    CHECK(m.at("CustomASA") == "ASA");
    CHECK(m.at("WeirdResin") == "");

    // SubjectInitializer passes first_existing(), which is "" when no overlay is present.
    CHECK(FilamentCatalog::load_user_orca_type_map_from("").empty());
    CHECK(FilamentCatalog::load_user_orca_type_map_from("tests/fixtures/does_not_exist.json")
              .empty());
    helix::test::ScopedTempDir overlay("helix_user_no_map_test");
    const std::string tmp = overlay.file("overlay.json");
    for (const char* text :
         {R"([{"id":"x","type":"PLA"}])", R"({"filaments":[{"id":"x","type":"PLA"}]})"}) {
        INFO(text);
        std::ofstream(tmp) << text;
        CHECK(FilamentCatalog::load_user_orca_type_map_from(tmp).empty());
    }
}

namespace {
// Helper: read a small file into a string (empty string on failure).
std::string read_small_file(const std::string& path) {
    std::ifstream in(path);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}
} // namespace

TEST_CASE_METHOD(HelixTestFixture, "save_user_products_to replaces products and keeps the rest",
                 "[filament_catalog][user_save]") {
    const std::vector<nlohmann::json> one = {
        {{"id", "new-entry"}, {"type", "PETG"}, {"source", "user"}}};
    struct Row {
        const char* name;
        const char* before;
        std::vector<nlohmann::json> saved;
        std::map<std::string, std::string> map_after;
        bool backed_up; ///< unparseable originals are kept in <path>.bak for hand recovery
    };
    const Row rows[] = {
        {"object with a type map",
         R"({"filaments":[{"id":"old","type":"PLA"}],"orca_type_map":{"MyResin":"PLA","Weird":""}})",
         one,
         {{"MyResin", "PLA"}, {"Weird", ""}},
         false},
        {"legacy bare array", R"([{"id":"legacy-entry","type":"PLA"}])", one, {}, false},
        {"not JSON", "this is not json", one, {}, true},
        {"truncated mid-edit",
         R"({"orca_type_map":{"PreciousHint":"PLA"}, "filaments":[)",
         one,
         {},
         true},
        {"empty save",
         R"({"filaments":[{"id":"will-be-replaced"}],"orca_type_map":{"X":"PLA"}})",
         {},
         {{"X", "PLA"}},
         false},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        helix::test::ScopedTempDir save_dir("helix_user_save_test");
        const std::string path = save_dir.file("overlay.json");
        std::ofstream(path) << row.before;

        REQUIRE(FilamentCatalog::save_user_products_to(row.saved, path));

        const auto doc = nlohmann::json::parse(read_small_file(path));
        REQUIRE(doc.is_object());
        REQUIRE(doc["filaments"].size() == row.saved.size());
        if (!row.saved.empty())
            CHECK(doc["filaments"][0]["id"] == "new-entry");
        CHECK(FilamentCatalog::load_user_orca_type_map_from(path) == row.map_after);
        if (row.backed_up)
            CHECK(read_small_file(path + ".bak") == row.before);
    }
}

TEST_CASE_METHOD(HelixTestFixture, "save_user_products_to creates missing parent directories",
                 "[filament_catalog][user_save]") {
    helix::test::ScopedTempDir root("helix_save_nested_dir_test");
    // The parent directory does not exist yet: saving has to make it.
    const std::string nested = root.file("missing/overlay.json");

    std::vector<nlohmann::json> products = {
        {{"id", "nested-test"}, {"type", "PLA"}, {"source", "user"}},
    };
    REQUIRE(FilamentCatalog::save_user_products_to(products, nested));
    CHECK(std::filesystem::exists(nested));
}

TEST_CASE_METHOD(HelixTestFixture, "choose_overlay_write_path falls back to canonical path",
                 "[filament_catalog][user_save]") {
    // Fresh install: neither candidate exists, and the target must still be creatable, not "".
    helix::test::ScopedTempDir root("helix_choose_path");
    const std::vector<std::string> none = {root.file("path_a.json"), root.file("path_b.json")};
    CHECK(FilamentCatalog::choose_overlay_write_path(none) == none[0]);

    // A later candidate that exists is preferred over the fallback.
    std::ofstream(none[1]) << "[]";
    CHECK(FilamentCatalog::choose_overlay_write_path(none) == none[1]);

    // "" is what first_existing() gives with no overlay directory: refused, nothing created.
    CHECK_FALSE(FilamentCatalog::save_user_products_to({}, ""));
}

TEST_CASE_METHOD(HelixTestFixture, "upsert_product and remove_product work by id",
                 "[filament_catalog][user_save]") {
    std::vector<nlohmann::json> products = {
        {{"id", "a"}, {"type", "PLA"}},
        {{"id", "b"}, {"type", "ABS"}},
    };

    // Same id replaces in place; a new or missing id appends.
    CHECK(FilamentCatalog::upsert_product(products, {{"id", "a"}, {"type", "PETG"}}));
    REQUIRE(products.size() == 2);
    CHECK(products[0]["id"] == "a");
    CHECK(products[0]["type"] == "PETG");
    CHECK(products[1]["id"] == "b");
    CHECK_FALSE(FilamentCatalog::upsert_product(products, {{"id", "c"}, {"type", "TPU"}}));
    CHECK_FALSE(FilamentCatalog::upsert_product(products, {{"name", "nameless"}}));
    REQUIRE(products.size() == 4);
    CHECK(products[0]["id"] == "a");
    CHECK(products[2]["id"] == "c");

    CHECK(FilamentCatalog::remove_product(products, "a"));
    CHECK(products[0]["id"] == "b");
    CHECK_FALSE(FilamentCatalog::remove_product(products, "zzz"));
    CHECK(products.size() == 3);
}

TEST_CASE_METHOD(HelixTestFixture, "product edit round-trip preserves orca_type_map",
                 "[filament_catalog][user_save]") {
    helix::test::ScopedTempDir save_dir("helix_user_save_test");
    const std::string save_tmp = save_dir.file("overlay.json");
    // Seed as the modal will find it: existing user products + an orca_type_map.
    {
        std::ofstream out(save_tmp);
        out << R"({"filaments":[{"id":"user-pla","type":"PLA","nozzle":215}],)"
            << R"("orca_type_map":{"CustomPLA":"PLA"}})";
    }

    // Add a new product (the modal's "+ Add custom filament" flow)
    auto products = FilamentCatalog::load_user_products_from(save_tmp);
    CHECK_FALSE(FilamentCatalog::upsert_product(
        products, {{"id", "user-petg"}, {"type", "PETG"}, {"nozzle", 240}, {"source", "user"}}));
    REQUIRE(FilamentCatalog::save_user_products_to(products, save_tmp));

    // Both products present; orca_type_map survived the products-only write.
    auto after_add = FilamentCatalog::load_user_products_from(save_tmp);
    REQUIRE(after_add.size() == 2);
    auto map1 = FilamentCatalog::load_user_orca_type_map_from(save_tmp);
    CHECK(map1.at("CustomPLA") == "PLA");

    // Edit an existing product (override-by-id)
    FilamentCatalog::upsert_product(
        after_add, {{"id", "user-pla"}, {"type", "PLA"}, {"nozzle", 225}, {"source", "user"}});
    REQUIRE(FilamentCatalog::save_user_products_to(after_add, save_tmp));
    auto cat = FilamentCatalog::load_with_overlay(FIX, save_tmp);
    const auto* edited = cat.resolve_id("user-pla");
    REQUIRE(edited != nullptr);
    CHECK(edited->nozzle_recommended == 225); // edit applied

    // Delete / Restore-Defaults (remove the overlay entry)
    auto after_edit = FilamentCatalog::load_user_products_from(save_tmp);
    CHECK(FilamentCatalog::remove_product(after_edit, "user-petg"));
    REQUIRE(FilamentCatalog::save_user_products_to(after_edit, save_tmp));
    auto final_products = FilamentCatalog::load_user_products_from(save_tmp);
    REQUIRE(final_products.size() == 1);
    CHECK(final_products[0]["id"] == "user-pla");
    // orca_type_map still intact after the whole add/edit/delete cycle.
    auto map2 = FilamentCatalog::load_user_orca_type_map_from(save_tmp);
    CHECK(map2.at("CustomPLA") == "PLA");
}

// FilamentProductEditModal form logic (pure, LVGL-free): build_product_json,
// derive_product_id, validate_product_form. Tag [user_save] with the rest of
// the write-path tests.

TEST_CASE_METHOD(HelixTestFixture, "build_product_json writes only the fields the form filled",
                 "[filament_catalog][user_save]") {
    // A blank field is left out so it cannot clobber what the product inherits; an explicit
    // zero is the user's choice. Keys differ from the struct's field names.
    FilamentFormValues bare;
    bare.id = "my-pla";
    bare.type = "PLA";
    FilamentFormValues full = bare;
    full.brand = "Polymaker";
    full.name = "PolyTerra";
    full.nozzle_min = "195";
    full.nozzle_max = "230";
    full.nozzle = "210";
    full.bed = "55";
    full.density = "1.24";
    FilamentFormValues zero = bare;
    zero.bed = "0";

    const nlohmann::json base = {{"id", "my-pla"}, {"type", "PLA"}, {"source", "user"}};
    auto with = [&base](const nlohmann::json& more) {
        nlohmann::json j = base;
        j.update(more);
        return j;
    };
    CHECK(build_product_json(bare) == base);
    CHECK(build_product_json(zero) == with({{"bed", 0}}));
    CHECK(build_product_json(full) == with({{"brand", "Polymaker"},
                                            {"name", "PolyTerra"},
                                            {"nozzle_min", 195},
                                            {"nozzle_max", 230},
                                            {"nozzle", 210},
                                            {"bed", 55},
                                            {"density", 1.24f}}));
}

TEST_CASE_METHOD(HelixTestFixture, "derive_product_id slugs brand+name when id blank",
                 "[filament_catalog][user_save]") {
    FilamentFormValues v;
    v.brand = "Poly Maker";
    v.name = "PolyTerra PLA";
    CHECK(derive_product_id(v) == "poly-maker-polyterra-pla");
    // The built product carries the derived id.
    v.type = "PLA";
    CHECK(build_product_json(v).value("id", "") == "poly-maker-polyterra-pla");

    // An explicit id wins verbatim.
    v.id = "explicit-id";
    CHECK(derive_product_id(v) == "explicit-id");
}

TEST_CASE_METHOD(HelixTestFixture, "validate_product_form accepts what can be saved",
                 "[filament_catalog][user_save]") {
    struct Row {
        const char* id;
        const char* type;
        const char* nozzle_min;
        const char* nozzle_max;
        const char* chamber;
        bool valid;
    };
    // The chamber range is the Material Temperatures range.
    const Row rows[] = {
        {"", "", "", "", "", false},          {"x", "", "", "", "", false},
        {"x", "PLA", "", "", "", true},       {"x", "PLA", "250", "200", "", false},
        {"x", "PLA", "250", "250", "", true}, {"x", "PLA", "250", "", "", true},
        {"r", "ASA", "", "", "0", true},      {"r", "ASA", "", "", "120", true},
        {"r", "ASA", "", "", "121", false},   {"r", "ASA", "", "", "-5", false},
    };
    for (const auto& row : rows) {
        INFO("id=" << row.id << " type=" << row.type << " min=" << row.nozzle_min
                   << " max=" << row.nozzle_max << " chamber=" << row.chamber);
        FilamentFormValues v;
        v.id = row.id;
        v.type = row.type;
        v.nozzle_min = row.nozzle_min;
        v.nozzle_max = row.nozzle_max;
        v.chamber = row.chamber;
        std::string err;
        CHECK(validate_product_form(v, err) == row.valid);
        CHECK(err.empty() == row.valid);
    }
}

TEST_CASE_METHOD(HelixTestFixture, "load_codes_cached shares one snapshot until a save retires it",
                 "[filament_catalog][codes_cache][user_save]") {
    auto held = FilamentCatalog::load_codes_cached("cfs");
    REQUIRE(held != nullptr);
    CHECK(FilamentCatalog::load_codes_cached("cfs").get() == held.get());

    // Caching must not change what the parser sees.
    auto direct = FilamentCatalog::load_codes("cfs");
    REQUIRE(held->all_products().size() == direct.all_products().size());
    for (const auto* p : direct.all_products()) {
        const auto* c = held->resolve_id(p->id);
        REQUIRE(c != nullptr);
        CHECK(c->brand == p->brand);
        CHECK(c->type == p->type);
        CHECK(c->codes == p->codes);
    }

    auto other = FilamentCatalog::load_codes_cached("no_such_scheme");
    REQUIRE(other != nullptr);
    CHECK(other.get() != held.get());
    CHECK(other->all_products().empty());
    CHECK(FilamentCatalog::load_codes_cached("cfs").get() == held.get());

    // A product the user adds must not stay invisible until restart. The CFS parser runs on
    // the WebSocket thread, so the catalog it holds stays readable after the save.
    const size_t count_before = held->all_products().size();
    REQUIRE(count_before > 0);
    const std::string first_id = held->all_products().front()->id;
    const uint64_t gen_before = FilamentCatalog::user_overlay_generation();
    helix::test::ScopedTempDir save_dir("helix_user_save_test");
    const std::vector<nlohmann::json> products = {
        {{"id", "acme-cache-pla"}, {"brand", "Acme"}, {"name", "Cache PLA"}, {"type", "PLA"}}};
    REQUIRE(FilamentCatalog::save_user_products_to(products, save_dir.file("overlay.json")));

    CHECK(FilamentCatalog::user_overlay_generation() > gen_before);
    CHECK(FilamentCatalog::load_codes_cached("cfs").get() != held.get());
    CHECK(held->all_products().size() == count_before);
    CHECK(held->resolve_id(first_id) != nullptr);
}

namespace {
/// A fresh scratch directory per call, removed with its contents on scope exit.
struct ScratchDir {
    std::filesystem::path path;
    ScratchDir() {
        static int counter = 0;
        path =
            std::filesystem::temp_directory_path() /
            ("helix_user_overlay_" + std::to_string(::getpid()) + "_" + std::to_string(counter++));
        std::filesystem::create_directories(path);
    }
    ~ScratchDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

/// Point HELIX_CONFIG_DIR at @p dir for one scope, restoring the previous value.
/// The test sandbox's overlay-dir override is lifted for the same scope, since
/// it outranks HELIX_CONFIG_DIR and the resolution is what these cases test.
struct ConfigDirGuard {
    std::string prev;
    bool had = false;
    std::string sandbox_dir;
    explicit ConfigDirGuard(const std::string& dir) {
        if (const char* old = std::getenv("HELIX_CONFIG_DIR")) {
            prev = old;
            had = true;
        }
        setenv("HELIX_CONFIG_DIR", dir.c_str(), 1);
        sandbox_dir = std::exchange(helix::printer::detail::user_overlay_dir_ref(), "");
    }
    ~ConfigDirGuard() {
        helix::printer::detail::user_overlay_dir_ref() = sandbox_dir;
        if (had)
            setenv("HELIX_CONFIG_DIR", prev.c_str(), 1);
        else
            unsetenv("HELIX_CONFIG_DIR");
    }
};
} // namespace

TEST_CASE_METHOD(HelixTestFixture, "user overlay lives in the user config dir",
                 "[filament_catalog][user_save]") {
    // HELIX_CONFIG_DIR is where every other user-writable file goes. An overlay
    // read from anywhere else is one the installer never moves out of the
    // install dir, and a Moonraker update deletes it.
    ScratchDir dir;
    ConfigDirGuard guard(dir.path.string());
    {
        std::ofstream out(dir.path / "user_filaments.json");
        out << R"([{"id": "cfgdir-probe-pla", "brand": "Probe", "name": "PLA", "type": "PLA"}])";
    }

    auto cat = FilamentCatalog::load_full();
    CHECK(cat.resolve_id("cfgdir-probe-pla") != nullptr);
    CHECK(FilamentCatalog::load_user_products().size() == 1);
}

TEST_CASE_METHOD(HelixTestFixture, "saving through a symlinked overlay keeps the link",
                 "[filament_catalog][user_save]") {
    // The installer replaces the install-dir overlay with a symlink into
    // printer_data. rename(2) onto a symlink replaces the link itself, which
    // would strand the saved products in the directory an update deletes.
    ScratchDir dir;
    const auto real = dir.path / "printer_data_user_filaments.json";
    const auto link = dir.path / "user_filaments.json";
    {
        std::ofstream out(real);
        out << "[]\n";
    }
    std::filesystem::create_symlink(real, link);

    std::vector<nlohmann::json> products = {
        {{"id", "link-probe-pla"}, {"brand", "Probe"}, {"name", "PLA"}, {"type", "PLA"}}};
    REQUIRE(FilamentCatalog::save_user_products_to(products, link.string()));

    CHECK(std::filesystem::is_symlink(link));
    CHECK(read_small_file(real.string()).find("link-probe-pla") != std::string::npos);
}

TEST_CASE_METHOD(HelixTestFixture,
                 "orca ids: a Generic product with a plus is found by its own name",
                 "[filament_catalog][orca][user_save]") {
    // "Generic PLA+" is the bundled product "generic-pla-plus". Given an Orca
    // id of its own it stands ahead of the PLA family's Generic preset, which
    // is what looking it up without the plus would answer instead.
    ScratchDir dir;
    {
        ConfigDirGuard guard(dir.path.string());
        const std::vector<nlohmann::json> overlay = {{{"id", "generic-pla-plus"},
                                                      {"brand", "Generic"},
                                                      {"name", "PLA+"},
                                                      {"type", "PLA+"},
                                                      {"orca_id", "PLUS0001"}}};
        REQUIRE(FilamentCatalog::save_user_products(overlay));
        REQUIRE(FilamentCatalog::orca_id_for("generic-pla-plus") == "PLUS0001");
        const std::string pla = FilamentCatalog::orca_id_for("generic-pla");
        REQUIRE_FALSE(pla.empty());
        REQUIRE(pla != "PLUS0001");

        CHECK(FilamentCatalog::generic_orca_id_for("PLA+", "PLA") == "PLUS0001");
    }
    // The index was built against the scratch overlay, which the guard just
    // took away: a save anywhere retires it.
    REQUIRE(FilamentCatalog::save_user_products_to({}, (dir.path / "retire.json").string()));
}

TEST_CASE_METHOD(HelixTestFixture,
                 "a product's chamber value is saved under `chamber` and resolves",
                 "[filament_catalog][user_save]") {
    FilamentFormValues v;
    v.id = "acme-hot-asa";
    v.type = "ASA";
    v.chamber = "55";
    auto j = build_product_json(v);
    CHECK(j.value("chamber", 0) == 55);

    FilamentFormValues blank;
    blank.id = "acme-plain-asa";
    blank.type = "ASA";
    CHECK_FALSE(build_product_json(blank).contains("chamber"));

    helix::test::ScopedTempDir save_dir("helix_user_chamber_test");
    const std::string save_tmp = save_dir.file("overlay.json");
    const nlohmann::json whole_float = {
        {"id", "float-asa"}, {"type", "ASA"}, {"chamber", 45.0}, {"source", "user"}};
    REQUIRE(FilamentCatalog::save_user_products_to({j, build_product_json(blank), whole_float},
                                                   save_tmp));
    auto cat = FilamentCatalog::load_with_overlay(FIX, save_tmp);

    const auto* hot = cat.resolve_id("acme-hot-asa");
    REQUIRE(hot != nullptr);
    CHECK(hot->chamber_temp_c == 55);
    CHECK(hot->chamber_set);

    // No chamber key: the material type's value stands and is not a product value.
    const auto asa = filament::find_material("ASA");
    REQUIRE(asa.has_value());
    const auto* plain = cat.resolve_id("acme-plain-asa");
    REQUIRE(plain != nullptr);
    CHECK(plain->chamber_temp_c == asa->chamber_temp_c);
    CHECK_FALSE(plain->chamber_set);

    const auto* typed = cat.resolve_id("float-asa");
    REQUIRE(typed != nullptr);
    CHECK(typed->chamber_temp_c == 45);
    CHECK(typed->chamber_set);
}
