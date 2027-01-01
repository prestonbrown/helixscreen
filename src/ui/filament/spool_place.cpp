// SPDX-License-Identifier: GPL-3.0-or-later
#include "spool_place.h"

#include "ui_ams_edit_follow_up.h"
#include "ui_toast_manager.h"

#include "ams_backend.h"
#include "ams_state.h"
#include "app_globals.h"
#include "color_utils.h"
#include "display_numbering.h"
#include "external_spool_slot.h"
#include "filament_accounting_controller.h"
#include "filament_catalog.h"
#include "filament_op_slot_resolver.h"
#include "linked_spool.h"
#include "lvgl.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "spool_assign.h"
#include "spool_save_queue.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

namespace helix::ui {

namespace {

/// Describe @p working, which holds @p original, as @p pick.
void apply_pick(SlotInfo& working, const SlotInfo& original, const SpoolPick& pick,
                const printer::FilamentCatalog* catalog) {
    const SpoolInfo& spool = pick.spool;
    if (spool.id > 0) {
        apply_spool_to_slot(working, spool);
        return;
    }
    // A lane-history spool: describe the lane with it, linked to nothing.
    working.clear_spoolman_link();
    working.material = spool.material;
    working.brand = spool.vendor.empty() ? std::string("Generic") : spool.vendor;
    working.spool_name.clear();
    if (const auto rgb = helix::parse_hex_color(spool.color_hex)) {
        working.color_rgb = *rgb;
        working.color_name.clear();
        working.multi_color_hexes.clear();
        working.color_mode.clear();
    }
    apply_material_defaults(working, spool.material);
    // The catalog product it named brings its own temperatures back.
    if (const auto* ef = (catalog && !pick.catalog_id.empty())
                             ? catalog->resolve_id(pick.catalog_id)
                             : nullptr) {
        working.nozzle_temp_min = ef->nozzle_min;
        working.nozzle_temp_max = ef->nozzle_max;
        working.nozzle_temp_recommended = ef->nozzle_recommended;
        working.bed_temp = ef->bed_temp;
        working.catalog_id = ef->id;
    }
    working.product_name = spool.filament_name;
    // The history names a filament, not a spool: the lane's own spool keeps its weight.
    const spool_assign::SpoolSize size =
        spool_assign::size_for_history_pick(original, spool_assign::SpoolSize{});
    working.total_weight_g = size.total_g;
    working.remaining_weight_g = size.remaining_g;
}

} // namespace

SpoolPlace lane_place(int slot) {
    SpoolPlace place;
    place.slot_index = slot;
    place.label = active_place_label(slot);
    place.commit = [slot](const SlotInfo& info) {
        AmsBackend* backend = AmsState::instance().get_backend();
        if (!backend) {
            return false;
        }
        // The lane as it is before the commit: its unlink arm (clear the server's active
        // spool) needs the old link. What the filament system said of it is the slot's edit
        // result.
        const SlotInfo original = backend->get_slot_info(slot);
        const AmsError err =
            AmsState::instance().commit_slot_edit(slot, original, info, SlotEditOrigin::User);
        if (err.success() || err.partially_applied) {
            offer_edit_follow_up(slot, original, info);
        }
        return true;
    };
    return place;
}

SpoolPlace external_place() {
    SpoolPlace place;
    place.slot_index = kExternalSpoolSlot;
    place.label = active_place_label(kExternalSpoolSlot);
    // Owns the server active-spool sync, the emptiness predicate and the settings persist.
    place.commit = [](const SlotInfo& info) {
        AmsState::instance().commit_external_spool_edit(info);
        return true;
    };
    return place;
}

SlotInfo read_spool_place(const SpoolPlace& place, const std::optional<SlotInfo>& known) {
    SlotInfo info =
        known ? *known
              : spool_change::read_place(place.slot_index, place.read).value_or(SlotInfo{});
    if (place.slot_index < 0) {
        info.slot_index = place.slot_index;
        info.global_index = place.slot_index;
    }
    return info;
}

SpoolChange change_for_place(const SpoolPlace& place, IMoonrakerAPI* api,
                             std::uint64_t backend_generation) {
    SpoolChange change;
    change.slot_index = place.slot_index;
    change.lane_label =
        place.slot_index == kSpoolTargetSlot ? place.label : active_place_label(place.slot_index);
    change.backend_generation = backend_generation;
    change.api = api;
    change.read_target = place.read;
    change.commit = place.commit;
    change.undo_target = place.undo;
    return change;
}

SpoolChange pick_change(SpoolChange where, SpoolForm drafted, const SpoolPick& pick,
                        const printer::FilamentCatalog* catalog) {
    apply_pick(drafted.working, drafted.original, pick, catalog);
    // A pick has no draft of the record's fields, and replaces the link, so neither a
    // contradicting record nor Spoolman's availability bears on it.
    drafted.describe_change(where, pick.spool.id > 0 ? SpoolOp::Take : SpoolOp::Untracked,
                            /*contradicts=*/false, /*spoolman_set_up=*/false);
    where.listed.reset();
    if (drafted.working.spoolman_id > 0) {
        where.listed = pick.spool; // for its label
    }
    return where;
}

bool lane_feeds_print(int lane) {
    // The rule the lane menu and the clear itself apply: a lane a running job draws from keeps
    // its spool until the job lets go.
    const AmsBackend* backend = AmsState::instance().get_backend();
    return lane >= 0 && backend &&
           clear_spool_blocked_by_print(get_printer_state().print_state().get_print_lifecycle(),
                                        backend->slot_is_actively_loaded(lane));
}

int spool_holder(const LinkedSpool& link, int except) {
    if (const int lane = spool_change::lane_holding_spool(link, except); lane >= 0) {
        return lane;
    }
    if (except == kExternalSpoolSlot || !link.any()) {
        return -1;
    }
    const std::optional<SlotInfo> external = AmsState::instance().get_external_spool_info();
    return external && spool_link_of(*external) == spool_link_of(link) ? kExternalSpoolSlot : -1;
}

bool holder_feeds_print(int holder) {
    return holder == kExternalSpoolSlot ? AmsState::instance().external_feeds_print()
                                        : lane_feeds_print(holder);
}

std::string spool_place_refusal(const SpoolPlace& place, const SpoolInfo& spool) {
    const AmsBackend* backend = AmsState::instance().get_backend();
    if (place.slot_index >= 0 &&
        (!backend || place.slot_index >= backend->get_system_info().total_slots)) {
        return lv_tr("that place is no longer there");
    }
    // A history entry names no spool, so it takes none from anywhere.
    if (spool.id <= 0) {
        return {};
    }
    const LinkedSpool link = spool.link();
    if (place.slot_index == kExternalSpoolSlot && link.spoolman_id > 0 &&
        !helix_sets_active_spool_on_edit(backend, /*external_spool=*/true)) {
        return lv_tr("This printer sets the active spool itself");
    }
    // A target no lane holds leaves the spool in its lane.
    if (place.slot_index != kSpoolTargetSlot) {
        const int held_by = spool_holder(link, place.slot_index);
        if (held_by != -1 && holder_feeds_print(held_by)) {
            return fmt::format(fmt::runtime(lv_tr("in {}, feeding the print")),
                               active_place_label(held_by));
        }
    }
    return {};
}

bool assign_spool(const SpoolPlace& place, const SpoolPick& pick, IMoonrakerAPI* api,
                  const printer::FilamentCatalog* catalog) {
    if (SpoolSaveQueue::instance().busy(place.slot_index)) {
        ToastManager::instance().show(ToastSeverity::INFO, lv_tr("Still saving this spool…"), 2500);
        return false;
    }
    if (const std::string refusal = spool_place_refusal(place, pick.spool); !refusal.empty()) {
        ToastManager::instance().show(ToastSeverity::WARNING, refusal.c_str(), 3000);
        return false;
    }
    SpoolForm drafted;
    drafted.original = read_spool_place(place);
    drafted.working = drafted.original;
    drafted.lane_baseline = drafted.original;
    if (pick.spool.id > 0 && spool_link_of(drafted.original) == pick.spool.link()) {
        // Moonraker's active spool can differ from what the external spool holds.
        if (place.slot_index == kExternalSpoolSlot) {
            AmsState::instance().send_external_active_spool(pick.spool.link().spoolman_id);
        }
        return false;
    }
    spdlog::info("[SpoolPlace] Put spool {} ('{}') in slot {}", pick.spool.id,
                 pick.spool.display_name(), place.slot_index);
    SpoolChange change =
        pick_change(change_for_place(place, api, AmsState::instance().backend_generation()),
                    drafted, pick, catalog);
    // A place that holds nothing has no name to toast.
    change.announce = static_cast<bool>(change.commit);
    SpoolSaveQueue::instance().submit(std::move(change));
    return true;
}

} // namespace helix::ui
