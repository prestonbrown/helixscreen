// SPDX-License-Identifier: GPL-3.0-or-later
#include "spool_change.h"

#include "ams_backend.h"
#include "ams_state.h"
#include "color_utils.h"
#include "core/text_io.h"
#include "external_spool_slot.h"
#include "filament_mapper.h"
#include "lvgl.h"
#include "spoolman_slot_saver.h"

#include <algorithm>
#include <cmath>
#include <cstddef>

namespace helix::ui::spool_change {

namespace {
/// A spool going in replaces the lane's contents whole; the others edit what is there.
bool goes_in(SpoolOp op) {
    return op == SpoolOp::Take || op == SpoolOp::Untracked || op == SpoolOp::CreateSpoolman ||
           op == SpoolOp::CreateRegistry;
}
} // namespace

std::optional<SlotInfo> read_place(int slot_index, const std::function<SlotInfo()>& read_target) {
    if (read_target) {
        return read_target();
    }
    if (slot_index == kExternalSpoolSlot) {
        return AmsState::instance().get_external_spool_info().value_or(SlotInfo{});
    }
    const AmsBackend* backend = AmsState::instance().get_backend();
    if (!backend || slot_index < 0) {
        return std::nullopt;
    }
    return backend->get_slot_info(slot_index);
}

bool contents_differ(const SlotInfo& a, const SlotInfo& b) {
    return spool_link_of(a) != spool_link_of(b) || a.material != b.material || a.brand != b.brand ||
           a.color_rgb != b.color_rgb || a.multi_color_hexes != b.multi_color_hexes ||
           a.product_name != b.product_name || a.spool_name != b.spool_name ||
           std::abs(a.remaining_weight_g - b.remaining_weight_g) > 0.1f ||
           std::abs(a.total_weight_g - b.total_weight_g) > 0.1f;
}

bool only_weight_differs(const SlotInfo& a, const SlotInfo& b) {
    SlotInfo weighed = a;
    weighed.remaining_weight_g = b.remaining_weight_g;
    weighed.total_weight_g = b.total_weight_g;
    return !contents_differ(weighed, b);
}

bool adds_same_spool(const SlotInfo& a, const SlotInfo& b) {
    return a.color_mode == b.color_mode && a.translucent == b.translucent &&
           (!contents_differ(a, b) || only_weight_differs(a, b));
}

bool same_description(const SlotInfo& a, const SlotInfo& b) {
    return helix::text_io::equals_ignore_case(a.material, b.material) &&
           helix::text_io::equals_ignore_case(a.brand, b.brand) && a.color_rgb == b.color_rgb;
}

bool same_filament(const SlotInfo& a, const SlotInfo& b) {
    const std::optional<bool> a_holds = slot_status_reports_filament(a.status);
    const std::optional<bool> b_holds = slot_status_reports_filament(b.status);
    // A status that says nothing about filament settles nothing.
    const bool presence_differs = a_holds && b_holds && *a_holds != *b_holds;
    return !presence_differs && same_description(a, b);
}

bool still_holds(const SpoolChange& change, const SlotInfo& now) {
    const LinkedSpool link = spool_link_of(change.seen);
    if (spool_link_of(now) != link) {
        return false;
    }
    if (link.any() || goes_in(change.op)) {
        return true;
    }
    // An edit describes the spool the lane records, whether or not it is loaded right now.
    return change.op == SpoolOp::Edit ? same_description(change.seen, now)
                                      : same_filament(change.seen, now);
}

SlotInfo rebase_edits(const SlotInfo& base, const SlotInfo& edited, SlotInfo onto) {
    const auto take = [&](auto SlotInfo::*field) {
        if (!(base.*field == edited.*field)) {
            onto.*field = edited.*field;
        }
    };
    take(&SlotInfo::color_name);
    take(&SlotInfo::color_rgb);
    take(&SlotInfo::multi_color_hexes);
    take(&SlotInfo::color_mode);
    take(&SlotInfo::translucent);
    take(&SlotInfo::material);
    take(&SlotInfo::brand);
    take(&SlotInfo::catalog_id);
    take(&SlotInfo::product_name);
    take(&SlotInfo::spool_name);
    take(&SlotInfo::nozzle_temp_min);
    take(&SlotInfo::nozzle_temp_max);
    take(&SlotInfo::nozzle_temp_recommended);
    take(&SlotInfo::bed_temp);
    take(&SlotInfo::remaining_weight_g);
    take(&SlotInfo::total_weight_g);
    // A K belongs to the nozzle it was found with and to its source: the three move together.
    if (base.pressure_advance != edited.pressure_advance ||
        base.pressure_advance_nozzle_mm != edited.pressure_advance_nozzle_mm ||
        base.pressure_advance_source != edited.pressure_advance_source) {
        onto.pressure_advance = edited.pressure_advance;
        onto.pressure_advance_nozzle_mm = edited.pressure_advance_nozzle_mm;
        onto.pressure_advance_source = edited.pressure_advance_source;
    }
    return onto;
}

void follow(SpoolChange& change, const SlotInfo& settled) {
    if (!goes_in(change.op)) {
        change.wanted = rebase_edits(change.base, change.wanted, settled);
        if (change.op == SpoolOp::Unlink) {
            change.wanted.clear_spoolman_link();
        }
    }
    change.base = settled;
    change.seen = settled;
}

SlotInfo lane_write(const SpoolChange& change, const SlotInfo& now) {
    if (goes_in(change.op) || !contents_differ(now, change.seen)) {
        return change.wanted;
    }
    SlotInfo out = rebase_edits(change.base, change.wanted, now);
    if (change.op == SpoolOp::Unlink) {
        out.clear_spoolman_link();
    }
    return out;
}

RecordEdit record_edit(const SpoolChange& change) {
    RecordEdit edit{change.base, change.wanted};
    if (!change.contradicting_record) {
        return edit;
    }
    const SpoolInfo& spool = *change.contradicting_record;
    if (!spool.material.empty()) {
        edit.from.material = spool.material;
    }
    if (!spool.vendor.empty()) {
        edit.from.brand = spool.vendor;
    }
    uint32_t rgb = 0;
    if (!spool.color_hex.empty() && helix::parse_hex_color(spool.color_hex.c_str(), rgb)) {
        edit.from.color_rgb = rgb;
    }
    if (change.wanted.material == change.base.material) {
        edit.to.material = edit.from.material;
    }
    if (change.wanted.brand == change.base.brand) {
        edit.to.brand = edit.from.brand;
    }
    if (change.wanted.color_rgb == change.base.color_rgb) {
        edit.to.color_rgb = edit.from.color_rgb;
    }
    edit.from.catalog_id = edit.to.catalog_id;
    edit.from.product_name = edit.to.product_name;
    return edit;
}

bool needs_identity_confirmation(const SlotInfo& from, const SlotInfo& to) {
    // A relink is not an edit of the linked spool, and an unlinked lane has none to clobber.
    if (!has_tracked_spool(to) || spool_link_of(to) != spool_link_of(from) ||
        !helix::SpoolmanSlotSaver::detect_changes(from, to).any()) {
        return false;
    }
    // Material, brand and color each say which filament the spool points at.
    return !helix::FilamentMapper::materials_match(from.material, to.material) ||
           !helix::text_io::equals_ignore_case(from.brand, to.brand) ||
           !helix::FilamentMapper::colors_match(from.color_rgb, to.color_rgb);
}

bool must_ask_identity(const SpoolChange& change, bool spoolman_available) {
    if (change.op != SpoolOp::Edit || change.update_record) {
        return false;
    }
    const RecordEdit edit = record_edit(change);
    if (spool_link_of(change.wanted).local_spool_id > 0) {
#if defined(HELIX_PLATFORM_ESP32) // the K-Touch image has no spool registry
        return false;
#else
        return needs_identity_confirmation(edit.from, edit.to);
#endif
    }
    return change.api && spoolman_available && needs_identity_confirmation(edit.from, edit.to);
}

bool identity_locked(const SpoolChange& change, bool spoolman_available) {
    if (change.op != SpoolOp::Edit || spoolman_available || change.base.spoolman_id <= 0) {
        return false;
    }
    const RecordEdit edit = record_edit(change);
    return edit.to.brand != edit.from.brand || edit.to.material != edit.from.material;
}

int lane_holding_spool(const LinkedSpool& link, int except) {
    return AmsState::instance().lane_holding_spool(link, except);
}

std::string missing_filament_message(const helix::MissingFilamentFields& missing) {
    if (missing.brand) {
        return lv_tr("Spoolman needs a brand for this filament.");
    }
    if (missing.material) {
        return lv_tr("Spoolman needs a material for this filament.");
    }
    return missing.color ? lv_tr("Spoolman needs a color for this filament.") : "";
}

} // namespace helix::ui::spool_change
