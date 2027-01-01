// SPDX-License-Identifier: GPL-3.0-or-later
#include "filament_catalog.h"

#include "color_utils.h"
#include "core/data_root_resolver.h"
#include "core/file_io.h"
#include "core/text_io.h"
#include "filament_database.h"
#include "filament_variants.h"
#include "helix_fs.h"
#include "json_utils.h"
#include "sort_small.h"
#include "spoolman_types.h"
#include "system/helix_paths.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <memory>
#include <mutex>
#include <set>
#include <string>

#include "hv/json.hpp"

namespace helix::printer {

namespace hfs = helix::fs;
namespace tio = helix::text_io;

namespace detail {
std::string& user_overlay_dir_ref() {
    static std::string dir;
    return dir;
}
} // namespace detail

namespace {

/// The user overlay sits in the user config dir with the app's other writable
/// files, so the installer can link it out to printer_data. Resolved per call:
/// HELIX_CONFIG_DIR is read at the time of use, like every writable_path().
std::vector<std::string> user_paths() {
    const std::string& dir = detail::user_overlay_dir_ref();
    if (!dir.empty())
        return {dir + "/user_filaments.json"};
    return {helix::writable_path("user_filaments.json"), "../config/user_filaments.json"};
}

int get_int(const nlohmann::json& j, const char* key, int def) {
    return helix::json_util::read_field<int>(j, key).value_or(def);
}

/// Resolve one product JSON into an EffectiveFilament, inheriting from its type.
///
/// Every field goes through a reader that does not throw (safe_string, get_int,
/// read_field, find_object): config/user_filaments.json is hand-editable, and
/// nlohmann's .value() throws type_error.302 on a key that is PRESENT with a null
/// value (a missing key is fine). This function is the single resolution
/// point for every catalog load path, so a throw here on one `"brand": null`
/// would unwind out of FilamentCatalog::load_full() and take the whole catalog
/// with it — a per-field default keeps the cost to that field.
EffectiveFilament to_effective(const nlohmann::json& p) {
    EffectiveFilament e;
    e.id = helix::json_util::safe_string(p, "id");
    e.brand = helix::json_util::safe_string(p, "brand");
    e.name = helix::json_util::safe_string(p, "name");
    e.type = helix::json_util::safe_string(p, "type");

    auto base = filament::find_material(e.type); // std::optional<MaterialInfo>
    const int type_min = base ? base->nozzle_min : 0;
    const int type_max = base ? base->nozzle_max : 0;

    e.nozzle_min = get_int(p, "nozzle_min", type_min);
    e.nozzle_max = get_int(p, "nozzle_max", type_max);
    e.nozzle_recommended = get_int(p, "nozzle", base ? base->nozzle_recommended() : 0);
    e.bed_temp = get_int(p, "bed", base ? base->bed_temp : 0);
    const auto chamber = helix::json_util::read_field<int>(p, "chamber");
    e.chamber_temp_c = chamber.value_or(base ? base->chamber_temp_c : 0);
    e.chamber_set = chamber.has_value();
    e.dry_temp_c = base ? base->dry_temp_c : 0;
    e.dry_time_min = base ? base->dry_time_min : 0;
    e.density_g_cm3 = helix::json_util::read_field<float>(p, "density")
                          .value_or(base ? base->density_g_cm3 : 0.0f);
    e.compat_group = base ? base->compat_group : "";

    if (auto* it = helix::json_util::find_object(p, "codes")) {
        for (auto& [scheme, code] : it->items()) {
            if (code.is_string())
                e.codes[scheme] = code.get<std::string>();
        }
    }
    return e;
}

/// Copy a product array, dropping entries that are not JSON objects.
///
/// The one gate every product passes through. A hand-edited overlay can easily
/// contain a stray scalar, and letting one through would produce a product with
/// an empty id — which then collides in by_id_ with every other malformed entry
/// and can shadow a real product. Dropping it costs exactly that entry.
std::vector<nlohmann::json> object_entries(const nlohmann::json& arr, const char* path) {
    std::vector<nlohmann::json> out;
    out.reserve(arr.size());
    for (const auto& item : arr) {
        if (item.is_object()) {
            out.push_back(item);
        } else {
            spdlog::warn("[filament] skipping non-object product entry in {}", path);
        }
    }
    return out;
}

enum class FileRead { Absent, Parsed, Corrupt };

/// The one way a filament JSON file is read. A missing file and one holding
/// nothing but whitespace are both Absent: an empty file is an overlay nobody
/// has written yet (a truncated seed, or `touch`), not a damaged one.
FileRead read_json_file(const std::string& path, nlohmann::json& doc) {
    if (path.empty())
        return FileRead::Absent;
    auto text = tio::read_file(path);
    if (!text)
        return FileRead::Absent;
    if (text->find_first_not_of(" \t\r\n") == std::string::npos)
        return FileRead::Absent;
    doc = nlohmann::json::parse(*text, nullptr, /*allow_exceptions=*/false);
    if (doc.is_discarded()) {
        spdlog::warn("[filament] {} does not parse as JSON", path);
        return FileRead::Corrupt;
    }
    return FileRead::Parsed;
}

std::vector<nlohmann::json> read_products(const std::vector<std::string>& paths) {
    for (const auto& path : paths) {
        nlohmann::json doc;
        if (read_json_file(path, doc) != FileRead::Parsed)
            continue;
        if (const auto* filaments = helix::json_util::find_array(doc, "filaments"))
            return object_entries(*filaments, path.c_str());
        if (doc.is_array()) // user overlay is a bare array
            return object_entries(doc, path.c_str());
    }
    return {};
}

} // namespace

void FilamentCatalog::index() {
    by_id_.clear();
    by_code_.clear();
    for (size_t i = 0; i < products_.size(); ++i) {
        const auto& e = products_[i];
        by_id_[e.id] = i;
        for (const auto& [scheme, code] : e.codes)
            by_code_[scheme][code] = i;
    }
}

FilamentCatalog FilamentCatalog::load_from_file(const std::string& path, bool codes_only,
                                                const std::string& scheme) {
    FilamentCatalog cat;
    for (const auto& jp : read_products({path})) {
        auto e = to_effective(jp);
        if (codes_only && e.codes.find(scheme) == e.codes.end())
            continue;
        cat.products_.push_back(std::move(e));
    }
    cat.index();
    return cat;
}

FilamentCatalog FilamentCatalog::load_with_overlay(const std::string& builtin_path,
                                                   const std::string& overlay_path) {
    // Raw product JSON keyed by id, so overlay can override before resolution.
    std::unordered_map<std::string, nlohmann::json> merged;
    std::vector<std::string> order;
    for (const auto& jp : read_products({builtin_path})) {
        std::string id = helix::json_util::safe_string(jp, "id");
        if (merged.find(id) == merged.end())
            order.push_back(id);
        merged[id] = jp;
    }
    for (const auto& jp : read_products({overlay_path})) {
        std::string id = helix::json_util::safe_string(jp, "id");
        if (merged.find(id) == merged.end()) {
            order.push_back(id);
            merged[id] = jp;
        } else {
            merged[id].merge_patch(jp); // field-level override
        }
    }
    FilamentCatalog cat;
    for (const auto& id : order)
        cat.products_.push_back(to_effective(merged[id]));
    cat.index();
    return cat;
}

namespace {

/// Bumped on every successful user-overlay write. The code-slice cache stores
/// the value it was built at and rebuilds when it no longer matches, so a
/// product the user just added shows up without a restart.
std::atomic<uint64_t> g_user_overlay_generation{0};

std::mutex g_codes_cache_mutex;
/// scheme -> (generation it was built at, snapshot)
std::map<std::string, std::pair<uint64_t, std::shared_ptr<const FilamentCatalog>>> g_codes_cache;

} // namespace

uint64_t FilamentCatalog::user_overlay_generation() {
    return g_user_overlay_generation.load(std::memory_order_acquire);
}

std::shared_ptr<const FilamentCatalog>
FilamentCatalog::load_codes_cached(const std::string& scheme) {
    const uint64_t gen = g_user_overlay_generation.load(std::memory_order_acquire);
    {
        std::lock_guard<std::mutex> lock(g_codes_cache_mutex);
        auto it = g_codes_cache.find(scheme);
        if (it != g_codes_cache.end() && it->second.first == gen) {
            return it->second.second;
        }
    }

    // Built outside the lock: load_codes() parses ~100 KB and we do not want a
    // save on the main thread blocking behind a rebuild on the WebSocket thread.
    // Two threads racing here both build and the later one wins — wasteful once,
    // never wrong, and cheaper than serializing every reader.
    auto built = std::make_shared<const FilamentCatalog>(load_codes(scheme));
    {
        std::lock_guard<std::mutex> lock(g_codes_cache_mutex);
        g_codes_cache[scheme] = {gen, built};
    }
    spdlog::debug("[filament] built '{}' code-slice cache (generation {})", scheme, gen);
    return built;
}

FilamentCatalog FilamentCatalog::load_codes(const std::string& scheme) {
    FilamentCatalog cat;
    for (const auto& jp : read_products(builtin_candidate_paths())) {
        auto e = to_effective(jp);
        if (e.codes.find(scheme) != e.codes.end())
            cat.products_.push_back(std::move(e));
    }
    // User overlay may add coded products too.
    for (const auto& jp : read_products(user_paths())) {
        auto e = to_effective(jp);
        if (e.codes.find(scheme) != e.codes.end())
            cat.products_.push_back(std::move(e));
    }
    cat.index();
    return cat;
}

namespace {

/// First path in the list that exists on disk, or "" if none do.
std::string first_existing(const std::vector<std::string>& paths) {
    for (const auto& path : paths) {
        if (tio::open_file(path, "rb"))
            return path;
    }
    return "";
}

} // namespace

std::vector<std::string> FilamentCatalog::builtin_candidate_paths() {
    return {helix::asset_path("assets/filaments.json"), "../assets/filaments.json",
            "/opt/helixscreen/assets/filaments.json"};
}

FilamentCatalog FilamentCatalog::load_full() {
    return load_with_overlay(first_existing(builtin_candidate_paths()),
                             first_existing(user_paths()));
}

namespace {

/// What a catalog product states about itself, inheriting nothing from its type.
struct ProductFacts {
    std::string type;     ///< The product's material type ("PLA")
    int nozzle = 0;       ///< Recommended print temperature; 0 = the product states none
    float max_flow = 0;   ///< Max volumetric speed, mm³/s; 0 = the product states none
    float flow_ratio = 0; ///< Extrusion multiplier; 0 = the product states none
};

/// What the resident per-product index keeps about each catalog product.
struct ProductIndex {
    std::unordered_map<std::string, std::string> orca_ids;
    std::unordered_map<std::string, ProductFacts> facts;
};

ProductFacts stated_facts(const nlohmann::json& p) {
    ProductFacts t;
    t.type = helix::json_util::safe_string(p, "type");
    t.nozzle = get_int(p, "nozzle", 0);
    t.max_flow = std::max(
        0.0f, helix::json_util::read_field<float>(p, "max_volumetric_speed").value_or(0.0f));
    t.flow_ratio = helix::json_util::read_field<float>(p, "flow_ratio").value_or(0.0f);
    return t;
}

/// The overlay replaces a built-in of the same id whole: it may have changed
/// what the product is, so a field it leaves out is one it does not state,
/// rather than one inherited from the built-in.
ProductIndex product_index_from(const std::string& builtin_path, const std::string& overlay_path) {
    ProductIndex index;
    std::unordered_map<std::string, std::string> by_product;
    for (const auto* path : {&builtin_path, &overlay_path}) {
        for (const auto& jp : read_products({*path})) {
            std::string id = helix::json_util::safe_string(jp, "id");
            if (id.empty())
                continue;
            by_product[id] = helix::json_util::safe_string(jp, "orca_id");
            index.facts[std::move(id)] = stated_facts(jp);
        }
    }

    // An Orca id carried by more than one product names none of them exactly:
    // child Orca profiles inherit their parent's id, so a shared id can belong
    // to another product or another material altogether.
    std::unordered_map<std::string, int> carriers;
    for (const auto& [id, orca] : by_product)
        if (!orca.empty())
            ++carriers[orca];

    // An id no Orca preset can match on the Moonraker path (a Bambu GF code, a
    // display name) is no id at all: lane_data must not carry it (Lane Status Surface §5).
    for (auto& [id, orca] : by_product)
        if (carriers[orca] == 1 && is_usable_orca_filament_id(orca))
            index.orca_ids.emplace(id, std::move(orca));
    return index;
}

std::mutex g_product_index_mutex;
uint64_t g_product_index_generation = 0;
std::shared_ptr<const ProductIndex> g_product_index;

std::shared_ptr<const ProductIndex> product_index() {
    const uint64_t gen = g_user_overlay_generation.load(std::memory_order_acquire);
    {
        std::lock_guard<std::mutex> lock(g_product_index_mutex);
        if (g_product_index && g_product_index_generation == gen)
            return g_product_index;
    }
    // Built outside the lock, as in load_codes_cached(): the parse is the
    // whole bundled catalog, and a racing build is wasted once, never wrong.
    auto index = std::make_shared<const ProductIndex>(product_index_from(
        first_existing(FilamentCatalog::builtin_candidate_paths()), first_existing(user_paths())));
    std::lock_guard<std::mutex> lock(g_product_index_mutex);
    g_product_index = index;
    g_product_index_generation = gen;
    return index;
}

} // namespace

std::unordered_map<std::string, std::string>
FilamentCatalog::orca_id_map_from(const std::string& builtin_path,
                                  const std::string& overlay_path) {
    return product_index_from(builtin_path, overlay_path).orca_ids;
}

std::string FilamentCatalog::orca_id_for(const std::string& catalog_id) {
    if (catalog_id.empty())
        return {};
    const auto index = product_index();
    auto it = index->orca_ids.find(catalog_id);
    return it == index->orca_ids.end() ? std::string{} : it->second;
}

namespace {
/// What product @p catalog_id states, when it is a product of @p material: a
/// pick of another material describes some earlier filament, not the one loaded.
std::optional<ProductFacts> facts_for(const std::string& catalog_id, const std::string& material) {
    if (catalog_id.empty() || material.empty())
        return std::nullopt;
    const auto index = product_index();
    const auto it = index->facts.find(catalog_id);
    if (it == index->facts.end() || !helix::text_io::equals_ignore_case(it->second.type, material))
        return std::nullopt;
    return it->second;
}
} // namespace

int FilamentCatalog::product_nozzle_temp(const std::string& catalog_id,
                                         const std::string& material) {
    const auto f = facts_for(catalog_id, material);
    return f ? f->nozzle : 0;
}

float FilamentCatalog::product_max_flow(const std::string& catalog_id,
                                        const std::string& material) {
    const auto f = facts_for(catalog_id, material);
    return f ? f->max_flow : 0.0f;
}

float FilamentCatalog::product_flow_ratio(const std::string& catalog_id,
                                          const std::string& material) {
    const auto f = facts_for(catalog_id, material);
    return f ? f->flow_ratio : 0.0f;
}

namespace {
/// The id scripts/import_orca_filaments.py#_slug gives a bundled product:
/// "Generic" + "PLA Silk" is "generic-pla-silk", "PLA+" keeps its plus as "pla-plus".
std::string bundled_product_id(std::string_view brand, std::string_view name) {
    std::string out;
    bool pending_sep = false;
    const auto put = [&](unsigned char c) {
        if (std::isalnum(c)) {
            if (pending_sep && !out.empty())
                out.push_back('-');
            pending_sep = false;
            out.push_back(static_cast<char>(std::tolower(c)));
        } else {
            pending_sep = true;
        }
    };
    const auto put_all = [&](std::string_view text) {
        for (unsigned char c : text) {
            if (c == '+') {
                pending_sep = true;
                for (unsigned char p : std::string_view("plus"))
                    put(p);
                pending_sep = true;
            } else {
                put(c);
            }
        }
    };
    put_all(brand);
    pending_sep = true;
    put_all(name);
    return out;
}
} // namespace

std::string FilamentCatalog::generic_orca_id_for(std::string_view material,
                                                 std::string_view match_type) {
    if (match_type.empty())
        return {};
    if (std::string id = orca_id_for(bundled_product_id("Generic", material)); !id.empty())
        return id;
    return orca_id_for(bundled_product_id("Generic", match_type));
}

namespace {
/// @p word as is_derived_color_name() spells it: "GREY" is "Gray".
std::string color_word(std::string_view word) {
    std::string out;
    for (const unsigned char c : word)
        out.push_back(static_cast<char>(out.empty() ? std::toupper(c) : std::tolower(c)));
    return out == "Grey" ? "Gray" : out;
}

/// Whether @p text has a letter bundled_product_id() would drop. Latin-1 signs (the no-break
/// space, the registered sign) and U+2000 to U+2BFF (punctuation, the trademark sign) are none.
bool has_non_ascii_letter(std::string_view text) {
    for (size_t i = 0; i < text.size(); ++i) {
        const auto c = static_cast<unsigned char>(text[i]);
        if (c < 0xC0) // ASCII, or the rest of a sign
            continue;
        const auto next = i + 1 < text.size() ? static_cast<unsigned char>(text[i + 1]) : 0;
        if (c != 0xC2 && !(c == 0xE2 && next < 0xB0))
            return true;
    }
    return false;
}

std::vector<std::string> slug_words(const std::string& slug) {
    std::vector<std::string> out;
    for (size_t at = 0; at < slug.size();) {
        const size_t end = std::min(slug.find('-', at), slug.size());
        out.push_back(slug.substr(at, end - at));
        at = end + 1;
    }
    return out;
}
} // namespace

std::string FilamentCatalog::orca_id_for_name(std::string_view brand, std::string_view name,
                                              const std::string& material,
                                              const std::string& match_type) {
    if (brand.empty() || material.empty() || has_non_ascii_letter(name) ||
        has_non_ascii_letter(material))
        return {};
    if (name.size() > brand.size() && name[brand.size()] == ' ' &&
        tio::equals_ignore_case(name.substr(0, brand.size()), brand))
        name.remove_prefix(brand.size() + 1);

    std::vector<std::string_view> words;
    for (size_t at = 0; (at = name.find_first_not_of(' ', at)) != std::string_view::npos;) {
        const size_t end = std::min(name.find(' ', at), name.size());
        words.push_back(name.substr(at, end - at));
        at = end;
    }
    const auto join = [&](size_t from, size_t to, bool as_color) {
        std::string out;
        for (size_t i = from; i < to; ++i) {
            if (!out.empty())
                out.push_back(' ');
            out += as_color ? color_word(words[i]) : std::string(words[i]);
        }
        return out;
    };
    // What folding @p material to its family drops: "plus" of "PLA+", "silk" of "PLA Silk".
    std::vector<std::string> variant = slug_words(bundled_product_id({}, material));
    for (const std::string& kept : slug_words(bundled_product_id({}, match_type)))
        variant.erase(std::remove(variant.begin(), variant.end(), kept), variant.end());
    const auto product = [&](size_t from, size_t to) -> std::string {
        const std::string words_named = join(from, to, false);
        const std::string id = bundled_product_id(brand, words_named);
        const auto named = slug_words(bundled_product_id({}, words_named));
        const bool names_variant =
            std::all_of(variant.begin(), variant.end(), [&](const std::string& word) {
                return std::find(named.begin(), named.end(), word) != named.end();
            });
        const bool same_material =
            facts_for(id, material) || (names_variant && facts_for(id, match_type));
        return same_material ? orca_id_for(id) : std::string{};
    };

    // The most words first: a product may carry a color word in its own name.
    if (std::string id = product(0, words.size()); !id.empty())
        return id;
    for (size_t cut = 1; cut < words.size(); ++cut) {
        if (helix::is_derived_color_name(join(0, cut, true)))
            if (std::string id = product(cut, words.size()); !id.empty())
                return id;
        const size_t keep = words.size() - cut;
        if (helix::is_derived_color_name(join(keep, words.size(), true)))
            if (std::string id = product(0, keep); !id.empty())
                return id;
    }
    return {};
}

std::map<std::string, std::string> FilamentCatalog::load_user_orca_type_map() {
    return load_user_orca_type_map_from(first_existing(user_paths()));
}

std::map<std::string, std::string>
FilamentCatalog::load_user_orca_type_map_from(const std::string& path) {
    std::map<std::string, std::string> out;
    nlohmann::json doc;
    if (read_json_file(path, doc) != FileRead::Parsed)
        return out;
    // Only the object form carries orca_type_map. A bare array is a
    // product-only overlay (the historical minimum) and contributes nothing
    // here — by design, since users add Orca hints via the UI, which writes
    // the object form.
    if (!doc.is_object())
        return out;
    const auto* it = helix::json_util::find_object(doc, "orca_type_map");
    if (!it)
        return out;
    for (const auto& [k, v] : it->items()) {
        if (v.is_string())
            out[k] = v.get<std::string>();
    }
    return out;
}

std::string FilamentCatalog::choose_overlay_write_path(const std::vector<std::string>& paths) {
    std::string path = first_existing(paths);
    // Fresh install: no overlay exists yet, so first_existing() is empty. Fall
    // back to the primary path so the file can be created — without this the
    // very first save (from the edit modal) has nowhere to write and fails.
    if (path.empty() && !paths.empty())
        path = paths.front();
    return path;
}

bool FilamentCatalog::save_user_products(const std::vector<nlohmann::json>& products) {
    return save_user_products_to(products, choose_overlay_write_path(user_paths()));
}

std::vector<nlohmann::json> FilamentCatalog::load_user_products() {
    return read_products(user_paths());
}

std::vector<nlohmann::json> FilamentCatalog::load_user_products_from(const std::string& path) {
    return read_products({path});
}

std::vector<nlohmann::json> FilamentCatalog::load_user_types() {
    return load_user_types_from(first_existing(user_paths()));
}

std::vector<nlohmann::json> FilamentCatalog::load_user_types_from(const std::string& path) {
    nlohmann::json doc;
    if (read_json_file(path, doc) != FileRead::Parsed)
        return {};
    if (const auto* types = helix::json_util::find_array(doc, "types"))
        return object_entries(*types, path.c_str());
    return {};
}

bool FilamentCatalog::overlay_file_is_corrupt(const std::string& path) {
    nlohmann::json doc;
    return read_json_file(path, doc) == FileRead::Corrupt;
}

std::string FilamentCatalog::builtin_asset_path() {
    return first_existing(builtin_candidate_paths());
}

std::string FilamentCatalog::user_overlay_path() {
    return first_existing(user_paths());
}

bool FilamentCatalog::upsert_product(std::vector<nlohmann::json>& products,
                                     const nlohmann::json& product) {
    // safe_string handles both hazards .value() has here: a non-object receiver
    // (type_error.306) and a key present with a null value (type_error.302).
    // The is_object() checks stay for their non-throwing role — see the note in
    // remove_product below.
    const std::string id = helix::json_util::safe_string(product, "id");
    if (!id.empty()) {
        for (auto& p : products) {
            if (p.is_object() && helix::json_util::safe_string(p, "id") == id) {
                p = product; // replace in place, preserving list order
                return true;
            }
        }
    }
    products.push_back(product);
    return false;
}

bool FilamentCatalog::remove_product(std::vector<nlohmann::json>& products, const std::string& id) {
    const size_t before = products.size();
    products.erase(std::remove_if(products.begin(), products.end(),
                                  [&](const nlohmann::json& p) {
                                      // is_object() stays: it is not redundant
                                      // with safe_string when `id` is empty,
                                      // where dropping it would start matching
                                      // (and erasing) non-object entries.
                                      return p.is_object() &&
                                             helix::json_util::safe_string(p, "id") == id;
                                  }),
                   products.end());
    return products.size() != before;
}

bool FilamentCatalog::save_user_products_to(const std::vector<nlohmann::json>& products,
                                            const std::string& path) {
    return save_user_section_to("filaments", products, path);
}

bool FilamentCatalog::save_user_types(const std::vector<nlohmann::json>& types) {
    return save_user_types_to(types, choose_overlay_write_path(user_paths()));
}

bool FilamentCatalog::save_user_types_to(const std::vector<nlohmann::json>& types,
                                         const std::string& path) {
    return save_user_section_to("types", types, path);
}

bool FilamentCatalog::save_user_section_to(const char* key, nlohmann::json value,
                                           const std::string& path) {
    if (path.empty()) {
        spdlog::warn("[filament] save {}: no overlay path configured", key);
        return false;
    }

    // Read-modify-write: preserve the sections this call does not own. If the file is
    // missing, a bare array (legacy), or unparseable, start fresh with an empty
    // object — a corrupt existing file must not block the user's save.
    nlohmann::json doc = nlohmann::json::object();
    nlohmann::json parsed;
    switch (read_json_file(path, parsed)) {
    case FileRead::Absent:
        break;
    case FileRead::Parsed:
        // The legacy bare-array form carries only products: kept as the
        // `filaments` section, so a types save does not drop them, and a
        // products save overwrites them with the full list it was given.
        // Any other shape starts fresh.
        if (parsed.is_object())
            doc = std::move(parsed);
        else if (parsed.is_array())
            doc["filaments"] = std::move(parsed);
        break;
    case FileRead::Corrupt: {
        // We must not block the save, but the user may have hand-authored
        // sections in there. Preserve the original as a .bak (best-effort) so
        // it stays recoverable, then start fresh with an empty object.
        const std::string bak = path + ".bak";
        const bool backed_up = hfs::copy_file(path, bak, /*overwrite=*/true);
        spdlog::warn("[filament] starting {} fresh; {} the unparseable original to {}", path,
                     backed_up ? "backed up" : "could not back up", bak);
        break;
    }
    }

    // Atomic write: tmp file + rename. POSIX rename is atomic within a single
    // filesystem. The tmp file lives next to the target so the rename never
    // crosses a mount boundary.
    std::string target = helix::paths::write_target(path);

    // Ensure parent dir exists (the on-device runtime config dir is created
    // elsewhere, but tests / fresh installs may hit this path first).
    if (std::string parent{hfs::parent_path(target)}; !parent.empty()) {
        // False only when `parent` is not a directory afterwards.
        if (!hfs::create_directories(parent)) {
            spdlog::warn("[filament] save {}: cannot create parent dir {}: {}", key, parent,
                         std::strerror(errno));
            return false;
        }
    }

    doc[key] = std::move(value);

    if (!tio::write_file_atomic(target, helix::json_util::safe_dump(doc, 2))) {
        spdlog::warn("[filament] save {}: cannot write {}: {}", key, target, std::strerror(errno));
        return false;
    }

    // The overlay contributes to every code-slice snapshot, so a successful
    // write retires them. Bumped only after the rename lands: a failed save must
    // leave readers on the snapshot that still matches what is on disk.
    g_user_overlay_generation.fetch_add(1, std::memory_order_release);
    return true;
}

const EffectiveFilament* FilamentCatalog::resolve_code(const std::string& scheme,
                                                       const std::string& code) const {
    auto s = by_code_.find(scheme);
    if (s == by_code_.end())
        return nullptr;
    auto c = s->second.find(code);
    return c == s->second.end() ? nullptr : &products_[c->second];
}

const EffectiveFilament* FilamentCatalog::resolve_id(const std::string& id) const {
    auto it = by_id_.find(id);
    return it == by_id_.end() ? nullptr : &products_[it->second];
}

std::vector<const EffectiveFilament*>
FilamentCatalog::products_for_type(const std::string& type) const {
    std::vector<const EffectiveFilament*> out;
    for (const auto& e : products_)
        if (e.type == type)
            out.push_back(&e);
    return out;
}

std::vector<const EffectiveFilament*>
FilamentCatalog::products_for_brand(const std::string& brand) const {
    std::vector<const EffectiveFilament*> out;
    for (const auto& e : products_)
        if (e.brand == brand)
            out.push_back(&e);
    return out;
}

std::vector<std::string> FilamentCatalog::all_brands() const {
    std::set<std::string> seen;
    for (const auto& p : products_)
        seen.insert(p.brand);
    return {seen.begin(), seen.end()}; // sorted + deduped
}

std::vector<const EffectiveFilament*> FilamentCatalog::all_products() const {
    std::vector<const EffectiveFilament*> out;
    for (const auto& e : products_)
        out.push_back(&e);
    return out;
}

std::vector<std::string> FilamentCatalog::types_for_brand(const std::string& brand) const {
    std::vector<std::string> out;
    std::set<std::string> seen;
    for (const auto& p : products_) {
        if (p.brand == brand && seen.insert(p.type).second) {
            out.push_back(p.type);
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<std::string> FilamentCatalog::all_types() const {
    std::set<std::string> seen;
    for (const auto& p : products_)
        seen.insert(p.type);
    return {seen.begin(), seen.end()}; // sorted + deduped
}

std::vector<std::string> FilamentCatalog::brands_for_type(const std::string& type) const {
    std::vector<std::string> out;
    std::set<std::string> seen;
    for (const auto& p : products_) {
        if (p.type == type && seen.insert(p.brand).second) {
            out.push_back(p.brand);
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<const EffectiveFilament*> FilamentCatalog::products_for(const std::string& brand,
                                                                    const std::string& type) const {
    std::vector<const EffectiveFilament*> out;
    for (const auto& p : products_) {
        if (p.brand == brand && p.type == type) {
            out.push_back(&p);
        }
    }
    return out;
}

namespace {

/// insert-if-absent over a case-insensitive key, preserving the first spelling.
template <typename T>
bool insert_ci(std::set<std::string>& keys, std::vector<T>& out, const std::string& key, T value) {
    const std::string lower = tio::to_lower(key);
    if (!keys.insert(lower).second) {
        return false;
    }
    out.push_back(std::move(value));
    return true;
}

} // namespace

std::vector<std::string> FilamentCatalog::all_families() const {
    std::set<std::string> keys;
    std::vector<std::string> out;
    for (const auto& p : products_) {
        insert_ci(keys, out, filament::display_family(p.type), filament::display_family(p.type));
    }
    helix::sort_small(out.begin(), out.end(), [](const std::string& a, const std::string& b) {
        return tio::to_lower(a) < tio::to_lower(b);
    });
    return out;
}

std::vector<FilamentCatalog::FamilyVariant>
FilamentCatalog::variants_in_family(const std::string& family) const {
    std::set<std::string> keys;
    std::vector<FamilyVariant> out;
    for (const auto& p : products_) {
        const std::string fam = filament::display_family(p.type);
        if (!tio::equals_ignore_case(fam, family)) {
            continue;
        }
        FamilyVariant fv{filament::variant_label(p.type, fam), p.type};
        // Copy the key BEFORE the move: argument evaluation order is
        // unspecified, and a key bound to fv.label after std::move(fv) emptied
        // it reads back empty, collapsing every variant onto one entry.
        const std::string key = fv.label;
        insert_ci(keys, out, key, std::move(fv));
    }
    helix::sort_small(out.begin(), out.end(), [](const FamilyVariant& a, const FamilyVariant& b) {
        if (a.label == "Basic" || b.label == "Basic") {
            return a.label == "Basic" && b.label != "Basic";
        }
        return tio::to_lower(a.label) < tio::to_lower(b.label);
    });
    if (out.empty()) {
        // A family the catalog does not know still gets one chip: the family
        // itself, unvarianted, so an unknown material round-trips.
        out.push_back({"Basic", family});
    }
    return out;
}

std::vector<std::string>
FilamentCatalog::families_allowing(const std::vector<std::string>& allowed) const {
    const std::optional<std::vector<std::string>> list = allowed;
    std::set<std::string> covered;
    std::vector<std::string> out;
    for (const auto& family : all_families()) {
        bool kept = false;
        for (const auto& variant : variants_in_family(family)) {
            if (type_allowed(list, variant.sample_type)) {
                covered.insert(tio::to_lower(variant.sample_type));
                kept = true;
            }
        }
        if (kept) {
            out.push_back(family);
        }
    }
    std::set<std::string> keys;
    for (const auto& family : out) {
        keys.insert(tio::to_lower(family));
    }
    for (const auto& type : allowed) {
        if (!covered.count(tio::to_lower(type))) {
            insert_ci(keys, out, type, type);
        }
    }
    return out;
}

bool type_allowed(const std::optional<std::vector<std::string>>& allowed, const std::string& type) {
    if (!allowed) {
        return true;
    }
    return std::any_of(allowed->begin(), allowed->end(),
                       [&type](const std::string& a) { return tio::equals_ignore_case(a, type); });
}

std::vector<std::string> FilamentCatalog::brands_in_family(const std::string& family) const {
    std::set<std::string> keys;
    std::vector<std::string> out;
    for (const auto& p : products_) {
        if (tio::equals_ignore_case(filament::display_family(p.type), family)) {
            insert_ci(keys, out, p.brand, p.brand);
        }
    }
    std::sort(out.begin(), out.end(), [](const std::string& a, const std::string& b) {
        return tio::to_lower(a) < tio::to_lower(b);
    });
    return out;
}

void sort_for_display(std::vector<const EffectiveFilament*>& products, const std::string& family) {
    const std::string family_lc = tio::to_lower(family);
    // 0 = named exactly the family, 1 = the family's name extended with no space
    // (a grade like "+" or a fill like "-CF"), 2 = everything else.
    auto tier_of = [&](const EffectiveFilament* p) {
        const std::string name_lc = tio::to_lower(p->name);
        if (name_lc == family_lc)
            return 0;
        if (name_lc.size() > family_lc.size() &&
            name_lc.compare(0, family_lc.size(), family_lc) == 0 &&
            name_lc[family_lc.size()] != ' ')
            return 1;
        return 2;
    };
    // Tier 2 groups base-type products ahead of each variant type's own run.
    auto variant_key = [&](const EffectiveFilament* p) -> std::string {
        std::string type_lc = tio::to_lower(p->type);
        return type_lc == family_lc ? std::string{} : type_lc;
    };
    // Within a run: the product named its own type, then the rest, then
    // "Support...".
    auto rank_of = [](const EffectiveFilament* p) {
        const std::string name_lc = tio::to_lower(p->name);
        if (name_lc == tio::to_lower(p->type))
            return 0;
        if (name_lc.rfind("support", 0) == 0)
            return 2;
        return 1;
    };
    helix::sort_small(products.begin(), products.end(),
                      [&](const EffectiveFilament* a, const EffectiveFilament* b) {
                          const int ta = tier_of(a);
                          const int tb = tier_of(b);
                          if (ta != tb)
                              return ta < tb;
                          if (ta == 0)
                              return false;
                          if (ta == 2) {
                              const std::string ka = variant_key(a);
                              const std::string kb = variant_key(b);
                              if (ka != kb)
                                  return ka < kb;
                              const int ra = rank_of(a);
                              const int rb = rank_of(b);
                              if (ra != rb)
                                  return ra < rb;
                              if (ra != 1)
                                  return false;
                          }
                          return tio::to_lower(a->name) < tio::to_lower(b->name);
                      });
}

} // namespace helix::printer
