// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "spool_form.h"

#include "color_utils.h"
#include "core/text_io.h"
#include "filament_catalog.h"
#include "filament_color_mode.h"
#include "filament_database.h"
#include "filament_variants.h"
#include "lane_translation.h"
#include "linked_spool.h"
#include "spoolman_slot_saver.h"

#include <algorithm>
#include <cctype>
#include <cmath>

#include "hv/json.hpp"

namespace helix::ui {

SpoolEditSelection SpoolForm::selection_from_slot(const SlotInfo& info) {
    SpoolEditSelection out;
    out.family = filament::display_family(info.material);
    out.variant = filament::variant_label(info.material, out.family);
    out.brand = info.brand.empty() ? "Generic" : info.brand;
    out.product_id = info.catalog_id;
    return out;
}

std::string SpoolForm::selected_type(const SpoolEditSelection& sel,
                                     const printer::FilamentCatalog& catalog) {
    if (sel.family.empty()) {
        return {};
    }
    for (const auto& variant : catalog.variants_in_family(sel.family)) {
        if (helix::text_io::equals_ignore_case(variant.label, sel.variant)) {
            return variant.sample_type;
        }
    }
    return filament::compose_family_type(sel.family, sel.variant);
}

std::vector<uint32_t> SpoolForm::split_color_list(const std::string& csv) {
    std::vector<uint32_t> out;
    size_t start = 0;
    while (start <= csv.size()) {
        const size_t comma = csv.find(',', start);
        const std::string item =
            csv.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
        if (const auto rgb = helix::parse_hex_color(item)) {
            out.push_back(*rgb);
        }
        if (comma == std::string::npos) {
            break;
        }
        start = comma + 1;
    }
    return out;
}

std::string SpoolForm::join_color_list(const std::vector<uint32_t>& colors) {
    std::string out;
    for (uint32_t c : colors) {
        out += (out.empty() ? "" : ",") + helix::color_to_hex_string(c);
    }
    return out;
}

uint32_t SpoolForm::pending_color() const {
    return details_color_set ? details_color : working.color_rgb;
}

std::vector<uint32_t> SpoolForm::draft_colors() const {
    const std::string& csv = multi_set           ? multi_colors
                             : details_color_set ? std::string()
                                                 : working.multi_color_hexes;
    std::vector<uint32_t> list = split_color_list(csv);
    if (list.size() >= 2) {
        return list;
    }
    return {pending_color()};
}

std::string SpoolForm::draft_mode() const {
    const std::string mode =
        helix::color_mode::normalize(multi_set ? multi_mode : working.color_mode);
    return mode.empty() ? std::string(helix::color_mode::kGradient) : mode;
}

namespace {
/// @p name with the color word @p was replaced by the name of @p rgb, where it holds it.
std::string recolored_name(const std::string& name, const std::string& was, uint32_t rgb,
                           bool translucent) {
    if (was.empty()) {
        return name;
    }
    // A byte of a multi-byte letter is part of its word.
    const auto in_word = [](char c) {
        const auto u = static_cast<unsigned char>(c);
        return u >= 0x80 || std::isalnum(u) != 0;
    };
    const std::string hay = helix::text_io::to_lower(name);
    const std::string needle = helix::text_io::to_lower(was);
    size_t at = hay.find(needle);
    while (at != std::string::npos &&
           ((at > 0 && in_word(hay[at - 1])) ||
            (at + needle.size() < hay.size() && in_word(hay[at + needle.size()])))) {
        at = hay.find(needle, at + 1);
    }
    if (at == std::string::npos) {
        return name;
    }
    const std::string now =
        translucent ? helix::get_color_name_from_hex(rgb, true) : helix::describe_color(rgb);
    return std::string(name).replace(at, was.size(), now);
}

std::string product_key(const SpoolEditSelection& sel) {
    return sel.family + '\x1f' + sel.variant + '\x1f' + sel.brand + '\x1f' + sel.product_id;
}
} // namespace

void SpoolForm::rest_selection(bool assigning) {
    sel = selection_from_slot(working);
    if (sel.family.empty() && assigning) {
        sel.family = "PLA"; // a spool going in is described from the common case
    }
}

void SpoolForm::reset_color_draft() {
    details_color = working.color_rgb;
    details_color_set = false;
    multi_set = false;
    multi_colors.clear();
    multi_mode.clear();
    translucent_set = false;
    translucent_value = false;
    chosen_filament_id = 0;
    chosen_product_key.clear();
}

void SpoolForm::reseed_details() {
    detail_original = SpoolInfo{};
    detail_original.id = working.spoolman_id;
    detail_original.filament_id = working.spoolman_filament_id;
    detail_original.vendor = working.brand;
    detail_original.material = working.material;
    detail_original.filament_name = working.spool_name;
    detail_original.remaining_weight_g = working.remaining_weight_g;
    detail_original.initial_weight_g = working.total_weight_g;
    detail_working = detail_original;
    details_spool_id = 0;
    size_typed = false;
    empty_typed = false;
    size_from_product = false;
    typed_remaining = -1;
}

void SpoolForm::set_draft_colors(const std::vector<uint32_t>& picked) {
    if (picked.empty()) {
        return;
    }
    // Every color goes through the same mapping as a single pick, so no entry
    // is the no-color marker.
    std::vector<uint32_t> colors = picked;
    for (uint32_t& c : colors) {
        c = helix::ams::picked_color(c);
    }
    const std::string mode = draft_mode();
    chosen_filament_id = 0;
    multi_set = true;
    details_color = colors.front();
    details_color_set = true;
    if (colors.size() >= 2) {
        multi_colors = join_color_list(colors);
        multi_mode = mode;
    } else {
        multi_colors.clear();
        multi_mode.clear();
    }
}

void SpoolForm::pick_color_choice(const spoolman::ColorChoice& choice, bool take_translucent) {
    if (choice.colors.empty()) {
        return;
    }
    multi_mode = choice.colors.size() >= 2 ? choice.mode : std::string();
    multi_set = true;
    set_draft_colors(choice.colors);
    if (take_translucent) {
        translucent_set = true;
        translucent_value = choice.translucent;
    }
    chosen_filament_id = choice.filament_id;
    chosen_product_key = product_key(sel);
}

int SpoolForm::live_chosen_filament_id() const {
    return chosen_filament_id > 0 && chosen_product_key == product_key(sel) ? chosen_filament_id
                                                                            : 0;
}

void SpoolForm::drop_stale_chosen_filament() {
    chosen_filament_id = live_chosen_filament_id();
}

bool SpoolForm::lane_settings_dirty() const {
    return (lane_working.tool >= 0 && lane_working.tool != lane_original.tool) ||
           lane_working.backup != lane_original.backup;
}

bool SpoolForm::details_changed() const {
    nlohmann::json spool_patch;
    nlohmann::json filament_patch;
    SpoolmanSlotSaver::build_spool_patches(detail_original, detail_working, spool_patch,
                                           filament_patch);
    return !spool_patch.empty();
}

SpoolForm::ChangedFields SpoolForm::changed_fields() const {
    ChangedFields changed;
    changed.filament =
        selection_moved || working.material != original.material || working.brand != original.brand;
    changed.color = details_color_set || multi_set ||
                    (translucent_set && translucent_value != working.translucent) ||
                    working.color_rgb != original.color_rgb ||
                    working.translucent != original.translucent;
    changed.remaining = std::abs(working.remaining_weight_g - original.remaining_weight_g) > 0.1f ||
                        std::abs(working.total_weight_g - original.total_weight_g) > 0.1f;
    return changed;
}

bool SpoolForm::is_dirty() const {
    return spool_dirty() || lane_settings_dirty();
}

bool SpoolForm::spool_dirty() const {
    const ChangedFields fields = changed_fields();
    const bool identity_dirty = fields.filament || fields.color ||
                                working.spoolman_id != original.spoolman_id ||
                                working.pressure_advance != original.pressure_advance;
    // The More-section fields ride the same save (build_spool_patches), so an
    // edit there alone must light Save and prompt on Back.
    const bool details_dirty = detail_working.price != detail_original.price ||
                               detail_working.location != detail_original.location ||
                               detail_working.lot_nr != detail_original.lot_nr ||
                               detail_working.spool_weight_g != detail_original.spool_weight_g ||
                               detail_working.comment != detail_original.comment;
    return identity_dirty || fields.remaining || details_dirty;
}

void apply_material_defaults(SlotInfo& working, const std::string& material) {
    working.nozzle_temp_recommended = 0;
    working.catalog_id.clear();
    working.product_name.clear();
    if (auto mat = filament::find_material(material)) {
        working.nozzle_temp_min = mat->nozzle_min;
        working.nozzle_temp_max = mat->nozzle_max;
        working.bed_temp = mat->bed_temp;
    }
}

void SpoolForm::apply_material_defaults(const std::string& material) {
    helix::ui::apply_material_defaults(working, material);
}

void SpoolForm::stage_shown_selection(const printer::FilamentCatalog* catalog) {
    // A spool going in with nothing picked is the one the form shows. A linked one's
    // material is its record's.
    if (working.material.empty() && !has_tracked_spool(working)) {
        selection_moved = true;
    }
    stage_selection(catalog);
}

void SpoolForm::stage_selection(const printer::FilamentCatalog* catalog) {
    if (!selection_moved || !catalog) {
        return;
    }
    const std::string type = selected_type(sel, *catalog);
    working.material = type;
    working.brand = helix::text_io::equals_ignore_case(sel.brand, "Generic")
                        ? std::string("Generic")
                        : sel.brand;
    if (const auto* ef = product(catalog)) {
        const bool custom = custom_product && ef == &*custom_product;
        // A custom entry may state no temperatures: the material's stand in for those.
        if (custom) {
            apply_material_defaults(type);
        }
        const auto take = [custom](int& into, int value) {
            if (!custom || value > 0) {
                into = value;
            }
        };
        take(working.nozzle_temp_min, ef->nozzle_min);
        take(working.nozzle_temp_max, ef->nozzle_max);
        take(working.nozzle_temp_recommended, ef->nozzle_recommended);
        take(working.bed_temp, ef->bed_temp);
        working.catalog_id = custom ? std::string() : ef->id;
        working.product_name = ef->name;
        // A Spoolman name describes the spool the old identity named.
        helix::ams::drop_stale_spool_name(original, working);
        return;
    }
    apply_material_defaults(type);
    helix::ams::drop_stale_spool_name(original, working);
}

const printer::EffectiveFilament*
SpoolForm::product(const printer::FilamentCatalog* catalog) const {
    if (sel.product_id.empty()) {
        return nullptr;
    }
    if (custom_product && custom_product->id == sel.product_id) {
        return &*custom_product;
    }
    return catalog ? catalog->resolve_id(sel.product_id) : nullptr;
}

void SpoolForm::remember_record(const std::string& name, float density, bool any_color,
                                bool own_color, const std::string& color_name) {
    picked_record = PickedRecord{name,      density,   draft_colors(), product_key(sel),
                                 any_color, own_color, color_name};
}

void SpoolForm::stage_pending_color() {
    if (translucent_set) {
        working.translucent = translucent_value;
    }
    if (multi_set) {
        std::vector<uint32_t> list = split_color_list(multi_colors);
        if (list.size() >= 2) {
            for (uint32_t& c : list) {
                c = helix::ams::picked_color(c);
            }
            working.color_rgb = list.front();
            working.color_name.clear();
            working.multi_color_hexes = join_color_list(list);
            working.color_mode = draft_mode();
            return;
        }
    }
    if (!details_color_set)
        return;
    working.color_rgb = details_color;
    // The hex is the color. A stored name would describe the previous one,
    // and every label that wants words computes them from the hex.
    working.color_name.clear();
    working.multi_color_hexes.clear();
    working.color_mode.clear();
}

void SpoolForm::describe_change(SpoolChange& change, SpoolOp op, bool contradicts,
                                bool spoolman_set_up) const {
    change.seen = lane_baseline;
    change.base = original;
    change.wanted = working;
    change.op = op;
    if (picked_record && picked_record->product_key == product_key(sel)) {
        const PickedRecord& record = *picked_record;
        const std::vector<uint32_t> colors = draft_colors();
        if (record.any_color || record.colors == colors) {
            change.record_name = record.name;
            change.record_density = record.density;
        } else if (record.own_color) {
            // The product's name is about its color: the new one goes where the old one is
            // stated apart, else the name stays as it is.
            change.record_name = colors.size() == 1
                                     ? recolored_name(record.name, record.color_name,
                                                      colors.front(), draft_translucent())
                                     : record.name;
            change.record_density = record.density;
        }
    }
    if (contradicts) {
        change.contradicting_record = detail_original;
    }
    const bool edits_record = op == SpoolOp::Edit && working.spoolman_id > 0;
    if ((edits_record || op == SpoolOp::CreateSpoolman) && details_changed()) {
        if (op == SpoolOp::CreateSpoolman ||
            (spoolman_set_up && details_spool_id == working.spoolman_id)) {
            // The More fields are all spool-level, so the shared filament record is never
            // written from here.
            nlohmann::json filament_patch;
            SpoolmanSlotSaver::build_spool_patches(detail_original, detail_working,
                                                   change.details_patch, filament_patch);
            // Spoolman counts what is left down from the size, so a new size states both.
            if (change.details_patch.contains("initial_weight") &&
                working.remaining_weight_g >= 0) {
                change.details_patch["remaining_weight"] = working.remaining_weight_g;
            }
        } else {
            change.details_held_back = true;
        }
    }
    if (details_color_set || multi_set) {
        change.picked_colors = draft_colors();
    }
    change.chosen_filament_id = live_chosen_filament_id();
}

} // namespace helix::ui
