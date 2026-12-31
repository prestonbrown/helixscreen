// SPDX-License-Identifier: GPL-3.0-or-later

#include "spoolman_slot_saver.h"

#include "color_utils.h"
#include "core/text_io.h"
#include "filament_color_mode.h"
#include "filament_database.h"
#include "filament_variants.h"
#include "i_moonraker_api.h"
#include "lane_translation.h"
#include "spool_recolor.h"
#include "spoolman_catalog_search.h"
#include "spoolman_manager.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <cstdio>

#include "hv/json.hpp"

namespace helix {

SpoolmanSlotSaver::SpoolmanSlotSaver(IMoonrakerAPI* api, float filament_diameter_mm)
    : api_(api), filament_diameter_mm_(filament_diameter_mm) {}

MissingFilamentFields SpoolmanSlotSaver::missing_filament_fields(const SlotInfo& slot) {
    MissingFilamentFields missing;
    missing.brand = slot.brand.empty();
    missing.material = slot.material.empty();
    // The default grey is a slot with no colour, not a grey filament.
    missing.color = !helix::ams::is_declarable_color(slot.color_rgb);
    return missing;
}

bool SpoolmanSlotSaver::is_filament_complete(const SlotInfo& slot) {
    return !missing_filament_fields(slot).any();
}

NewFilament SpoolmanSlotSaver::new_filament_for(const SlotInfo& original, const SlotInfo& slot,
                                                const std::string& record_name) {
    NewFilament f;
    f.precise_type = std::string(text_io::trim(slot.material));
    f.material = filament::slicer_material(f.precise_type);
    // A translucent filament carries its alpha in every color, as Spoolman
    // keeps RRGGBBAA: other Spoolman clients see it, and it is the filament's
    // record, so it is what a lane linked to the spool reads back.
    f.color_hex = color_to_hex(slot.color_rgb, slot.translucent);
    f.multi_color_hexes = spoolman::normalize_color_list(
        spoolman::color_list_with_alpha(slot.multi_color_hexes, slot.translucent));
    if (!f.multi_color_hexes.empty()) {
        f.multi_color_direction = color_mode::to_spoolman_direction(slot.color_mode);
        if (f.multi_color_direction.empty()) {
            f.multi_color_direction = color_mode::to_spoolman_direction(color_mode::kGradient);
        }
    }

    // A spool name that is only the material names nothing Spoolman's own
    // material field does not, and one from before a brand, material or
    // colour change names the old identity.
    const bool identity_kept = slot.brand == original.brand && slot.material == original.material &&
                               slot.color_rgb == original.color_rgb;
    const std::string spool_name(text_io::trim(slot.spool_name));
    if (identity_kept && !spool_name.empty() &&
        !text_io::equals_ignore_case(spool_name, f.precise_type) &&
        !text_io::equals_ignore_case(spool_name, f.material)) {
        f.name = spool_name;
    } else {
        const std::string product =
            text_io::trim(slot.product_name).empty() ? f.precise_type : slot.product_name;
        std::string color = slot.color_name;
        if (text_io::trim(color).empty()) {
            const uint32_t rgb = slot.color_rgb & 0xFFFFFF;
            color = slot.translucent ? get_color_name_from_hex(rgb, true) : describe_color(rgb);
        }
        f.name = spoolman::new_filament_name(product, color);
    }
    if (f.name.empty()) {
        f.name = f.material;
    }

    if (!record_name.empty()) {
        f.name = record_name;
    }

    f.extruder_temp = slot.nozzle_print_temp();
    f.bed_temp = std::max(slot.bed_temp, 0);
    return f;
}

ChangeSet SpoolmanSlotSaver::detect_changes(const SlotInfo& original, const SlotInfo& edited) {
    ChangeSet changes;

    // Filament-level: brand, material, color_rgb, catalog product identity.
    //
    // The product fields matter on their own: a variant swap within one vendor
    // and material (SUNLU "PLA Marble" -> "PLA+ 2.0") leaves brand, material and
    // color identical, so without them detect_changes() reports no change at all
    // and commit_and_close() treats the edit as a no-op.
    //
    // This does NOT make such a swap prompt "Different filament?" —
    // needs_identity_confirmation() additionally requires
    // is_material_identity_change(), which compares materials and colors only.
    // save_impl() writes no filament for it either: a catalog pick with
    // brand, material and colour unmoved leaves the spool on its record.
    if (original.brand != edited.brand || original.material != edited.material ||
        original.color_rgb != edited.color_rgb || original.translucent != edited.translucent ||
        spoolman::normalize_color_list(original.multi_color_hexes) !=
            spoolman::normalize_color_list(edited.multi_color_hexes) ||
        color_mode::normalize(original.color_mode) != color_mode::normalize(edited.color_mode)) {
        changes.filament_identity = true;
    }
    if (changes.filament_identity || original.catalog_id != edited.catalog_id ||
        original.product_name != edited.product_name) {
        changes.filament_level = true;
    }

    // Spool-level: remaining_weight_g / total_weight_g (float comparison with
    // threshold) or spoolman_id. total_weight_g maps to Spoolman's initial_weight,
    // which must be sent for a linked spool too, not only at spool creation, or an
    // edit persists locally while Spoolman keeps the old value.
    if (std::abs(original.remaining_weight_g - edited.remaining_weight_g) > kWeightThreshold ||
        std::abs(original.total_weight_g - edited.total_weight_g) > kWeightThreshold ||
        original.spoolman_id != edited.spoolman_id) {
        changes.spool_level = true;
    }

    return changes;
}

void SpoolmanSlotSaver::set_new_spool_fields(const nlohmann::json& fields) {
    new_spool_fields_ = std::make_shared<const nlohmann::json>(fields);
}

void SpoolmanSlotSaver::build_spool_patches(const SpoolInfo& original, const SpoolInfo& edited,
                                            nlohmann::json& spool_patch,
                                            nlohmann::json& filament_patch) {
    // Spool-level fields (per-spool in Spoolman API)
    if (std::abs(edited.remaining_weight_g - original.remaining_weight_g) > 0.1) {
        spool_patch["remaining_weight"] = edited.remaining_weight_g;
    }
    if (std::abs(edited.price - original.price) > 0.001) {
        spool_patch["price"] = edited.price;
    }
    if (edited.lot_nr != original.lot_nr) {
        spool_patch["lot_nr"] = edited.lot_nr;
    }
    if (edited.comment != original.comment) {
        spool_patch["comment"] = edited.comment;
    }
    if (edited.location != original.location) {
        spool_patch["location"] = edited.location;
    }
    if (edited.initial_weight_g > 0 &&
        std::abs(edited.initial_weight_g - original.initial_weight_g) > 0.1) {
        spool_patch["initial_weight"] = edited.initial_weight_g;
    }
    // The spool's own tare weight, which Spoolman copies from the filament
    // when the spool is created and reads from the spool from then on.
    if (std::abs(edited.spool_weight_g - original.spool_weight_g) > 0.1) {
        spool_patch["spool_weight"] = edited.spool_weight_g;
    }

    // Filament-level fields (affect all spools of this filament definition).
    // A multi-color filament carries its list and direction and no single
    // color; going back to one color clears both and sends the color.
    const std::string list = spoolman::normalize_color_list(edited.multi_color_hexes);
    const std::string was_list = spoolman::normalize_color_list(original.multi_color_hexes);
    const std::string direction =
        list.empty() ? std::string{}
                     : (color_mode::to_spoolman_direction(edited.multi_color_direction).empty()
                            ? color_mode::to_spoolman_direction(color_mode::kGradient)
                            : color_mode::to_spoolman_direction(edited.multi_color_direction));
    if (!list.empty()) {
        if (list != was_list ||
            direction != color_mode::to_spoolman_direction(original.multi_color_direction)) {
            filament_patch["multi_color_hexes"] = list;
            filament_patch["multi_color_direction"] = direction;
            filament_patch["color_hex"] = nullptr;
        }
    } else if (!was_list.empty()) {
        filament_patch["multi_color_hexes"] = nullptr;
        filament_patch["multi_color_direction"] = nullptr;
        filament_patch["color_hex"] = edited.color_hex;
    } else if (spoolman::normalize_color_hex(edited.color_hex) !=
               spoolman::normalize_color_hex(original.color_hex)) {
        filament_patch["color_hex"] = edited.color_hex;
    }
}

std::string SpoolmanSlotSaver::color_to_hex(uint32_t rgb, bool translucent) {
    return spoolman::color_hex_for(rgb, translucent);
}

void SpoolmanSlotSaver::save(const SlotInfo& original, const SlotInfo& edited,
                             CompletionCallback on_complete) {
    // Back-compat: reproduce the old inference exactly.
    save(original, edited,
         edited.spoolman_id ? LinkIntent::UpdateLinked : LinkIntent::CreateAndRebind,
         std::move(on_complete));
}

void SpoolmanSlotSaver::save(const SlotInfo& original, const SlotInfo& edited, LinkIntent intent,
                             CompletionCallback on_complete) {
    // A user edit is the one thing that makes an otherwise-immutable Spoolman
    // identity stale, so drop the cached record for every id this save could
    // touch: the spool that was linked, the spool that is linked now, and any
    // spool the save created. Invalidating on *completion* rather than on entry
    // matters — a weight poll landing mid-save would otherwise re-cache the old
    // server-side values and, since identity is extracted once per id, keep them
    // forever. Doing it on failure too is harmless: the next poll refills it.
    //
    // This runs on whichever thread the API completes on. invalidate_identity()
    // is mutex-guarded, shutdown-guarded and touches no LVGL, so no marshalling.
    const int original_id = original.spoolman_id;
    const int edited_id = edited.spoolman_id;
    CompletionCallback invalidating = [this, original_id, edited_id,
                                       on_complete =
                                           std::move(on_complete)](const SaveResult& result) {
        SpoolmanManager::invalidate_identity(original_id);
        SpoolmanManager::invalidate_identity(edited_id);
        SpoolmanManager::invalidate_identity(result.new_spool_id);
        if (on_complete) {
            SaveResult out = result;
            out.made_vendor = made_vendor_;
            out.made_filament = made_filament_;
            on_complete(out);
        }
    };
    on_complete = std::move(invalidating);

    // UnlinkLocalOnly never touches Spoolman: the lane stops being tracked and
    // its values stay local. Nothing to write, so report success immediately.
    if (intent == LinkIntent::UnlinkLocalOnly) {
        if (on_complete)
            on_complete(SaveResult{.success = true});
        return;
    }

    // CreateAndRebind means "this is a different physical spool". Force the
    // create path even when the slot still carries a link, and leave the
    // previously linked spool completely alone.
    if (intent == LinkIntent::CreateAndRebind) {
        SlotInfo fresh = edited;
        set_spool_link(fresh, LinkedSpool{});
        fresh.spoolman_filament_id = 0;
        fresh.spoolman_orca_filament_id.clear();
        save_impl(original, fresh, std::move(on_complete));
        return;
    }

    save_impl(original, edited, std::move(on_complete));
}

void SpoolmanSlotSaver::save_impl(const SlotInfo& original, const SlotInfo& edited,
                                  CompletionCallback on_complete) {
    // New-spool-on-save path — user entered manual filament info on an unlinked slot.
    if (!edited.spoolman_id) {
        const MissingFilamentFields missing = missing_filament_fields(edited);
        if (missing.any()) {
            // A new spool is a new filament, and Spoolman identifies one by
            // vendor, material and colour. Nothing is sent, and the caller is
            // told which field it wanted rather than that the save succeeded.
            spdlog::info("[SpoolmanSlotSaver] A new spool needs a brand, a material and a "
                         "colour (brand missing: {}, material missing: {}, colour missing: {})",
                         missing.brand, missing.material, missing.color);
            if (on_complete)
                on_complete(SaveResult{.success = false, .missing = missing});
            return;
        }

        const float weight = edited.remaining_weight_g;
        // Spoolman rejects a spool POST (400) when it can't determine the spool's
        // initial weight: no initial_weight in the request AND filament.weight is null
        // on the newly-created filament. Prefer the slot's total_weight_g if the user
        // specified one; otherwise fall back to the standard 1 kg consumer spool.
        const double initial_weight =
            edited.total_weight_g > 0 ? static_cast<double>(edited.total_weight_g) : 1000.0;

        const NewFilament filament = new_filament_for(original, edited, record_name_);
        resolve_filament(
            edited.brand, filament,
            [this, weight, initial_weight, on_complete](int vendor_id, int filament_id) {
                nlohmann::json payload =
                    new_spool_fields_ ? *new_spool_fields_ : nlohmann::json::object();
                payload["filament_id"] = filament_id;
                payload["initial_weight"] = initial_weight;
                if (weight > 0.0f) {
                    payload["remaining_weight"] = static_cast<double>(weight);
                }
                spdlog::info("[SpoolmanSlotSaver] Creating new spool "
                             "(filament_id={}, initial={:.1f}g, remaining={:.1f}g)",
                             filament_id, initial_weight, weight);
                api_->spoolman().create_spoolman_spool(
                    payload,
                    [vendor_id, filament_id, on_complete](const SpoolInfo& info) {
                        SaveResult out;
                        out.success = true;
                        out.created_new_spool = true;
                        out.new_spool_id = info.id;
                        out.new_filament_id = filament_id;
                        out.new_vendor_id = vendor_id;
                        if (on_complete)
                            on_complete(out);
                    },
                    [filament_id, on_complete](const MoonrakerError& err) {
                        spdlog::error("[SpoolmanSlotSaver] create_spoolman_spool failed: {}",
                                      err.message);
                        if (on_complete)
                            on_complete(
                                SaveResult{.success = false, .new_filament_id = filament_id});
                    });
            },
            [on_complete](const MoonrakerError& err) {
                spdlog::error("[SpoolmanSlotSaver] create vendor failed: {}", err.message);
                if (on_complete)
                    on_complete(SaveResult{.success = false});
            },
            [on_complete](const MoonrakerError& err) {
                spdlog::error("[SpoolmanSlotSaver] create filament failed: {}", err.message);
                if (on_complete)
                    on_complete(SaveResult{.success = false});
            });
        return;
    }

    auto changes = detect_changes(original, edited);

    // No changes detected
    if (!changes.any()) {
        spdlog::debug("[SpoolmanSlotSaver] No changes detected for spool {}", edited.spoolman_id);
        if (on_complete)
            on_complete(SaveResult{.success = true});
        return;
    }

    const int spool_id = edited.spoolman_id;

    // Only spool-level (weight) change
    if (!changes.filament_level && changes.spool_level) {
        spdlog::info("[SpoolmanSlotSaver] Updating weight for spool {} to {:.1f}g", spool_id,
                     edited.remaining_weight_g);
        update_weight(spool_id, edited.remaining_weight_g, on_complete);
        return;
    }

    // Filament-level change (possibly also weight)
    if (changes.filament_level) {
        spdlog::info("[SpoolmanSlotSaver] Filament-level change for spool {} "
                     "(brand={}, material={}, color={:#08x})",
                     spool_id, edited.brand, edited.material, edited.color_rgb);

        const MissingFilamentFields missing = missing_filament_fields(edited);
        if (missing.any() || !changes.filament_identity) {
            if (changes.filament_identity) {
                // The user moved one of the three fields a filament is
                // identified by, and the slot cannot name all three. One Save
                // is one outcome, so the weight waits with the rest rather
                // than landing beside a failure.
                spdlog::info("[SpoolmanSlotSaver] Spool {} needs a brand, a material and a "
                             "colour (brand missing: {}, material missing: {}, colour "
                             "missing: {})",
                             spool_id, missing.brand, missing.material, missing.color);
                if (on_complete)
                    on_complete(SaveResult{.success = false, .missing = missing});
                return;
            }
            // A catalog pick is HelixScreen's own: with brand, material and
            // colour where they were, Spoolman has nothing to file, and the
            // rest of the save stands.
            spdlog::info("[SpoolmanSlotSaver] Catalog pick alone for spool {}; no filament write",
                         spool_id);
            if (changes.spool_level) {
                update_weight(spool_id, edited.remaining_weight_g, on_complete);
                return;
            }
            if (on_complete)
                on_complete(SaveResult{.success = true});
            return;
        }

        NewFilament filament = new_filament_for(original, edited, record_name_);
        filament.replaces_filament_of_spool = spool_id;
        const std::string color_words =
            spoolman::color_words(filament.color_hex, filament.multi_color_hexes);
        const float weight = edited.remaining_weight_g;
        const int original_filament_id = original.spoolman_filament_id;
        const bool weight_changed = changes.spool_level;

        resolve_filament(
            edited.brand, filament,
            [this, spool_id, weight, original_filament_id, weight_changed, color_words,
             on_complete](int vendor_id, int filament_id) {
                // If we resolved to the SAME filament, skip repoint
                // (but still do weight if that also changed).
                if (filament_id == original_filament_id) {
                    spdlog::debug("[SpoolmanSlotSaver] Resolved to same filament_id={}, "
                                  "skipping repoint",
                                  filament_id);
                    if (weight_changed) {
                        update_weight(spool_id, weight,
                                      [vendor_id, filament_id, on_complete](const SaveResult& r) {
                                          SaveResult out = r;
                                          out.new_vendor_id = vendor_id;
                                          out.new_filament_id = filament_id;
                                          if (on_complete)
                                              on_complete(out);
                                      });
                        return;
                    }
                    SaveResult out;
                    out.success = true;
                    out.new_vendor_id = vendor_id;
                    out.new_filament_id = filament_id;
                    if (on_complete)
                        on_complete(out);
                    return;
                }

                // Different filament — repoint the spool at it.
                repoint_spool(
                    spool_id, filament_id, color_words,
                    [this, spool_id, weight, vendor_id, filament_id, weight_changed,
                     on_complete]() {
                        if (weight_changed) {
                            update_weight(
                                spool_id, weight,
                                [vendor_id, filament_id, on_complete](const SaveResult& r) {
                                    SaveResult out = r;
                                    out.repointed_filament = true;
                                    out.new_vendor_id = vendor_id;
                                    out.new_filament_id = filament_id;
                                    if (on_complete)
                                        on_complete(out);
                                });
                            return;
                        }
                        SaveResult out;
                        out.success = true;
                        out.repointed_filament = true;
                        out.new_vendor_id = vendor_id;
                        out.new_filament_id = filament_id;
                        if (on_complete)
                            on_complete(out);
                    },
                    [on_complete](const MoonrakerError& err) {
                        spdlog::error("[SpoolmanSlotSaver] repoint_spool failed: {}", err.message);
                        if (on_complete)
                            on_complete(SaveResult{.success = false});
                    });
            },
            [on_complete](const MoonrakerError& err) {
                spdlog::error("[SpoolmanSlotSaver] find_or_create_vendor failed: {}", err.message);
                if (on_complete)
                    on_complete(SaveResult{.success = false});
            },
            [on_complete](const MoonrakerError& err) {
                spdlog::error("[SpoolmanSlotSaver] find_or_create_filament failed: {}",
                              err.message);
                if (on_complete)
                    on_complete(SaveResult{.success = false});
            });
        return;
    }
}

void SpoolmanSlotSaver::update_weight(int spool_id, float weight_g,
                                      CompletionCallback on_complete) {
    api_->spoolman().update_spoolman_spool_weight(
        spool_id, static_cast<double>(weight_g),
        [on_complete]() {
            spdlog::debug("[SpoolmanSlotSaver] Weight update succeeded");
            if (on_complete)
                on_complete(SaveResult{.success = true});
        },
        [on_complete](const MoonrakerError& err) {
            spdlog::error("[SpoolmanSlotSaver] Weight update failed: {}", err.message);
            if (on_complete)
                on_complete(SaveResult{.success = false});
        });
}

void SpoolmanSlotSaver::find_or_create_vendor(const std::string& vendor_name,
                                              VendorCallback on_found, ErrorCallback on_error) {
    const std::string needle = helix::text_io::to_lower(vendor_name);
    api_->spoolman().get_spoolman_vendors(
        [this, vendor_name, needle, on_found, on_error](const std::vector<VendorInfo>& vendors) {
            for (const auto& v : vendors) {
                if (helix::text_io::to_lower(v.name) == needle) {
                    spdlog::debug("[SpoolmanSlotSaver] Reusing vendor '{}' -> id={}", v.name, v.id);
                    if (on_found)
                        on_found(v.id);
                    return;
                }
            }
            nlohmann::json payload;
            payload["name"] = vendor_name;
            spdlog::info("[SpoolmanSlotSaver] Creating vendor '{}'", vendor_name);
            api_->spoolman().create_spoolman_vendor(
                payload,
                [this, on_found](const VendorInfo& info) {
                    made_vendor_ = true;
                    if (on_found)
                        on_found(info.id);
                },
                on_error);
        },
        on_error);
}

const SpoolInfo* SpoolmanSlotSaver::find_unheld_spool(const std::vector<SpoolInfo>& spools,
                                                      const std::set<int>& held_ids,
                                                      const std::string& brand,
                                                      const NewFilament& filament,
                                                      int chosen_filament_id) {
    const std::string wanted_name = spoolman::normalized_name(filament.name);
    const std::string wanted_color = spoolman::normalize_color_hex(filament.color_hex);
    const std::string wanted_list = spoolman::normalize_color_list(filament.multi_color_hexes);
    const auto same_record = [&](const SpoolInfo& spool) {
        if (chosen_filament_id > 0) {
            return spool.filament_id == chosen_filament_id;
        }
        if (!text_io::equals_ignore_case(spool.vendor, brand) ||
            !text_io::equals_ignore_case(filament::slicer_material(spool.material),
                                         filament.material) ||
            spoolman::normalized_name(spool.filament_name) != wanted_name) {
            return false;
        }
        const std::string list = spoolman::normalize_color_list(spool.multi_color_hexes);
        return wanted_list.empty()
                   ? list.empty() && !wanted_color.empty() &&
                         spoolman::normalize_color_hex(spool.color_hex) == wanted_color
                   : list == wanted_list;
    };
    const SpoolInfo* best = nullptr;
    // A spool of unknown weight sorts after every known one.
    const auto left = [](const SpoolInfo& spool) {
        return spool.remaining_known() ? spool.remaining_weight_g : 1e18;
    };
    for (const SpoolInfo& spool : spools) {
        if (spool.id <= 0 || spool.local_registry || spool.archived ||
            (spool.remaining_known() && spool.remaining_weight_g <= 0) ||
            held_ids.count(spool.id) > 0 || !same_record(spool)) {
            continue;
        }
        if (!best || left(spool) < left(*best) ||
            (left(spool) == left(*best) && spool.id < best->id)) {
            best = &spool;
        }
    }
    return best;
}

void SpoolmanSlotSaver::resolve_filament(const std::string& brand, const NewFilament& filament,
                                         ResolvedCallback on_found, ErrorCallback on_vendor_error,
                                         ErrorCallback on_filament_error) {
    if (chosen_filament_id_ > 0) {
        spdlog::debug("[SpoolmanSlotSaver] Filing under the chosen filament id={}",
                      chosen_filament_id_);
        if (on_found)
            on_found(0, chosen_filament_id_);
        return;
    }
    find_or_create_vendor(
        brand,
        [this, filament, on_found, on_filament_error](int vendor_id) {
            find_or_create_filament(
                vendor_id, filament,
                [vendor_id, on_found](int filament_id) {
                    if (on_found)
                        on_found(vendor_id, filament_id);
                },
                on_filament_error);
        },
        on_vendor_error);
}

void SpoolmanSlotSaver::find_or_create_filament(int vendor_id, const NewFilament& filament,
                                                FilamentCallback on_found, ErrorCallback on_error) {
    const std::string needle_color = spoolman::normalize_color_hex(filament.color_hex);
    if (needle_color.empty()) {
        spdlog::warn("[SpoolmanSlotSaver] Invalid color hex '{}', aborting find_or_create_filament",
                     filament.color_hex);
        if (on_error) {
            MoonrakerError err;
            err.type = MoonrakerErrorType::VALIDATION_ERROR;
            err.message = "Invalid color hex: " + filament.color_hex;
            on_error(err);
        }
        return;
    }
    NewFilament wanted = filament;
    wanted.color_hex = needle_color;
    api_->spoolman().get_spoolman_filaments(
        vendor_id,
        [this, vendor_id, wanted, on_found, on_error](const std::vector<FilamentInfo>& filaments) {
            // Only the exact record this save would file is reused; any other color is
            // a record of its own.
            if (const FilamentInfo* f = spoolman::find_matching_filament(
                    filaments, wanted.material, wanted.name, wanted.color_hex,
                    wanted.multi_color_hexes, wanted.multi_color_direction)) {
                spdlog::debug("[SpoolmanSlotSaver] Reusing filament id={} "
                              "(vendor={}, material={}, color={})",
                              f->id, vendor_id, wanted.material, wanted.color_hex);
                if (on_found)
                    on_found(f->id);
                return;
            }
            create_filament(vendor_id, wanted, on_found, on_error);
        },
        on_error);
}

void SpoolmanSlotSaver::create_filament(int vendor_id, const NewFilament& filament,
                                        FilamentCallback on_found, ErrorCallback on_error) {
    if (filament.replaces_filament_of_spool <= 0) {
        post_filament(vendor_id, filament, nullptr, on_found, on_error);
        return;
    }
    // A spool Spoolman cannot read back still gets its new record, only
    // without what the old one carried.
    api_->spoolman().get_spoolman_spool(
        filament.replaces_filament_of_spool,
        [this, vendor_id, filament, on_found, on_error](const std::optional<SpoolInfo>& spool) {
            post_filament(vendor_id, filament, spool ? &*spool : nullptr, on_found, on_error);
        },
        [this, vendor_id, filament, on_found, on_error](const MoonrakerError& err) {
            spdlog::warn("[SpoolmanSlotSaver] Spool {} unreadable ({}); its new filament "
                         "starts without weight or price",
                         filament.replaces_filament_of_spool, err.message);
            post_filament(vendor_id, filament, nullptr, on_found, on_error);
        });
}

void SpoolmanSlotSaver::post_filament(int vendor_id, const NewFilament& filament,
                                      const SpoolInfo* replaced, FilamentCallback on_found,
                                      ErrorCallback on_error) {
    nlohmann::json payload;
    if (replaced) {
        if (replaced->filament_weight_g > 0) {
            payload["weight"] = replaced->filament_weight_g;
        }
        if (replaced->filament_spool_weight_g > 0) {
            payload["spool_weight"] = replaced->filament_spool_weight_g;
        }
        if (replaced->filament_price > 0) {
            payload["price"] = replaced->filament_price;
        }
    }
    payload["vendor_id"] = vendor_id;
    payload["material"] = filament.material;
    if (filament.multi_color_hexes.empty()) {
        payload["color_hex"] = filament.color_hex;
    } else {
        payload["multi_color_hexes"] = filament.multi_color_hexes;
        payload["multi_color_direction"] = filament.multi_color_direction;
    }
    payload["name"] = filament.name;
    if (filament.extruder_temp > 0) {
        payload["settings_extruder_temp"] = filament.extruder_temp;
    }
    if (filament.bed_temp > 0) {
        payload["settings_bed_temp"] = filament.bed_temp;
    }
    // density and diameter are REQUIRED by Spoolman (no defaults in their API).
    // The precise type's density, else the recorded material's, else PLA's
    // 1.24 g/cm³. Diameter is the printer's, which the owner passes in.
    auto mat_info = filament::find_material(filament.precise_type);
    if (!mat_info || mat_info->density_g_cm3 <= 0.0f) {
        mat_info = filament::find_material(filament.material);
    }
    payload["density"] = record_density_ > 0                            ? record_density_
                         : (mat_info && mat_info->density_g_cm3 > 0.0f) ? mat_info->density_g_cm3
                                                                        : 1.24;
    payload["diameter"] = filament_diameter_mm_;
    spdlog::info("[SpoolmanSlotSaver] Creating filament '{}' "
                 "(vendor={}, material={}, color={}, extruder={}, bed={})",
                 filament.name, vendor_id, filament.material, filament.color_hex,
                 filament.extruder_temp, filament.bed_temp);
    api_->spoolman().create_spoolman_filament(
        payload,
        [this, on_found](const FilamentInfo& info) {
            made_filament_ = true;
            if (on_found)
                on_found(info.id);
        },
        on_error);
}

void SpoolmanSlotSaver::repoint_spool(int spool_id, int new_filament_id,
                                      const std::string& color_words, VoidCallback on_success,
                                      ErrorCallback on_error) {
    nlohmann::json patch;
    patch["filament_id"] = new_filament_id;
    spdlog::info("[SpoolmanSlotSaver] Repointing spool {} -> filament {}", spool_id,
                 new_filament_id);
    spoolman::patch_recolored_spool(api_->spoolman(), spool_id, patch, color_words, on_success,
                                    on_error);
}

} // namespace helix
