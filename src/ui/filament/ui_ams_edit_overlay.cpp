// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_edit_overlay.h"

#include "ui_ams_context_menu.h"
#include "ui_ams_detail.h"
#include "ui_ams_device_operations_overlay.h"
#include "ui_ams_edit_filament_panel.h"
#include "ui_ams_edit_follow_up.h"
#include "ui_ams_lane_settings.h"
#include "ui_button.h"
#include "ui_callback_helpers.h"
#include "ui_color_picker_page.h"
#include "ui_component_keypad.h"
#include "ui_error_reporting.h"
#include "ui_filament_catalog_picker.h"
#include "ui_nav.h"
#include "ui_nav_manager.h"
#include "ui_row_text.h"
#include "ui_swatch.h"
#include "ui_utils.h"

#include "ams_backend.h"
#include "ams_lane_nouns.h"
#include "ams_slot_material_codes.h"
#include "ams_state.h"
#include "ams_tag_reading.h"
#include "app_globals.h"
#include "color_picker_model.h"
#include "color_recents.h"
#include "color_utils.h"
#include "core/observer_factory.h"
#include "core/run_after.h"
#include "core/static_panel_registry.h"
#include "core/text_io.h"
#include "core/update_queue.h"
#include "display_numbering.h"
#include "external_spool_slot.h"
#include "filament_color_mode.h"
#include "filament_database.h"
#include "filament_display_name.h"
#include "filament_favorites.h"
#include "filament_op_slot_resolver.h"
#include "filament_variants.h"
#include "format_utils.h"
#include "helix/xml/indexed_subject_pool.h"
#include "label_printer_settings.h"
#include "lane_spool_history.h"
#include "lane_translation.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "spool_assign.h"
#include "spool_registry.h"
#include "spool_remaining_format.h"
#include "spool_source_registry.h"
#include "spool_tag_controller.h"
#include "spoolman_manager.h"
#include "system/usage_actions.h"
#include "ui/ui_widget_helpers.h"
#if HELIX_HAS_LABEL_PRINTER
#include "ipp_print_modal.h"
#include "label_printer_utils.h"
#endif
#include "ui_breakpoint.h"
#include "ui_overlay_qr_scanner.h"
#include "ui_spool_canvas.h"
#include "ui_temperature_utils.h"
#include "ui_toast_manager.h"

#include "core/subject.h"
#include "core/temperature_units.h"
#include "display_format.h"
#include "i_moonraker_api.h"
#include "printer_state.h"
#include "spoolman_catalog_search.h"
#include "spoolman_slot_saver.h"
#include "spoolman_types.h"
#include "theme_manager.h"
#include "tool_state.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <ctime>
#include <deque>
#include <map>
#include <set>

namespace helix::ui {

namespace {
/// The color row's recent chips, ams_edit_recent_<i>.
helix::xml::IndexedSubjectPool s_recent_colors{"ams_edit_recent",
                                               helix::xml::IndexedSubjectPool::Type::Color};
/// The color dots, ams_edit_seg_<i>.
helix::xml::IndexedSubjectPool s_seg_colors{"ams_edit_seg",
                                            helix::xml::IndexedSubjectPool::Type::Color};
/// The spool tiles a new spool starts from (spool_assign::spool_tiles()):
/// ams_edit_tile_color_<i>, ams_edit_tile_label_<i>, and ams_edit_tile_fav_<i>
/// (1 for a favorite, which shows a star in place of a color).
helix::xml::IndexedSubjectPool s_tile_colors{"ams_edit_tile_color",
                                             helix::xml::IndexedSubjectPool::Type::Color};
helix::xml::IndexedSubjectPool s_tile_labels{"ams_edit_tile_label",
                                             helix::xml::IndexedSubjectPool::Type::String};
helix::xml::IndexedSubjectPool s_tile_favorites{"ams_edit_tile_fav",
                                                helix::xml::IndexedSubjectPool::Type::Int};
/// The lane strip's chips: ams_edit_lane_color_<i> and ams_edit_lane_label_<i>.
helix::xml::IndexedSubjectPool s_lane_colors{"ams_edit_lane_color",
                                             helix::xml::IndexedSubjectPool::Type::Color};
helix::xml::IndexedSubjectPool s_lane_labels{"ams_edit_lane_label",
                                             helix::xml::IndexedSubjectPool::Type::String};
helix::xml::IndexedSubjectPool s_lane_filled{"ams_edit_lane_filled",
                                             helix::xml::IndexedSubjectPool::Type::Int};
/// The Filament panel's two columns: ams_edit_brand_label_<i> and ams_edit_product_label_<i>.
helix::xml::IndexedSubjectPool s_brand_labels{"ams_edit_brand_label",
                                              helix::xml::IndexedSubjectPool::Type::String};
helix::xml::IndexedSubjectPool s_product_labels{"ams_edit_product_label",
                                                helix::xml::IndexedSubjectPool::Type::String};
helix::xml::IndexedSubjectPool s_product_details{"ams_edit_product_detail",
                                                 helix::xml::IndexedSubjectPool::Type::String};
/// The most recent chips the color row shows.
// The color row's swatches: ams_edit_overlay.xml's ams_edit_swatch_cap, which
// its <repeat> builds; this stands in only if the XML has not registered it.
constexpr size_t kFallbackSwatchCap = 16;

size_t swatch_cap() {
    const char* cap = lv_xml_get_const_silent(lv_xml_component_get_scope("ams_edit_overlay"),
                                              "ams_edit_swatch_cap");
    const int n = cap ? std::atoi(cap) : 0;
    return n > 0 ? static_cast<size_t>(n) : kFallbackSwatchCap;
}
} // namespace

namespace {

/// The editor's name for the slot it edits: "External Filament", or the lane
/// in the active backend's noun and tool style ("Gate 3", "T2").
/// Whether two reads of one lane hold different spool contents: another spool, or filament
/// used since (weights within a tenth of a gram are one reading).
bool lane_contents_differ(const SlotInfo& a, const SlotInfo& b) {
    return a.spoolman_id != b.spoolman_id || a.material != b.material || a.brand != b.brand ||
           a.color_rgb != b.color_rgb || a.multi_color_hexes != b.multi_color_hexes ||
           a.product_name != b.product_name || a.spool_name != b.spool_name ||
           std::abs(a.remaining_weight_g - b.remaining_weight_g) > 0.1f ||
           std::abs(a.total_weight_g - b.total_weight_g) > 0.1f;
}

std::string editor_lane_label(int slot_index) {
    if (slot_index == -2) {
        return lv_tr("External Filament");
    }
    if (slot_index == AmsEditOverlay::kSpoolTargetSlot) {
        return get_ams_edit_overlay().target_label();
    }
    const AmsBackend* backend = AmsState::instance().get_backend();
    return helix::ui::active_tool_lane_label(backend ? helix::lane_noun_for(*backend, slot_index)
                                                     : helix::ui::active_lane_noun(),
                                             slot_index);
}

/// What @p slot holds now, read where its saves go: the external spool's store, the
/// target's own read, or the backend's lane. @p fallback when there is nothing to read.
SlotInfo read_back_slot(int slot, const AmsEditOverlay::SpoolTarget& target,
                        const SlotInfo& fallback) {
    if (slot == kExternalSpoolSlot) {
        return AmsState::instance().get_external_spool_info().value_or(fallback);
    }
    if (slot == AmsEditOverlay::kSpoolTargetSlot) {
        return target.read ? target.read() : fallback;
    }
    if (const AmsBackend* backend = AmsState::instance().get_backend()) {
        return backend->get_slot_info(slot);
    }
    return fallback;
}

/// The Clear Lane confirmation. Its buttons are XML callbacks
/// (ams_edit_clear_confirm_cb / ams_edit_clear_cancel_cb).
class ClearLaneModal : public Modal {
  public:
    const char* get_name() const override {
        return "Clear Lane";
    }
    const char* component_name() const override {
        return "ams_clear_lane_modal";
    }
};

/// A spool's size as people say it: "1 kg", "2.5 kg", "750 g".
std::string format_spool_size(float grams) {
    if (grams >= 1000.0f) {
        const float kg = grams / 1000.0f;
        return std::fabs(kg - std::round(kg)) < 0.05f ? fmt::format("{:.0f} kg", kg)
                                                      : fmt::format("{:.1f} kg", kg);
    }
    return fmt::format("{:.0f} g", grams);
}

/// "Polymaker PolyTerra", or "Generic PETG": the brand and the product, with the
/// material after them unless they already name it (or @p with_material is off); the
/// material alone when there is no brand.
std::string product_line_of(const SlotInfo& info, bool with_material = true) {
    const std::string& product = !info.spool_name.empty() ? info.spool_name : info.product_name;
    std::string line = info.brand;
    if (!product.empty()) {
        line += (line.empty() ? "" : " ") + product;
    }
    if (with_material && !info.material.empty() &&
        !spool_assign::product_names_material(line, info.material)) {
        line += (line.empty() ? "" : " ") + info.material;
    }
    return line;
}

/// Whether a lane holds filament to show: a swatch is hollow where it does not.
bool lane_has_filament(const SlotInfo& lane) {
    return lane.status != SlotStatus::EMPTY && (!lane.material.empty() || lane.color_rgb != 0);
}

/// The Material list's payload for @p family's @p variant: both, so one pick
/// sets both.
constexpr char kMaterialPayloadSep = '\x1f';
std::string material_payload(const std::string& family, const std::string& variant) {
    return family + kMaterialPayloadSep + variant;
}
std::pair<std::string, std::string> split_material_payload(const std::string& payload) {
    const size_t sep = payload.find(kMaterialPayloadSep);
    return sep == std::string::npos ? std::pair<std::string, std::string>{payload, "Basic"}
                                    : std::pair<std::string, std::string>{payload.substr(0, sep),
                                                                          payload.substr(sep + 1)};
}

/// A card's second line under @p product: "PLA · Charcoal Black", the material
/// left off when the product line already says it.
std::string material_color_line(const std::string& product, const std::string& material,
                                const std::string& color) {
    std::string line =
        spool_assign::product_names_material(product, material) ? std::string() : material;
    if (!color.empty()) {
        line += (line.empty() ? "" : " · ") + color;
    }
    return line;
}

/// Move every element of @p recents that appears in @p base (case-insensitive)
/// to the front, keeping both lists' own orders otherwise.
std::vector<std::string> hoist_recents(const std::vector<std::string>& base,
                                       const std::vector<std::string>& recents) {
    std::vector<std::string> out;
    out.reserve(base.size());
    std::set<std::string> taken;
    for (const auto& recent : recents) {
        for (const auto& item : base) {
            if (helix::text_io::equals_ignore_case(item, recent) &&
                taken.insert(helix::text_io::to_lower(item)).second) {
                out.push_back(item);
            }
        }
    }
    for (const auto& item : base) {
        if (taken.insert(helix::text_io::to_lower(item)).second) {
            out.push_back(item);
        }
    }
    return out;
}

} // namespace

// Construction / Destruction

AmsEditOverlay::AmsEditOverlay()
    : picker_search_debounce_(
          [this](const std::string& query) { handle_picker_search(query.c_str()); }) {}

AmsEditOverlay::~AmsEditOverlay() {
    // Deinitialize subjects first to disconnect observers [L041]
    deinit_subjects();
}

lv_obj_t* AmsEditOverlay::find_widget(const char* name) const {
    return overlay_root_ ? lv_obj_find_by_name(overlay_root_, name) : nullptr;
}

// Pure selection decisions

AmsEditOverlay::SpoolEditSelection AmsEditOverlay::selection_from_slot(const SlotInfo& info) {
    SpoolEditSelection sel;
    sel.family = filament::display_family(info.material);
    if (sel.family.empty()) {
        sel.family = "PLA"; // a slot with no material at all opens on the common case
    }
    sel.variant = filament::variant_label(info.material, sel.family);
    sel.brand = info.brand.empty() ? "Generic" : info.brand;
    sel.product_id = info.catalog_id;
    return sel;
}

AmsEditOverlay::SpoolEditSelection
AmsEditOverlay::apply_family_change(const SpoolEditSelection& sel, const std::string& new_family,
                                    const printer::FilamentCatalog& catalog) {
    SpoolEditSelection out;
    out.family = new_family;
    out.variant = "Basic";
    // Keep the brand when it makes the new material, else Generic.
    const auto makers = catalog.brands_in_family(new_family);
    bool maker = helix::text_io::equals_ignore_case(sel.brand, "Generic");
    for (const auto& brand : makers) {
        if (helix::text_io::equals_ignore_case(brand, sel.brand)) {
            maker = true;
            break;
        }
    }
    out.brand = maker ? sel.brand : "Generic";
    // Any previously chosen product described the old material.
    out.product_id = "";
    return out;
}

std::string AmsEditOverlay::selected_type(const SpoolEditSelection& sel,
                                          const printer::FilamentCatalog& catalog) {
    for (const auto& variant : catalog.variants_in_family(sel.family)) {
        if (helix::text_io::equals_ignore_case(variant.label, sel.variant)) {
            return variant.sample_type;
        }
    }
    return filament::compose_family_type(sel.family, sel.variant);
}

// Public API

bool AmsEditOverlay::show_for_target(lv_obj_t* parent, SpoolTarget target, IMoonrakerAPI* api,
                                     bool open_on_picker, bool open_on_add_form) {
    SlotInfo initial = target.read ? target.read() : SlotInfo{};
    initial.slot_index = kSpoolTargetSlot;
    initial.global_index = kSpoolTargetSlot;
    auto commit = target.commit;
    target_ = std::move(target);
    const bool shown = show_for_slot(
        parent, kSpoolTargetSlot, initial, api,
        [commit](const EditResult& result) {
            if (result.saved && commit) {
                commit(result.slot_info);
            }
        },
        open_on_picker);
    if (shown && open_on_add_form) {
        handle_add_new_spool();
    }
    return shown;
}

bool AmsEditOverlay::show_for_slot(lv_obj_t* parent, int slot_index, const SlotInfo& initial_info,
                                   IMoonrakerAPI* api, CompletionCallback on_complete,
                                   bool open_on_picker) {
    // A save for this slot that outlived its editor has not committed yet;
    // an editor opened now would show, and could save, the pre-save slot.
    if (save_pending_for(slot_index)) {
        ToastManager::instance().show(ToastSeverity::INFO, lv_tr("Still saving this spool…"), 2500);
        return false;
    }
    // Every piece of per-session state starts from THIS slot. A picker-entry
    // session never runs enter_editor() up front, so nothing may be left for
    // it to inherit from the previous slot.
    // A session still owed its completion ends here, unsaved: reopened while
    // it was sliding out, the overlay stays open and that close never runs.
    if (completion_callback_) {
        fire_completion(false);
    }
#if HELIX_HAS_LABEL_PRINTER
    release_new_spool_label();
#endif
    slot_index_ = slot_index;
    if (slot_index != kSpoolTargetSlot) {
        target_ = {};
    }
    api_ = api;
    completion_callback_ = std::move(on_complete);
    completion_fired_ = false;
    // The previous session's lane stops being followed before this one opens.
    lane_observer_.reset();
    start_lane_session(initial_info);
    recents_pending_ = false;
    recents_loaded_ = false;
    recent_families_.clear();
    recent_brands_.clear();
    cached_spools_.clear();
    cached_searchables_.clear();
    listed_.clear();
    history_entries_.clear();
    listed_query_.reset();
    picker_pending_ = false;
    edited_spoolman_record_ = false;
    spools_from_tracker_ = false;
    picker_search_debounce_.cancel();
    created_spool_id_ = 0;

    // Always prefer the active screen so the overlay renders above everything
    lv_obj_t* screen = lv_screen_active();
    if (!show(screen ? screen : parent)) {
        spdlog::error("[AmsEditOverlay] Failed to push overlay for slot {}", slot_index);
        return false;
    }
    // After show(): the first one initializes the subjects these write.
    load_lane_settings();
#if HELIX_HAS_AMS_DEVICE_EXTRAS
    update_measured_row(initial_info);
#endif

    open_lane_page(initial_info, open_on_picker);
    observe_lane();

    spdlog::info(
        "[AmsEditOverlay] Shown for slot {} (spoolman_id={}, brand={}, material={}, status={})",
        slot_index, initial_info.spoolman_id, initial_info.brand, initial_info.material,
        slot_status_to_string(initial_info.status));
    return true;
}

void AmsEditOverlay::start_lane_session(const SlotInfo& info) {
    park_queued_edit();
    brand_awaits_material_ = false;
    ++session_;
    original_info_ = info;
    last_held_ = info;
    working_info_ = info;
    note_action_form_.reset();
    held_form_.reset();
    color_page_open_ = false;
    save_in_flight_ = false;
    set_save_state(kSaveIdle);
    editor_entered_ = false;
    sel_ = selection_from_slot(working_info_);
    selection_moved_ = false;
    identity_reset_ = false;
    reset_color_draft();
    tag_.reset();
    linked_fetch_pending_ = false;
    reseed_details_for_spool();
    // Assign Spool on a lane that reads a weight keeps that weight; a spool
    // going in over one (begin_fresh_assign) starts at 1 kg instead.
    const spool_assign::SpoolSize size =
        spool_assign::size_for_reading(info.remaining_weight_g, info.total_weight_g);
    size_chip_ = size.chip;
    size_remaining_g_ = size.remaining_g;
    size_total_g_ = size.total_g;
}

void AmsEditOverlay::open_lane_page(const SlotInfo& info, bool open_on_picker) {
    // Per-session view state is set HERE (covered-safe: on_deactivate must not
    // touch it, since it also fires when the QR scanner merely covers us). A
    // lane holding a spool opens on Edit Spool; an empty one, or a request to
    // pick a spool, on Assign Spool.
    const bool holds_spool = spool_assign::screen_for_lane(info) == spool_assign::LaneScreen::Edit;
    const bool edit = !open_on_picker && holds_spool;
    lv_subject_set_int(&mode_subject_, edit ? kModeEdit : kModeAssign);
    if (!edit && holds_spool) {
        // Asked to pick a spool for a lane that holds one.
        begin_fresh_assign();
    }
    enter_editor();
    if (!edit) {
        populate_picker();
    }
    lv_subject_set_int(&add_to_spoolman_subject_, 1);
    lv_subject_set_int(&adding_subject_, 0);
    update_empty_page();
    // A lane holding a spool opens on its summary, an empty one on the empty
    // page; a request to pick a spool opens the list, which goes back to the
    // page the lane would have opened on.
    list_return_page_ = holds_spool ? kPageSummary : kPageEmpty;
    set_page(open_on_picker ? kPageList : edit ? kPageSummary : kPageEmpty);
}

std::optional<spool_assign::LaneScreen> AmsEditOverlay::lane_screen_now() const {
    const AmsBackend* backend = AmsState::instance().get_backend();
    if (!backend || slot_index_ < 0) {
        return std::nullopt;
    }
    const SlotInfo lane = backend->get_slot_info(slot_index_);
    if (lane.slot_index < 0 && lane.global_index < 0) {
        return std::nullopt; // the backend has no such lane
    }
    return spool_assign::screen_for_lane(lane);
}

void AmsEditOverlay::observe_lane() {
    lane_observer_.reset();
    // The editor follows changes to the lane from here on, not a difference
    // between what its opener passed and what the backend reads.
    lane_screen_seen_ = lane_screen_now();
    auto& ams = AmsState::instance();
    if (const AmsBackend* backend = ams.get_backend(); backend && slot_index_ >= 0) {
        lane_baseline_ = backend->get_slot_info(slot_index_);
    }
    // The external spool has no sensor to follow.
    if (slot_index_ < 0 || !ams.are_subjects_initialized()) {
        return;
    }
    lane_observer_ = helix::ui::observe<int>(
        ams.get_slots_version_subject(), this,
        [](AmsEditOverlay* self, int) { self->follow_lane(); }, ams.get_subjects_lifetime());
}

bool AmsEditOverlay::editing_lane() const {
    return save_in_flight_ || color_page_open_ || is_dirty();
}

void AmsEditOverlay::follow_lane() {
    // Covered (a keypad, the scanner) or closing, the editor stays put;
    // on_activate() catches up when it shows again.
    if (!subjects_initialized_ || !editor_entered_ || !is_visible() || completion_fired_ ||
        !lane_observer_) {
        return;
    }
    refresh_lane_strip();
    const std::optional<spool_assign::LaneScreen> now = lane_screen_now();
    if (!now) {
        return;
    }
    if (now == lane_screen_seen_) {
        const SlotInfo fresh = AmsState::instance().get_backend()->get_slot_info(slot_index_);
#if HELIX_HAS_AMS_DEVICE_EXTRAS
        // Same spool in the lane: a scan can still land on it while it is open.
        update_measured_row(fresh);
#endif
        // A spool swapped or filament used while nothing was being edited: show the lane
        // as it is, so the next confirm writes against it.
        if (!editing_lane() && lv_subject_get_int(&save_state_subject_) != kSaveFailed &&
            lane_contents_differ(fresh, lane_baseline_)) {
            lane_baseline_ = fresh;
            spdlog::info("[AmsEditOverlay] Slot {} changed under a clean editor: refreshing",
                         slot_index_);
            original_info_ = fresh;
            working_info_ = fresh;
            sel_ = selection_from_slot(working_info_);
            selection_moved_ = false;
            reset_color_draft();
            reseed_details_for_spool();
            update_ui();
            update_summary();
            fetch_linked_spool();
        }
        return;
    }
    const int page = lv_subject_get_int(&page_subject_);
    const spool_assign::EditorPage shown = page == kPageSummary ? spool_assign::EditorPage::Summary
                                           : page == kPageEmpty ? spool_assign::EditorPage::Empty
                                                                : spool_assign::EditorPage::Other;
    const spool_assign::LaneFollow follow =
        spool_assign::page_after_lane_change(shown, editing_lane(), *now);
    if (follow == spool_assign::LaneFollow::Stay) {
        // Unseen still: the change applies once the user is back on the
        // summary or the empty page with nothing held.
        return;
    }
    lane_screen_seen_ = now;
    const SlotInfo fresh = AmsState::instance().get_backend()->get_slot_info(slot_index_);
    spdlog::info("[AmsEditOverlay] Slot {} now reads {}: showing its {} page", slot_index_,
                 slot_status_to_string(fresh.status),
                 follow == spool_assign::LaneFollow::ToSummary ? "summary" : "empty");
    start_lane_session(fresh);
    load_lane_settings();
#if HELIX_HAS_AMS_DEVICE_EXTRAS
    update_measured_row(fresh);
#endif
    open_lane_page(fresh, false);
    update_ui();
}

void AmsEditOverlay::fetch_linked_spool() {
    // Gate on Spoolman availability: firing the fetch on a Spoolman-less
    // printer is one doomed RPC + warn log per overlay open.
    auto* spoolman_subj = lv_xml_get_subject(nullptr, "printer_has_spoolman");
    const bool has_spoolman = spoolman_subj && lv_subject_get_int(spoolman_subj) == 1;
    if (!has_spoolman || working_info_.spoolman_id <= 0 || !api_) {
        return;
    }
    const int spool_id = working_info_.spoolman_id;
    linked_fetch_pending_ = true;
    auto token = lifetime_.token();
    api_->spoolman().get_spoolman_spool(
        spool_id,
        [this, token, spool_id](const std::optional<SpoolInfo>& spool) {
            // token.defer() gates liveness; no bare expired() check (L081).
            token.defer([this, spool_id, spool]() {
                linked_fetch_pending_ = false;
                if (spool) {
                    apply_linked_spool(spool_id, *spool);
                }
            });
        },
        [this, token, spool_id](const MoonrakerError& err) {
            spdlog::warn("[AmsEditOverlay] Failed to fetch spool {}: {}", spool_id, err.message);
            token.defer([this]() { linked_fetch_pending_ = false; });
        });
}

void AmsEditOverlay::apply_linked_spool(int spool_id, const SpoolInfo& spool) {
    if (working_info_.spoolman_id != spool_id) {
        return; // the slot was relinked while this was in flight
    }

    // Identity: the server's record is authoritative for the spool the editor
    // opened on, so it feeds the original (the diff base) and, unless the
    // user already picked or reset an identity, the working copy. A relinked
    // spool already carries its record's identity.
    if (original_info_.spoolman_id == spool_id) {
        const bool keep_working = selection_moved_ || identity_reset_;
        // Where the lane's firmware owns its identity and this record
        // contradicts it, the lane's values stand and the note names the spool.
        const AmsBackend* backend = AmsState::instance().get_backend();
        const bool lane_values_stand = backend && backend->firmware_owns_lane_identity() &&
                                       contradiction_with_spool(original_info_, spool).any();
        if (spool.filament_id > 0) {
            working_info_.spoolman_filament_id = spool.filament_id;
        }
        if (spool.vendor_id > 0) {
            working_info_.spoolman_vendor_id = spool.vendor_id;
        }
        // The record states the filament whole, so an id it no longer carries
        // goes too.
        working_info_.spoolman_orca_filament_id = spool.orca_filament_id;
        std::vector<SlotInfo*> targets{&original_info_};
        if (!keep_working) {
            targets.push_back(&working_info_);
        }
        for (SlotInfo* info : targets) {
            if (spool.filament_id > 0) {
                info->spoolman_filament_id = spool.filament_id;
            }
            if (spool.vendor_id > 0) {
                info->spoolman_vendor_id = spool.vendor_id;
            }
            info->spoolman_orca_filament_id = spool.orca_filament_id;
            if (lane_values_stand) {
                continue;
            }
            if (!spool.vendor.empty()) {
                info->brand = spool.vendor;
            }
            if (!spool.material.empty()) {
                info->material = spool.material;
            }
            uint32_t rgb = 0;
            if (!spool.color_hex.empty() && helix::parse_hex_color(spool.color_hex.c_str(), rgb)) {
                info->color_rgb = rgb;
            }
        }
        spdlog::debug("[AmsEditOverlay] Synced spool {} from Spoolman: vendor='{}', material='{}'",
                      spool_id, working_info_.brand, working_info_.material);
        // A pick or a reset made before the record landed stays the user's.
        if (!keep_working) {
            sel_ = selection_from_slot(working_info_);
            if (!details_color_set_) {
                details_color_ = working_info_.color_rgb;
            }
        }
    }

    // More fields: the record's values, except a field already typed into.
    const SpoolInfo seed = detail_original_;
    const SpoolInfo typed = detail_working_;
    detail_original_ = spool;
    detail_working_ = spool;
    if (typed.price != seed.price) {
        detail_working_.price = typed.price;
    }
    if (typed.location != seed.location) {
        detail_working_.location = typed.location;
    }
    if (typed.lot_nr != seed.lot_nr) {
        detail_working_.lot_nr = typed.lot_nr;
    }
    if (typed.comment != seed.comment) {
        detail_working_.comment = typed.comment;
    }
    details_spool_id_ = spool_id;

    if (editor_entered_) {
        rebuild_option_lists();
        update_summary();
        update_temp_display();
        populate_detail_fields();
    }
}

void AmsEditOverlay::return_to_editor() {
    if (!editor_entered_) {
        enter_editor();
        return;
    }
    set_view(kViewEditor);
}

void AmsEditOverlay::apply_scanned_spool(const SpoolInfo& spool) {
    SlotInfo scanned;
    apply_spool_to_slot(scanned, spool);
    scanned.slot_index = working_info_.slot_index;
    scanned.global_index = working_info_.global_index;
    working_info_ = scanned;
    // A scanned spool is known whole: it opens on Edit Spool and is saved like any
    // other confirmed choice.
    lv_subject_set_int(&adding_subject_, 0);
    set_mode(kModeEdit);
    load_swapped_spool();
    // Scanned from the empty page or the New Spool list, the spool is
    // reviewed where Save is: the summary.
    const int page = lv_subject_get_int(&page_subject_);
    if (page == kPageEmpty || page == kPageList) {
        set_page(kPageSummary);
    }
    commit_live_if_dirty();
}

void AmsEditOverlay::load_swapped_spool() {
    // The More section now describes the NEW spool: blank until its record
    // lands, so Save cannot write the previous spool's fields onto it.
    reseed_details_for_spool();
    sel_ = selection_from_slot(working_info_);
    selection_moved_ = false;
    reset_color_draft();
    if (!editor_entered_) {
        enter_editor();
        return;
    }
    set_view(kViewEditor);
    update_ui();
    rebuild_option_lists();
    update_summary();
    populate_detail_fields();
    refresh_tag_state();
    fetch_linked_spool();
}

// OverlayBase Hooks

lv_obj_t* AmsEditOverlay::create(lv_obj_t* parent) {
    if (!OverlayBase::create(parent)) {
        return nullptr;
    }

    // The header title (the lane name, "Gate 3") is subject-written; bind it
    // here once per tree rather than through overlay_panel's title_subject
    // forward, which the shared header_bar applies at its own build time.
    lv_obj_t* header_title = find_widget("header_title");
    if (header_title) {
        lv_label_bind_text(header_title, &title_subject_, nullptr);
    }

    // header_bar's optional trailing badge: the Spoolman mark + "#19". Wired
    // from C++ like the title, so the shared header component carries no
    // bind_text of its own.
    lv_obj_t* badge_text = find_widget("header_title_badge_text");
    if (badge_text) {
        lv_label_bind_text(badge_text, &spoolman_id_subject_, nullptr);
    }

    spdlog::info("[AmsEditOverlay] Overlay created");
    return overlay_root_;
}

void AmsEditOverlay::on_ui_destroyed() {}

void AmsEditOverlay::on_dismissed() {
#if HELIX_HAS_LABEL_PRINTER
    // A save still waiting on its echo closes with no toast to carry the label.
    release_new_spool_label();
#endif
    lane_observer_.reset();
    park_queued_edit();
    // Idempotent: Save and Back have already fired it on their own paths.
    fire_completion(false);
}

void AmsEditOverlay::on_activate() {
    OverlayBase::on_activate();
    update_ui();
    // The push sets the overlay's final width after the editor was built, so
    // the color row is measured again at the width it shows at; back from the
    // color page, its recents may have changed too.
    size_color_row();
    // A cover (keypad, scanner) dropped any open-time fetch still in flight;
    // re-arm the ones that never landed.
    if (editor_entered_) {
        if (!linked_fetch_pending_ && details_spool_id_ != working_info_.spoolman_id) {
            fetch_linked_spool();
        }
        if (!recents_pending_ && !recents_loaded_) {
            fetch_recents();
        }
        // Assign Spool's list load died with the cover too.
        if (picker_pending_ && lv_subject_get_int(&mode_subject_) == kModeAssign) {
            populate_picker();
        }
        // The lane may have filled or run out while the editor was covered.
        follow_lane();
    }
}

void AmsEditOverlay::on_deactivating(DeactivateReason reason) {
    // Fires when POPPED **and** when COVERED (e.g. QR scanner pushed on top).
    // Must NOT fire completion or reset the view subject — session state
    // resets happen in show_for_slot(). A pending debounced search belongs to
    // the session being left.
    picker_search_debounce_.cancel();
    // Leaving for real, lifetime_ is invalidated right after this hook and its
    // fetches die here. Behind the screensaver they still land.
    if (reason != DeactivateReason::Suspended) {
        linked_fetch_pending_ = false;
        recents_pending_ = false;
    }
    spdlog::debug("[AmsEditOverlay] on_deactivating()");
}

// Subject Management

void AmsEditOverlay::init_subjects() {
    init_subjects_guarded([this]() {
        title_subject_.init_string(title_buf_, nullptr, sizeof(title_buf_), "--");
        subjects_.register_subject(&title_subject_);
        UI_MANAGED_SUBJECT_INT(page_subject_, kPageSummary, "ams_edit_page", subjects_);
        UI_MANAGED_SUBJECT_STRING(product_line_subject_, product_line_buf_, "",
                                  "ams_edit_product_line", subjects_);
        UI_MANAGED_SUBJECT_STRING(material_line_subject_, material_line_buf_, "",
                                  "ams_edit_material_line", subjects_);
        UI_MANAGED_SUBJECT_STRING(lane_line_subject_, lane_line_buf_, "", "ams_edit_lane_line",
                                  subjects_);
        UI_MANAGED_SUBJECT_STRING(lane_title_subject_, lane_title_buf_, "", "ams_edit_lane_title",
                                  subjects_);
        UI_MANAGED_SUBJECT_STRING(runout_text_subject_, runout_text_buf_, "",
                                  "ams_edit_runout_text", subjects_);
        UI_MANAGED_SUBJECT_STRING(empty_title_subject_, empty_title_buf_, "",
                                  "ams_edit_empty_title", subjects_);
        UI_MANAGED_SUBJECT_INT(has_last_subject_, 0, "ams_edit_has_last", subjects_);
        UI_MANAGED_SUBJECT_STRING(last_product_subject_, last_product_buf_, "",
                                  "ams_edit_last_product", subjects_);
        UI_MANAGED_SUBJECT_STRING(last_material_subject_, last_material_buf_, "",
                                  "ams_edit_last_material", subjects_);
        UI_MANAGED_SUBJECT_INT(add_to_spoolman_subject_, 1, "ams_edit_add_to_spoolman", subjects_);
        UI_MANAGED_SUBJECT_INT(adding_subject_, 0, "ams_edit_adding", subjects_);
        s_lane_colors.ensure_size(kMaxLaneChips);
        s_lane_labels.ensure_size(kMaxLaneChips);
        UI_MANAGED_SUBJECT_INT(brand_count_subject_, 0, "ams_edit_brand_count", subjects_);
        UI_MANAGED_SUBJECT_INT(brand_selected_subject_, -1, "ams_edit_brand_selected", subjects_);
        UI_MANAGED_SUBJECT_INT(product_count_subject_, 0, "ams_edit_product_count", subjects_);
        UI_MANAGED_SUBJECT_INT(product_selected_subject_, -1, "ams_edit_product_selected",
                               subjects_);
        UI_MANAGED_SUBJECT_INT(panel_ready_subject_, 0, "ams_edit_panel_ready", subjects_);
        UI_MANAGED_SUBJECT_STRING(pick_no_detail_subject_, pick_no_detail_buf_, "",
                                  "ams_edit_pick_no_detail", subjects_);
        UI_MANAGED_SUBJECT_INT(lane_count_subject_, 0, "ams_edit_lane_count", subjects_);
        UI_MANAGED_SUBJECT_INT(lane_selected_subject_, -1, "ams_edit_lane_selected", subjects_);
        UI_MANAGED_SUBJECT_INT(clear_archive_subject_, 0, "ams_edit_clear_archive", subjects_);
        UI_MANAGED_SUBJECT_INT(clear_can_archive_subject_, 0, "ams_edit_clear_can_archive",
                               subjects_);
        UI_MANAGED_SUBJECT_INT(clear_blocked_subject_, 0, "ams_edit_clear_blocked", subjects_);
        UI_MANAGED_SUBJECT_STRING(clear_hint_subject_, clear_hint_buf_, "", "ams_edit_clear_hint",
                                  subjects_);
        UI_MANAGED_SUBJECT_STRING(clear_title_subject_, clear_title_buf_, "",
                                  "ams_edit_clear_title", subjects_);
        UI_MANAGED_SUBJECT_INT(mode_subject_, kModeAssign, "ams_edit_mode", subjects_);

        // View state (kViewEditor) - registered globally
        UI_MANAGED_SUBJECT_INT(view_mode_subject_, 0, "ams_edit_view", subjects_);

        // The spools list's state (picker_state_subject_) - registered globally
        UI_MANAGED_SUBJECT_INT(picker_state_subject_, 0, "edit_picker_state", subjects_);

        // Header Save button dirty gate (1=disabled). Starts disabled — nothing
        // is dirty when the editor opens.

        UI_MANAGED_SUBJECT_INT(save_state_subject_, kSaveIdle, "ams_edit_save_state", subjects_);
        UI_MANAGED_SUBJECT_STRING(save_error_subject_, save_error_buf_, "", "ams_edit_save_error",
                                  subjects_);
        UI_MANAGED_SUBJECT_STRING(save_wait_text_subject_, save_wait_text_buf_, "Saving...",
                                  "ams_edit_save_wait_text", subjects_);

        // Managed-vs-untracked signal: drives the header Spoolman badge, the
        // More section's Spoolman-owned fields and the "Saves to" line.
        UI_MANAGED_SUBJECT_INT(is_managed_subject_, 0, "ams_edit_is_managed", subjects_);
        UI_MANAGED_SUBJECT_INT(spool_disagrees_subject_, 0, "ams_edit_spool_disagrees", subjects_);
        UI_MANAGED_SUBJECT_STRING(spool_disagreement_text_subject_, spool_disagreement_buf_, "",
                                  "ams_edit_spool_disagreement_text", subjects_);
        UI_MANAGED_SUBJECT_INT(firmware_lacks_material_subject_, 0,
                               "ams_edit_firmware_lacks_material", subjects_);

        // Scan QR reachability: Spoolman availability AND a camera on this
        // build. The header button binds its hidden flag to this.
        UI_MANAGED_SUBJECT_INT(scan_enabled_subject_, 0, "ams_edit_scan_enabled", subjects_);

        // Row visibility for the Generic-gated product dropdown.
        UI_MANAGED_SUBJECT_INT(product_hidden_subject_, 1, "ams_edit_product_hidden", subjects_);
        UI_MANAGED_SUBJECT_INT(no_product_subject_, 1, "ams_edit_no_product", subjects_);
        UI_MANAGED_SUBJECT_INT(star_state_subject_, 0, "ams_edit_star_state", subjects_);
        UI_MANAGED_SUBJECT_INT(has_favorites_subject_, 0, "ams_edit_has_favorites", subjects_);
        // The color line and row (update_color_row).
        UI_MANAGED_SUBJECT_STRING(color_current_multi_subject_, color_current_multi_buf_, "",
                                  "ams_edit_color_current_multi", subjects_);
        UI_MANAGED_SUBJECT_STRING(color_name_subject_, color_name_buf_, "", "ams_edit_color_name",
                                  subjects_);
        s_recent_colors.ensure_size(swatch_cap());
        UI_MANAGED_SUBJECT_INT(recent_count_subject_, 0, "ams_edit_recent_count", subjects_);
        // The color dots (ams_edit_color_dots.xml).
        s_seg_colors.ensure_size(kMaxColors);
        UI_MANAGED_SUBJECT_INT(multi_capable_subject_, 0, "ams_edit_multi_capable", subjects_);
        UI_MANAGED_SUBJECT_INT(seg_count_subject_, 1, "ams_edit_seg_count", subjects_);
        UI_MANAGED_SUBJECT_INT(seg_selected_subject_, 0, "ams_edit_seg_selected", subjects_);
        UI_MANAGED_SUBJECT_INT(color_mode_subject_, 0, "ams_edit_color_mode", subjects_);
        UI_MANAGED_SUBJECT_INT(translucent_subject_, 0, "ams_edit_translucent", subjects_);
        UI_MANAGED_SUBJECT_INT(translucent_locked_subject_, 0, "ams_edit_translucent_locked",
                               subjects_);
        // The spool tiles, the common spools until favorites are known.
        refresh_spool_tiles();

        // Temperatures, remaining weight, badges, disclosure.
        UI_MANAGED_SUBJECT_INT(tag_badge_visible_subject_, 0, "ams_edit_tag_badge_visible",
                               subjects_);
        // Per-field "from tag" badges: the value the form shows is the tag's.
        UI_MANAGED_SUBJECT_INT(tag_material_subject_, 0, "ams_edit_tag_material", subjects_);
        UI_MANAGED_SUBJECT_INT(tag_brand_subject_, 0, "ams_edit_tag_brand", subjects_);
        UI_MANAGED_SUBJECT_INT(tag_product_subject_, 0, "ams_edit_tag_product", subjects_);
        UI_MANAGED_SUBJECT_INT(tag_color_subject_, 0, "ams_edit_tag_color", subjects_);
        UI_MANAGED_SUBJECT_INT(tag_temps_subject_, 0, "ams_edit_tag_temps", subjects_);
        UI_MANAGED_SUBJECT_INT(measured_shown_subject_, 0, "ams_edit_measured_shown", subjects_);
        UI_MANAGED_SUBJECT_INT(measured_color_subject_, 0, "ams_edit_measured_color", subjects_);
        UI_MANAGED_SUBJECT_STRING(measured_text_subject_, measured_text_buf_, "",
                                  "ams_edit_measured_text", subjects_);
        UI_MANAGED_SUBJECT_STRING(temp_text_subject_, temp_buf_, "", "ams_edit_temp_text",
                                  subjects_);
        UI_MANAGED_SUBJECT_STRING(remaining_text_subject_, remaining_buf_, "",
                                  "ams_edit_remaining_text", subjects_);
        UI_MANAGED_SUBJECT_INT(reset_tag_visible_subject_, 0, "ams_edit_reset_tag_visible",
                               subjects_);
        UI_MANAGED_SUBJECT_INT(clear_visible_subject_, 0, "ams_edit_clear_visible", subjects_);
        // The two smallest classes fold the lane's settings behind a disclosure.

        // Spoolman spool number for the header badge ("#19").
        UI_MANAGED_SUBJECT_STRING(spoolman_id_subject_, spoolman_id_buf_, "",
                                  "ams_edit_spoolman_id", subjects_);

        // The lane's Assigned Tool and Endless Spool rows (load_lane_settings).
        UI_MANAGED_SUBJECT_INT(lane_visible_subject_, 0, "ams_edit_lane_visible", subjects_);
        UI_MANAGED_SUBJECT_INT(runout_stated_subject_, 0, "ams_edit_runout_stated", subjects_);
        UI_MANAGED_SUBJECT_INT(lane_tap_subject_, 0, "ams_edit_lane_tap", subjects_);
        UI_MANAGED_SUBJECT_INT(tool_row_visible_subject_, 0, "ams_edit_tool_row_visible",
                               subjects_);
        UI_MANAGED_SUBJECT_INT(backup_row_visible_subject_, 0, "ams_edit_backup_row_visible",
                               subjects_);
        UI_MANAGED_SUBJECT_INT(tool_editable_subject_, 1, "ams_edit_tool_editable", subjects_);
        UI_MANAGED_SUBJECT_STRING(tool_refusal_subject_, tool_refusal_buf_, "",
                                  "ams_edit_tool_refusal", subjects_);
        UI_MANAGED_SUBJECT_INT(backup_editable_subject_, 0, "ams_edit_backup_editable", subjects_);

        // Expose the label-printer readiness flag to XML so
        // btn_detail_print_label can bind its `hidden` flag declaratively and
        // track pairing/unpairing while the overlay is open.
        lv_xml_register_subject(nullptr, "label_printer_configured",
                                helix::label_printer_configured_subject());
    });
}

void AmsEditOverlay::deinit_subjects() {
    save_wait_action_observer_.reset();
    lane_observer_.reset();
    // The pools are file-wide; only the instance that registered them gives
    // them back, so a second editor object (a test's) leaves the live one alone.
    if (subjects_initialized_) {
        s_recent_colors.reclaim();
        s_seg_colors.reclaim();
        s_tile_colors.reclaim();
        s_tile_labels.reclaim();
        s_lane_colors.reclaim();
        s_lane_labels.reclaim();
        s_lane_filled.reclaim();
        s_brand_labels.reclaim();
        s_product_labels.reclaim();
        s_product_details.reclaim();
        s_tile_favorites.reclaim();
    }
    deinit_subjects_base(subjects_);
}

// Identity dropdowns

void AmsEditOverlay::fill_dropdown(const char* name, const std::vector<Option>& options_list,
                                   const std::string& selected_payload) {
    std::string options;
    int selected = -1;
    for (size_t i = 0; i < options_list.size(); ++i) {
        if (!options.empty()) {
            options += '\n';
        }
        options += options_list[i].label;
        if (!options_list[i].more && selected < 0 &&
            helix::text_io::equals_ignore_case(options_list[i].payload, selected_payload)) {
            selected = static_cast<int>(i);
        }
    }
    lv_obj_t* dd = find_widget(name);
    if (!dd) {
        return;
    }
    if (options_list.empty()) {
        // No lines for this brand: an empty list, and no phantom first-item
        // selection.
        lv_dropdown_set_options(dd, "");
        return;
    }
    lv_dropdown_set_options(dd, options.c_str());
    lv_dropdown_set_selected(dd, selected < 0 ? 0 : selected);
}

void AmsEditOverlay::refresh_dropdowns() {
    fill_dropdown("dropdown_material", material_options_,
                  material_payload(sel_.family, sel_.variant));
    fill_dropdown("dropdown_brand", brand_options_, sel_.brand);
    fill_dropdown("dropdown_product", product_options_, sel_.product_id);
}

std::optional<std::vector<std::string>> AmsEditOverlay::firmware_materials() {
    const AmsBackend* backend = AmsState::instance().get_backend();
    auto materials = backend ? backend->get_supported_materials() : std::nullopt;
    if (materials && materials->empty()) {
        materials.reset();
    }
    return materials;
}

void AmsEditOverlay::rebuild_option_lists() {
    if (!catalog_) {
        return;
    }
    // Firmware that validates the material against its own list is offered
    // only what it accepts; the slot's current value still shows below.
    const auto allowed = firmware_materials();

    // MATERIAL: recents hoisted over all families, then "Browse catalog...".
    std::vector<Option> material;
    std::vector<std::string> families =
        hoist_recents(allowed ? catalog_->families_allowing(*allowed) : catalog_->all_families(),
                      recent_families_);
    if (recent_families_.empty()) {
        // No recents yet: the common families lead so the row opens useful.
        const char* const common[] = {"PLA", "PETG", "ABS", "ASA", "PA", "TPU", "PC"};
        std::vector<std::string> lead;
        for (const char* fam : common) {
            for (const auto& f : families) {
                if (helix::text_io::equals_ignore_case(f, fam)) {
                    lead.push_back(f);
                }
            }
        }
        std::set<std::string> taken;
        for (const auto& f : lead) {
            taken.insert(helix::text_io::to_lower(f));
        }
        for (const auto& f : families) {
            if (taken.insert(helix::text_io::to_lower(f)).second) {
                lead.push_back(f);
            }
        }
        families = std::move(lead);
    }
    // One flat list of precise types, each family's variants in the catalog's
    // order ("ASA", "ASA-CF", "Silk PLA"...), spelled as the type a family and
    // variant compose to: picking one sets the family and variant together. A
    // selection the catalog lacks leads, selected.
    const std::string selected = material_payload(sel_.family, sel_.variant);
    bool selection_known = false;
    for (const auto& fam : families) {
        for (const auto& v : catalog_->variants_in_family(fam)) {
            if (!printer::type_allowed(allowed, v.sample_type)) {
                continue;
            }
            const std::string payload = material_payload(fam, v.label);
            material.push_back({filament::compose_family_type(fam, v.label), payload, false});
            selection_known =
                selection_known || helix::text_io::equals_ignore_case(payload, selected);
        }
    }
    if (!selection_known) {
        material.insert(material.begin(), {filament::compose_family_type(sel_.family, sel_.variant),
                                           selected, false});
    }
    material.push_back({lv_tr("Browse catalog..."), {}, true});
    material_options_ = std::move(material);

    // BRAND: Generic, then recents, then every other maker (the product says
    // the material), then "Browse catalog...".
    std::vector<Option> brands;
    brands.push_back({"Generic", "Generic", false});
    std::vector<std::string> makers = catalog_->all_brands();
    std::vector<std::string> ordered = hoist_recents(makers, recent_brands_);
    bool brand_known = helix::text_io::equals_ignore_case(sel_.brand, "Generic");
    for (const auto& brand : ordered) {
        if (helix::text_io::equals_ignore_case(brand, "Generic")) {
            continue; // already leads the list
        }
        brands.push_back({brand, brand, false});
        if (helix::text_io::equals_ignore_case(brand, sel_.brand)) {
            brand_known = true;
        }
    }
    if (!brand_known) {
        brands.insert(brands.begin() + 1, {sel_.brand, sel_.brand, false});
    }
    brands.push_back({lv_tr("Browse catalog..."), {}, true});
    // Starred products lead: the catalog picker's own Favorites view.
    if (!helix::filament_favorites::load_favorite_ids().empty()) {
        brands.insert(brands.begin(),
                      {std::string(lv_tr("Favorites")) + " \xE2\x98\x85", {}, true, true});
    }
    brand_options_ = std::move(brands);
    refresh_spool_tiles();

    // PRODUCT: every line of the brand the firmware accepts, each carrying
    // its material and type, then "Other..." (described by Material instead).
    // Hidden under Generic.
    std::vector<Option> products;
    if (!helix::text_io::equals_ignore_case(sel_.brand, "Generic")) {
        for (const auto* ef : catalog_->products_for_brand(sel_.brand)) {
            if (printer::type_allowed(allowed, ef->type)) {
                products.push_back({ef->name, ef->id, false});
            }
        }
        // Firmware that names the product without a catalog id (the CFS fork's
        // NAME) opens on the line of that name, or on the name itself when the
        // catalog has none. Only the slot's own product: once the user moves
        // the selection, the name describes what was there before.
        const bool named_without_id =
            !selection_moved_ && sel_.product_id.empty() && !working_info_.product_name.empty();
        bool name_listed = false;
        if (named_without_id) {
            for (const auto& option : products) {
                if (helix::text_io::equals_ignore_case(option.label, working_info_.product_name)) {
                    sel_.product_id = option.payload;
                    name_listed = true;
                    break;
                }
            }
            if (!name_listed) {
                products.insert(products.begin(), {working_info_.product_name, {}, false});
            }
        }
        // An unresolved saved product still shows (selected) so an untouched
        // open+save keeps it.
        bool product_known = sel_.product_id.empty();
        for (const auto& option : products) {
            if (option.payload == sel_.product_id) {
                product_known = true;
                break;
            }
        }
        if (!product_known) {
            const std::string label =
                working_info_.product_name.empty() ? sel_.product_id : working_info_.product_name;
            products.insert(products.begin(), {label, sel_.product_id, false});
        }
    }
    if (!products.empty()) {
        products.push_back({lv_tr("Other…"), {}, false});
    }
    product_options_ = std::move(products);
    lv_subject_set_int(&product_hidden_subject_,
                       helix::text_io::equals_ignore_case(sel_.brand, "Generic") ? 1 : 0);
    // Material shows where no product says it; Type where it has variants.
    lv_subject_set_int(&no_product_subject_, sel_.product_id.empty() ? 1 : 0);
    update_star_state();

    refresh_dropdowns();
}

void AmsEditOverlay::handle_option_selected(int row, int index) {
    const std::vector<Option>* options_list = nullptr;
    switch (row) {
    case 0:
        options_list = &material_options_;
        break;
    case 2:
        options_list = &brand_options_;
        break;
    case 3:
        options_list = &product_options_;
        break;
    default:
        return;
    }
    if (index < 0 || static_cast<size_t>(index) >= options_list->size()) {
        return;
    }
    const Option& option = (*options_list)[index];
    if (option.more) {
        // "Browse catalog...": the full catalog picker. A pick
        // there seeds family, variant, brand and product in one step.
        if (!catalog_sheet_) {
            catalog_sheet_ = std::make_unique<FilamentCatalogPickerModal>();
        }
        catalog_sheet_->set_seed_vendor(
            option.favorites
                ? std::optional<std::string>(FilamentCatalogSelector::favorites_vendor())
                : std::nullopt);
        catalog_sheet_->show(lv_screen_active(), sel_.family, firmware_materials(),
                             [](const helix::printer::EffectiveFilament& ef) {
                                 get_ams_edit_overlay().apply_catalog_pick(ef);
                             });
        // The dropdown now reads "Browse catalog..."; put the real selection
        // back, so a cancelled sheet leaves the row as it was.
        refresh_dropdowns();
        return;
    }
    switch (row) {
    case 0: {
        brand_awaits_material_ = false; // the material was answered, even if it is the one shown
        // A precise type: its family and variant at once.
        if (helix::text_io::equals_ignore_case(option.payload,
                                               material_payload(sel_.family, sel_.variant))) {
            return;
        }
        const auto [family, variant] = split_material_payload(option.payload);
        if (!helix::text_io::equals_ignore_case(family, sel_.family)) {
            sel_ = apply_family_change(sel_, family, *catalog_);
        }
        sel_.variant = variant;
        sel_.product_id.clear(); // the product described the old material
        break;
    }
    case 2:
        if (helix::text_io::equals_ignore_case(option.payload, sel_.brand)) {
            return;
        }
        sel_.brand = option.payload;
        sel_.product_id.clear(); // lines are per-brand
        break;
    case 3:
        if (option.payload == sel_.product_id) {
            return;
        }
        sel_.product_id = option.payload;
        // A product carries its material and type.
        if (const auto* ef =
                option.payload.empty() ? nullptr : catalog_->resolve_id(option.payload)) {
            sel_.family = filament::display_family(ef->type);
            sel_.variant = filament::variant_label(ef->type, sel_.family);
        }
        break;
    default:
        return;
    }
    selection_moved_ = true;
    rebuild_option_lists();
    update_summary();
    update_temp_display();
}

// View Switching

void AmsEditOverlay::set_view(int view) {
    lv_subject_set_int(&view_mode_subject_, view);
}

void AmsEditOverlay::set_mode(int mode) {
    lv_subject_set_int(&mode_subject_, mode);
    update_header_and_panel();
}

void AmsEditOverlay::set_page(int page) {
    if (!subjects_initialized_) {
        return;
    }
    lv_subject_set_int(&page_subject_, page);
    update_page_title();
    if (page == kPageFilament || page == kPageSummary) {
        // The color row is measured at the width it shows at.
        size_color_row();
    }
    if (page == kPageSummary || page == kPageEmpty) {
        // Back on a lane page: a fill or runout seen elsewhere applies now.
        follow_lane();
    }
}

void AmsEditOverlay::update_page_title() {
    const int page = lv_subject_get_int(&page_subject_);
    std::string title;
    switch (page) {
    case kPageList:
        title = lv_tr("New Spool");
        break;
    case kPageFilament:
        title = lv_tr("Filament");
        break;
    case kPageLane:
        title = fmt::format(fmt::runtime(lv_tr("{} Settings")), editor_lane_label(slot_index_));
        break;
    case kPageDetails:
        title = lv_tr("Spoolman Details");
        break;
    default:
        // The lane strip names the lane; a spool in no lane names itself.
        title =
            slot_index_ >= 0 ? std::string(lv_tr("Edit Filament")) : editor_lane_label(slot_index_);
        break;
    }
    snprintf(title_buf_, sizeof(title_buf_), "%s", title.c_str());
    lv_subject_set_string(&title_subject_, title_buf_);
}

void AmsEditOverlay::update_lane_line() {
    if (!subjects_initialized_) {
        return;
    }
    const bool tool_row = lv_subject_get_int(&tool_row_visible_subject_) == 1;
    const bool backup_row = lv_subject_get_int(&backup_row_visible_subject_) == 1;
    const AmsBackend* backend = AmsState::instance().get_backend();
    const LaneNoun noun = backend ? backend->lane_noun() : active_lane_noun();
    // A runout of this lane continues from its backup where the printer
    // switches spools, else it pauses.
    lv_subject_t* endless = lv_xml_get_subject(nullptr, "ams_endless_state");
    const auto kind =
        static_cast<printer::EndlessSpoolStatusKind>(endless ? lv_subject_get_int(endless) : 0);
    const bool continues = backup_row && lane_working_.backup >= 0 &&
                           (kind == printer::EndlessSpoolStatusKind::On ||
                            kind == printer::EndlessSpoolStatusKind::OnWithoutBackup);
    const std::string backup_lane =
        lane_working_.backup >= 0 ? lane_label(noun, lane_working_.backup) : std::string();

    // The summary's row: "Lane Settings" over "Assigned T0 · Pauses on runout".
    // The tool number is the lane's mapping, which G-code T0 loads; on a rig of
    // several heads it names no head.
    // The XML shows it only where a lane setting can change.
    const std::string title = fmt::format(fmt::runtime(lv_tr("{} Settings")), noun_text(noun));
    snprintf(lane_title_buf_, sizeof(lane_title_buf_), "%s", title.c_str());
    lv_subject_set_string(&lane_title_subject_, lane_title_buf_);
    std::string line;
    if (tool_row) {
        line = lane_working_.tool >= 0
                   ? fmt::format(fmt::runtime(lv_tr("Assigned {}")), tool_label(lane_working_.tool))
                   : std::string(lv_tr("No tool assigned"));
    }
    const bool tool_editable = tool_row && lv_subject_get_int(&tool_editable_subject_) == 1;
    const bool backup_editable = backup_row && lv_subject_get_int(&backup_editable_subject_) == 1;
    std::string runout;
    bool refill_switchable = false;
    if (backup_editable) {
        runout = continues
                     ? fmt::format(fmt::runtime(lv_tr("Continues from {} on runout")), backup_lane)
                     : std::string(lv_tr("Pauses on runout"));
    } else if (backend && slot_index_ >= 0) {
        // A backup the firmware keeps: say what a runout of this lane will do.
        const auto caps = backend->get_endless_spool_capabilities();
        const std::optional<int> backup = backend->runout_backup_for(slot_index_);
        switch (spool_assign::runout_line(caps, backup)) {
        case spool_assign::RunoutLine::Continues:
            runout = fmt::format(fmt::runtime(lv_tr("Continues from {} on runout")),
                                 lane_label(noun, *backup));
            break;
        case spool_assign::RunoutLine::NoMatch:
            runout = lv_tr("Pauses on runout (no matching spool)");
            break;
        case spool_assign::RunoutLine::Off:
            runout = fmt::format(fmt::runtime(lv_tr("Pauses on runout ({} off)")),
                                 caps.provider.empty() ? std::string(lv_tr("automatic refill"))
                                                       : caps.provider);
            break;
        case spool_assign::RunoutLine::FirmwareChooses:
            runout = printer::endless_spool_status(caps).text;
            break;
        case spool_assign::RunoutLine::None:
            break;
        }
        refill_switchable = caps.switchable && !runout.empty();
    }
    lv_subject_set_int(&runout_stated_subject_, !backup_editable && !runout.empty() ? 1 : 0);
    lv_subject_set_int(&lane_tap_subject_,
                       static_cast<int>(spool_assign::lane_tap(tool_editable || backup_editable,
                                                               refill_switchable)));
    if (!runout.empty()) {
        line += (line.empty() ? "" : " · ") + runout;
    }
    snprintf(lane_line_buf_, sizeof(lane_line_buf_), "%s", line.c_str());
    lv_subject_set_string(&lane_line_subject_, lane_line_buf_);

    // The Lane Settings page's sentence.
    const std::string sentence =
        continues ? fmt::format(fmt::runtime(
                                    lv_tr("When this spool runs out, printing continues from {}.")),
                                backup_lane)
                  : std::string(lv_tr("When this spool runs out, the print pauses."));
    snprintf(runout_text_buf_, sizeof(runout_text_buf_), "%s", sentence.c_str());
    lv_subject_set_string(&runout_text_subject_, runout_text_buf_);
}

void AmsEditOverlay::handle_lane_row() {
    switch (static_cast<spool_assign::LaneTap>(lv_subject_get_int(&lane_tap_subject_))) {
    case spool_assign::LaneTap::LanePage:
        set_page(kPageLane);
        break;
    case spool_assign::LaneTap::RefillToggle:
        // The unit's own switch for the feature.
        get_ams_device_operations_overlay().show(lv_screen_active());
        break;
    case spool_assign::LaneTap::None:
        break;
    }
}

void AmsEditOverlay::update_empty_page() {
    if (!subjects_initialized_) {
        return;
    }
    const std::string lane = editor_lane_label(slot_index_);
    const std::string title = fmt::format(fmt::runtime(lv_tr("{} is empty")), lane);
    snprintf(empty_title_buf_, sizeof(empty_title_buf_), "%s", title.c_str());
    lv_subject_set_string(&empty_title_subject_, empty_title_buf_);
    // An empty lane still carries the filament it last held; a lane cleared
    // here remembers the spool that came out.
    const SlotInfo& last = last_held_;
    const bool has_last = !last.material.empty();
    lv_subject_set_int(&has_last_subject_, has_last ? 1 : 0);
    const std::string held =
        has_last ? fmt::format(fmt::runtime(lv_tr("Last held: {}")), product_line_of(last))
                 : std::string();
    snprintf(last_product_buf_, sizeof(last_product_buf_), "%s", held.c_str());
    lv_subject_set_string(&last_product_subject_, last_product_buf_);
    const std::string material_line = material_color_line(
        product_line_of(last, false), last.material,
        slot_has_colour(last) ? helix::ams::slot_color_name(last.color_rgb) : std::string());
    snprintf(last_material_buf_, sizeof(last_material_buf_), "%s",
             has_last ? material_line.c_str() : "");
    lv_subject_set_string(&last_material_subject_, last_material_buf_);
    if (lv_obj_t* spool = find_widget("empty_last_spool")) {
        // The spool it held, run out.
        spool_canvas_set_filament(spool, last);
        ui_spool_canvas_set_fill_level(spool, 0.0f);
    }
}

void AmsEditOverlay::update_tag_reset() {
    // The Filament page's reset shows only while the form differs from what
    // the spool's tag states.
    if (!subjects_initialized_) {
        return;
    }
    bool differs = false;
    if (tag_ && !tag_->empty()) {
        const SlotInfo shown = shown_slot();
        const SlotInfo tagged = ams::reset_to_tag(shown, *tag_);
        differs = tagged.material != shown.material || tagged.brand != shown.brand ||
                  tagged.product_name != shown.product_name ||
                  tagged.color_rgb != shown.color_rgb ||
                  tagged.multi_color_hexes != shown.multi_color_hexes;
    }
    lv_subject_set_int(&reset_tag_visible_subject_, differs ? 1 : 0);
}

void AmsEditOverlay::handle_new_spool() {
    if (!subjects_initialized_ || save_in_flight_) {
        return;
    }
    list_return_page_ = lv_subject_get_int(&page_subject_);
    if (lv_subject_get_int(&page_subject_) == kPageSummary) {
        // Back from the list returns to the summary as it was, held edits and all.
        held_form_ = capture_form();
        handle_different_spool();
    } else {
        populate_picker();
    }
    set_page(kPageList);
}

void AmsEditOverlay::handle_add_new_spool() {
    if (!subjects_initialized_ || save_in_flight_) {
        return;
    }
    // A spool Spoolman does not know: the Filament screen, preset to a full
    // 1 kg Generic spool. Back from it lands on the summary with it held.
    begin_fresh_assign();
    set_mode(kModeAssign);
    lv_subject_set_int(&adding_subject_, 1);
    rebuild_option_lists();
    update_ui();
    set_page(kPageFilament);
}

void AmsEditOverlay::handle_same_filament() {
    if (!subjects_initialized_ || save_in_flight_) {
        return;
    }
    // One tap: a full spool of the filament the lane last held, created in
    // Spoolman where it is set up, and assigned.
    working_info_ = last_held_;
    working_info_.status = original_info_.status;
    working_info_.clear_spoolman_link();
    working_info_.spool_name.clear();
    sel_ = selection_from_slot(working_info_);
    selection_moved_ = false;
    reset_color_draft();
    reseed_details_for_spool();
    set_mode(kModeAssign);
    apply_size_chip(0, spool_assign::kDefaultSpoolGrams, spool_assign::kDefaultSpoolGrams);
    save_new_spool(spoolman_set_up());
}

bool AmsEditOverlay::spoolman_set_up() const {
    return api_ && get_printer_state().is_spoolman_available();
}

void AmsEditOverlay::save_new_spool(bool add_to_spoolman) {
    if (add_to_spoolman) {
        handle_add_to_spoolman();
#if !defined(HELIX_PLATFORM_ESP32) // the K-Touch image has no spool registry
    } else if (!spoolman_set_up() && registry_picker_source() != nullptr) {
        handle_add_to_registry();
#endif
    } else {
        handle_assign_local();
    }
}

void AmsEditOverlay::show_clear_confirm() {
    if (save_in_flight_) {
        return;
    }
    const std::string title =
        fmt::format(fmt::runtime(lv_tr("Clear {}?")), editor_lane_label(slot_index_));
    snprintf(clear_title_buf_, sizeof(clear_title_buf_), "%s", title.c_str());
    lv_subject_set_string(&clear_title_subject_, clear_title_buf_);
    // Pre-checked when the spool ran out (the lane reads empty while still
    // linked) or Spoolman says it is all but gone.
    const int archive_home = lane_spool_archive_home();
    const bool can_archive = archive_home != 0;
    lv_subject_set_int(&clear_can_archive_subject_, archive_home);
    const bool nearly_empty =
        can_archive && (original_info_.status == SlotStatus::EMPTY ||
                        (original_info_.remaining_weight_g >= 0 &&
                         original_info_.remaining_weight_g < spool_assign::kArchiveBelowGrams));
    lv_subject_set_int(&clear_archive_subject_, nearly_empty ? 1 : 0);
    // The confirmation belongs to this session of this lane.
    clear_session_ = session_;
    if (!Modal::show_owned(std::make_unique<ClearLaneModal>(), lv_screen_active())) {
        spdlog::error("[AmsEditOverlay] Failed to show ams_clear_lane_modal");
    }
}

void AmsEditOverlay::handle_clear_cancel() {
    // The button that called this sits in the topmost modal: the confirmation.
    Modal::hide(Modal::get_top(), ModalCloseReason::ButtonPress);
}

void AmsEditOverlay::handle_clear_confirm() {
    handle_clear_cancel();
    // A confirmation left open while the editor closed or moved to another
    // lane answers nothing.
    if (clear_session_ != session_ || completion_fired_) {
        spdlog::info("[AmsEditOverlay] Clear confirmation outlived its session; ignored");
        return;
    }
    clear_session_.reset();
    // Archived only from the box the user saw, and only once the lane let go.
    const int archive_home =
        lv_subject_get_int(&clear_archive_subject_) == 1 ? lane_spool_archive_home() : 0;
    const helix::LinkedSpool held = spool_link_of(original_info_);
    if (!handle_clear_spool()) {
        return;
    }
    if (archive_home == 1) {
        archive_spool(held.spoolman_id);
    } else if (archive_home == 2) {
#if !defined(HELIX_PLATFORM_ESP32)
        archive_registry_spool(held.local_spool_id);
#endif
    }
}

void AmsEditOverlay::archive_spool(int spool_id) {
    spdlog::info("[AmsEditOverlay] Archiving Spoolman spool {}", spool_id);
    nlohmann::json patch;
    patch["archived"] = true;
    api_->spoolman().update_spoolman_spool(
        spool_id, patch, [] {},
        [spool_id](const MoonrakerError& err) {
            spdlog::error("[AmsEditOverlay] Archiving spool {} failed: {}", spool_id, err.message);
            helix::ui::queue_update("AmsEditOverlay::archive_failed", [] {
                ToastManager::instance().show(
                    ToastSeverity::WARNING, lv_tr("Couldn't archive the spool in Spoolman"), 3000);
            });
        });
}

void AmsEditOverlay::handle_different_spool() {
    if (!subjects_initialized_ || save_in_flight_) {
        return;
    }
    begin_fresh_assign();
    set_view(kViewEditor);
    set_mode(kModeAssign);
    update_ui();
    rebuild_option_lists();
    update_summary();
    update_temp_display();
    populate_picker();
}

void AmsEditOverlay::begin_fresh_assign() {
    // Assign Spool describes the spool going in, not the one coming out: the
    // form starts empty, so the list opens on the recent spools. The lane's
    // own settings (tool, backup) are not the spool's and stay.
    SlotInfo fresh;
    fresh.slot_index = working_info_.slot_index;
    fresh.global_index = working_info_.global_index;
    fresh.color_rgb = kAmsDefaultSlotColor;
    fresh.remaining_weight_g = -1.0f;
    fresh.total_weight_g = -1.0f;
    working_info_ = fresh;
    sel_ = selection_from_slot(working_info_);
    selection_moved_ = false;
    reset_color_draft();
    reseed_details_for_spool();
    apply_size_chip(0, spool_assign::kDefaultSpoolGrams, spool_assign::kDefaultSpoolGrams);
}

bool AmsEditOverlay::back_to_edit_spool() {
    // Assign Spool reached from a lane that holds a spool (Different Spool, or
    // a pick-a-spool entry): Back returns to that spool, unchanged.
    if (lv_subject_get_int(&mode_subject_) != kModeAssign ||
        spool_assign::screen_for_lane(original_info_) != spool_assign::LaneScreen::Edit) {
        return false;
    }
    working_info_ = original_info_;
    sel_ = selection_from_slot(working_info_);
    selection_moved_ = false;
    reset_color_draft();
    reseed_details_for_spool();
    lv_subject_set_int(&adding_subject_, 0);
    set_mode(kModeEdit);
    update_ui();
    rebuild_option_lists();
    update_summary();
    update_temp_display();
    populate_detail_fields();
    fetch_linked_spool();
    return true;
}

void AmsEditOverlay::populate_picker() {
    if (!overlay_root_) {
        return;
    }
    picker_search_debounce_.cancel();
    cached_spools_.clear();
    cached_searchables_.clear();
    listed_.clear();
    history_entries_.clear();
    listed_query_.reset();

    if (lv_obj_t* search = find_widget("picker_search")) {
        lv_textarea_set_text(search, "");
    }

    auto* spoolman_subj = lv_xml_get_subject(nullptr, "printer_has_spoolman");
    const bool has_spoolman = spoolman_subj && lv_subject_get_int(spoolman_subj) == 1;
#if !defined(HELIX_PLATFORM_ESP32) // the K-Touch image has no spool registry
    if (!has_spoolman) {
        if (const std::shared_ptr<helix::ISpoolSource> source = registry_picker_source()) {
            populate_picker_from(source);
            return;
        }
    }
#endif
    if (!api_) {
        spools_from_tracker_ = false;
        picker_pending_ = false;
        render_spool_list("");
        return;
    }
    picker_pending_ = true;
    if (!has_spoolman) {
        // Without Spoolman the list is what this printer's lanes have held.
        spools_from_tracker_ = false;
        lv_subject_set_int(&picker_state_subject_, 0);
        auto token = lifetime_.token();
        lane_spool_history::load(
            *api_, [this, token](std::vector<lane_spool_history::Entry> entries) {
                token.defer("AmsEditOverlay::lane_history", [this, entries]() {
                    if (!overlay_root_ || !subjects_initialized_ || spools_from_tracker_) {
                        return;
                    }
                    picker_pending_ = false;
                    cached_spools_.clear();
                    for (const auto& entry : entries) {
                        cached_spools_.push_back(lane_spool_history::as_spool(entry));
                    }
                    history_entries_ = entries;
                    render_spool_list("");
                });
            });
        return;
    }

    spools_from_tracker_ = true;
    lv_subject_set_int(&picker_state_subject_, 0);
    auto token = lifetime_.token();
    api_->spoolman().get_spoolman_spools(
        [this, token](const std::vector<SpoolInfo>& spools) {
            spdlog::debug("[AmsEditOverlay] Spoolman returned {} spools", spools.size());
            token.defer([this, spools]() {
                if (!overlay_root_ || !subjects_initialized_) {
                    return;
                }
                picker_pending_ = false;
                // Spools arrive ordered by most recent activity first
                // (sort_spools_by_recency() in the API layer).
                cached_spools_ = spools;
                history_entries_.clear();
                cached_searchables_.clear();
                cached_searchables_.reserve(cached_spools_.size());
                for (const auto& spool : cached_spools_) {
                    cached_searchables_.push_back(build_searchable_text(spool));
                }
                render_spool_list("");
            });
        },
        [this, token](const MoonrakerError& err) {
            spdlog::warn("[AmsEditOverlay] Spoolman fetch error: {}", err.message);
            token.defer([this]() {
                if (!overlay_root_ || !subjects_initialized_) {
                    return;
                }
                picker_pending_ = false;
                lv_subject_set_int(&picker_state_subject_, 1);
            });
        });
}

#if !defined(HELIX_PLATFORM_ESP32)
std::shared_ptr<helix::ISpoolSource> AmsEditOverlay::registry_picker_source() {
    return helix::spool_tags::spool_source_kind() == helix::SpoolSourceKind::Registry
               ? helix::current_spool_source()
               : nullptr;
}

void AmsEditOverlay::populate_picker_from(const std::shared_ptr<helix::ISpoolSource>& source) {
    spools_from_tracker_ = true;
    picker_pending_ = true;
    lv_subject_set_int(&picker_state_subject_, 0);
    auto token = lifetime_.token();
    // A source may answer from any thread.
    source->list(
        [this, token](helix::SpoolListing listing) {
            token.defer("AmsEditOverlay::source_spools",
                        [this, spools = std::move(listing.spools)]() mutable {
                            if (!overlay_root_ || !subjects_initialized_) {
                                return;
                            }
                            picker_pending_ = false;
                            // Most recently used first, as Spoolman's list comes.
                            sort_spools_by_recency(spools);
                            cached_spools_ = std::move(spools);
                            history_entries_.clear();
                            cached_searchables_.clear();
                            cached_searchables_.reserve(cached_spools_.size());
                            for (const auto& spool : cached_spools_) {
                                cached_searchables_.push_back(build_searchable_text(spool));
                            }
                            render_spool_list("");
                        });
        },
        [this, token](const std::string& message) {
            spdlog::warn("[AmsEditOverlay] Reading the spool list failed: {}", message);
            token.defer("AmsEditOverlay::source_spools_failed", [this]() {
                if (!overlay_root_ || !subjects_initialized_) {
                    return;
                }
                picker_pending_ = false;
                lv_subject_set_int(&picker_state_subject_, 1);
            });
        });
}
#endif

bool AmsEditOverlay::ListedQuery::operator==(const ListedQuery& o) const {
    return query == o.query && filter == o.filter && spool_count == o.spool_count &&
           in_use == o.in_use;
}

std::set<int> AmsEditOverlay::spools_in_other_lanes() const {
    // Spools another lane links are taken. The external spool feeds through no
    // lane, so every lane's spool is taken for it.
    std::set<int> in_use;
    if (AmsBackend* backend = AmsState::instance().get_backend()) {
        const AmsSystemInfo info = backend->get_system_info();
        for (int i = 0; i < info.total_slots; ++i) {
            const SlotInfo* lane = info.get_slot_global(i);
            if (const int key = lane ? spool_assign::spool_key(spool_link_of(*lane)) : 0;
                key != 0 && i != slot_index_) {
                in_use.insert(key);
            }
        }
    }
    return in_use;
}

bool AmsEditOverlay::lane_feeds_print(int lane) const {
    // The rule the lane menu and the clear itself apply: a lane a running job
    // draws from keeps its spool until the job lets go.
    const AmsBackend* backend = AmsState::instance().get_backend();
    return lane >= 0 && backend &&
           helix::ui::clear_spool_blocked_by_print(
               get_printer_state().print_state().get_print_lifecycle(),
               backend->slot_is_actively_loaded(lane));
}

int AmsEditOverlay::lane_holding_spool(const helix::LinkedSpool& link) const {
    const AmsBackend* backend = AmsState::instance().get_backend();
    if (backend == nullptr) {
        return -1;
    }
    const AmsSystemInfo info = backend->get_system_info();
    std::vector<int> keys(static_cast<std::size_t>(std::max(info.total_slots, 0)), 0);
    for (int i = 0; i < info.total_slots; ++i) {
        if (const SlotInfo* lane = info.get_slot_global(i)) {
            keys[static_cast<std::size_t>(i)] = spool_assign::spool_key(spool_link_of(*lane));
        }
    }
    return spool_assign::lane_holding(keys, spool_assign::spool_key(link), slot_index_);
}

void AmsEditOverlay::refresh_spool_list() {
    if (!overlay_root_ || lv_subject_get_int(&mode_subject_) != kModeAssign ||
        lv_subject_get_int(&picker_state_subject_) == 0 ||
        lv_subject_get_int(&picker_state_subject_) == 1) {
        return;
    }
    lv_obj_t* search = find_widget("picker_search");
    const char* text = search ? lv_textarea_get_text(search) : nullptr;
    // Most form taps (a chip, a weight) change nothing the list reads.
    if (listed_query_ &&
        *listed_query_ == ListedQuery{spool_assign::SpoolQuery{}, text ? text : "",
                                      cached_spools_.size(), spools_in_other_lanes()}) {
        return;
    }
    render_spool_list(text ? text : "");
}

void AmsEditOverlay::render_spool_list(const std::string& filter) {
    lv_obj_t* spool_list = helix::ui::find_required(overlay_root_, "picker_spool_list", get_name());
    if (!spool_list) {
        return;
    }

    // Invoked from a token.defer() callback (UpdateQueue batch). Sync
    // lv_obj_clean in that context corrupts LVGL's event linked list (#776).
    helix::ui::safe_clean_children(spool_list);

    // The search narrows by text first; the form then ranks what is left.
    // A search keeps a copy of what it matched; no search reads the cache.
    std::vector<SpoolInfo> found;
    const std::vector<SpoolInfo>* searched = &cached_spools_;
    if (spools_from_tracker_ && !filter.empty()) {
        found = filter_spools(cached_spools_, filter, cached_searchables_);
        searched = &found;
    }
    // The list runs newest-used first; the search narrows it.
    const spool_assign::SpoolQuery query;
    // Ranked in full: the lane's own spool is pinned below before the list
    // is cut to its row budget, however far down its recency puts it.
    const auto ranked = spool_assign::rank_spools(query, *searched, searched->size());
    listed_.clear();
    // Rows index cached_spools_. A search keeps Spoolman spools, found again
    // by id; an unsearched list and the lane history index it already.
    for (const auto& r : ranked) {
        if (!spools_from_tracker_ || searched == &cached_spools_) {
            listed_.push_back(r);
            continue;
        }
        const int id = (*searched)[r.index].id;
        for (size_t i = 0; i < cached_spools_.size(); ++i) {
            if (cached_spools_[i].id == id) {
                listed_.push_back({i, r.match});
                break;
            }
        }
    }

    // The spool this lane holds leads the list, marked Current in place of
    // Use, so Different Spool shows which one is linked (#2095). The search
    // and the form still apply to it.
    const int current_key =
        spools_from_tracker_ ? spool_assign::spool_key(spool_link_of(original_info_)) : 0;
    if (current_key != 0) {
        const auto current =
            std::find_if(listed_.begin(), listed_.end(), [&](const spool_assign::RankedSpool& r) {
                return spool_assign::spool_key(cached_spools_[r.index].link()) == current_key;
            });
        if (current != listed_.end()) {
            std::rotate(listed_.begin(), current, current + 1);
        }
    }
    if (listed_.size() > spool_assign::kMaxListedSpools) {
        listed_.resize(spool_assign::kMaxListedSpools);
    }

    const std::set<int> in_use = spools_in_other_lanes();
    listed_query_ = ListedQuery{query, filter, cached_spools_.size(), in_use};

    const std::string close_format = lv_tr("close: {}");
    const std::string close_color = lv_tr("similar color");
    for (size_t row = 0; row < listed_.size(); ++row) {
        const SpoolInfo& spool = cached_spools_[listed_[row].index];
        const bool close = listed_[row].match.kind == spool_assign::MatchKind::Close;
        const int spool_key = spool.id > 0 ? spool_assign::spool_key(spool.link()) : 0;
        const int held_by =
            spool_key != 0 && in_use.count(spool_key) > 0 ? lane_holding_spool(spool.link()) : -1;
        const bool is_current = current_key != 0 && spool_key == current_key;
        // A spool the print is drawing from stays where it is. A target that takes no
        // spool from its lane leaves it there anyway.
        const bool pinned = held_by >= 0 && takes_spools_from_lanes() && lane_feeds_print(held_by);
        const char* attrs[] = {"hide_close",   close ? "false" : "true",
                               "use_disabled", pinned ? "true" : "false",
                               "is_current",   is_current ? "true" : "false",
                               "hide_current", is_current ? "false" : "true",
                               nullptr};
        lv_obj_t* item =
            static_cast<lv_obj_t*>(lv_xml_create(spool_list, "spool_assign_row", attrs));
        if (!item) {
            continue;
        }
        // DECLARATIVE_OK: per-row payload on a generated collection.
        lv_obj_set_user_data(item, reinterpret_cast<void*>(static_cast<intptr_t>(row)));

        helix::ui::set_row_label_text(item, "row_name", spool.display_name().c_str());
        std::string detail;
        if (spool.id > 0) {
            detail = "#" + std::to_string(spool.id);
        }
        // An unused spool reads "Full"; a used one, what is left.
        if (spool.initial_weight_g > 0 &&
            spool.remaining_weight_g >= spool.initial_weight_g - 0.5) {
            detail += (detail.empty() ? "" : " · ") + std::string(lv_tr("Full"));
        } else if (spool.remaining_weight_g > 0) {
            detail += (detail.empty() ? "" : " · ") +
                      helix::format_spool_remaining(static_cast<float>(spool.remaining_weight_g),
                                                    static_cast<float>(spool.initial_weight_g));
        }
#if !defined(HELIX_PLATFORM_ESP32)
        // spoolman_types.cpp is scoped out of the ESP32 image; rows there
        // carry no age.
        if (const auto used = parse_spool_timestamp(spool.last_used)) {
            const int64_t now = static_cast<int64_t>(std::time(nullptr));
            if (now > *used) {
                detail +=
                    (detail.empty() ? "" : " · ") +
                    display_format::format_relative_time(static_cast<uint64_t>(now - *used) * 1000);
            }
        }
#endif
        if (held_by >= 0) {
            // A spool in another lane says so; Use moves it here.
            detail += (detail.empty() ? "" : " · ") +
                      fmt::format(
                          fmt::runtime(pinned ? lv_tr("in {}, feeding the print") : lv_tr("in {}")),
                          editor_lane_label(held_by));
        }
        helix::ui::set_row_label_text(item, "row_detail", detail.c_str());
        if (close) {
            const std::string text = spool_assign::close_note(listed_[row].match.differs, spool,
                                                              close_format, close_color);
            helix::ui::set_row_label_text(item, "row_close", text.c_str());
        }
        if (lv_obj_t* canvas = lv_obj_find_by_name(item, "row_spool")) {
            const uint32_t rgb = helix::parse_hex_color(spool.color_hex).value_or(0x808080);
            spool_canvas_set_filament(canvas, rgb, spool.multi_color_hexes,
                                      helix::ui::swatch_finish(spool.finish()),
                                      spool.is_translucent());
            const double total = spool.initial_weight_g;
            ui_spool_canvas_set_fill_level(
                canvas, total > 0 ? static_cast<float>(spool.remaining_weight_g / total) : 1.0f);
        }
    }

    const size_t spool_count = cached_spools_.size();
    int state = 2;
    if (spool_count == 0) {
        state = 4;
    } else if (listed_.empty()) {
        state = 3;
    }
    lv_subject_set_int(&picker_state_subject_, state);
}

bool AmsEditOverlay::commit_lane_settings_for_assign() {
    // Assign Spool has no Save of its own: each of its actions writes the
    // lane's settings first, as Edit Spool's Save does, or they would be lost
    // when it closes.
    return commit_lane_settings_for_save();
}

void AmsEditOverlay::handle_row_use(size_t row) {
    if (save_in_flight_ || row >= listed_.size()) {
        return;
    }
    if (!commit_lane_settings_for_assign()) {
        return;
    }
    const size_t index = listed_[row].index;
    const SpoolInfo spool = cached_spools_[index];
    // A spool another lane holds moves: that lane is cleared first, and only
    // a clear that took lets the spool link here, so it never sits in two.
    if (const int from =
            spool.id > 0 && takes_spools_from_lanes() ? lane_holding_spool(spool.link()) : -1;
        from >= 0) {
        spdlog::info("[AmsEditOverlay] Moving spool {} from slot {} to slot {}", spool.id, from,
                     slot_index_);
        if (!clear_slot_spool(from)) {
            return; // refused, and the refusal has said why
        }
    }
    spdlog::info("[AmsEditOverlay] Use spool {} ('{}') for slot {}", spool.id, spool.display_name(),
                 slot_index_);
    if (spool.id > 0) {
        apply_spool_to_slot(working_info_, spool);
    } else {
        // A lane-history spool: describe the lane with it, linked to nothing.
        working_info_.clear_spoolman_link();
        working_info_.material = spool.material;
        working_info_.brand = spool.vendor.empty() ? std::string("Generic") : spool.vendor;
        working_info_.product_name = spool.filament_name;
        working_info_.spool_name.clear();
        if (const auto rgb = helix::parse_hex_color(spool.color_hex)) {
            working_info_.color_rgb = *rgb;
            working_info_.color_name.clear();
            working_info_.multi_color_hexes.clear();
            working_info_.color_mode.clear();
        }
        apply_material_defaults(spool.material);
        // The catalog product it named brings its own temperatures back.
        const std::string catalog_id =
            index < history_entries_.size() ? history_entries_[index].catalog_id : std::string();
        if (const auto* ef =
                (catalog_ && !catalog_id.empty()) ? catalog_->resolve_id(catalog_id) : nullptr) {
            working_info_.nozzle_temp_min = ef->nozzle_min;
            working_info_.nozzle_temp_max = ef->nozzle_max;
            working_info_.nozzle_temp_recommended = ef->nozzle_recommended;
            working_info_.bed_temp = ef->bed_temp;
            working_info_.catalog_id = ef->id;
        }
        working_info_.product_name = spool.filament_name;
        // A spool going in is the size the chips say.
        working_info_.total_weight_g = size_total_g_;
        working_info_.remaining_weight_g = size_remaining_g_;
    }
    commit_and_close();
}

void AmsEditOverlay::apply_catalog_pick(const helix::printer::EffectiveFilament& ef) {
    const std::string family = filament::display_family(ef.type);
    const std::string variant = filament::variant_label(ef.type, family);
    // Re-picking what is already selected is a no-op, like the dropdowns.
    if (family == sel_.family && variant == sel_.variant && ef.brand == sel_.brand &&
        ef.id == sel_.product_id) {
        return;
    }
    sel_.family = family;
    sel_.variant = variant;
    sel_.brand = ef.brand;
    sel_.product_id = ef.id;
    selection_moved_ = true;
    rebuild_option_lists();
    update_summary();
    update_temp_display();
}

void AmsEditOverlay::refresh_spool_tiles() {
    std::vector<spool_assign::FavoriteTile> favorites;
    if (catalog_) {
        for (const std::string& id : helix::filament_favorites::load_favorite_ids()) {
            if (const auto* ef = catalog_->resolve_id(id)) {
                favorites.push_back({ef->brand, ef->name, ef->id});
            }
        }
    }
    spool_tiles_ = spool_assign::spool_tiles(favorites);
    // The pools are file-wide and handed back at teardown; size them here too.
    s_tile_colors.ensure_size(spool_assign::kSpoolTiles);
    s_tile_labels.ensure_size(spool_assign::kSpoolTiles);
    s_tile_favorites.ensure_size(spool_assign::kSpoolTiles);
    for (size_t i = 0; i < spool_tiles_.size(); ++i) {
        s_tile_colors.set_color(i, spool_tiles_[i].rgb);
        s_tile_labels.set_string(i, spool_tiles_[i].label);
        s_tile_favorites.set_int(i, spool_tiles_[i].favorite() ? 1 : 0);
    }
    if (subjects_initialized_) {
        lv_subject_set_int(&has_favorites_subject_, favorites.empty() ? 0 : 1);
    }
}

void AmsEditOverlay::update_star_state() {
    // Only a product the catalog knows can be starred: not Generic, "Other…"
    // or a product named without a catalog id.
    const bool starrable = catalog_ && !sel_.product_id.empty() &&
                           !helix::text_io::equals_ignore_case(sel_.brand, "Generic") &&
                           catalog_->resolve_id(sel_.product_id) != nullptr;
    const int state = !starrable                                                ? 0
                      : helix::filament_favorites::is_favorite(sel_.product_id) ? 2
                                                                                : 1;
    lv_subject_set_int(&star_state_subject_, state);
}

void AmsEditOverlay::handle_star_toggle() {
    if (lv_subject_get_int(&star_state_subject_) == 0) {
        return;
    }
    helix::filament_favorites::toggle_favorite(sel_.product_id);
    // The Brand list's Favorites entry and the spool tiles follow the change.
    rebuild_option_lists();
}

void AmsEditOverlay::handle_spool_tile(size_t slot) {
    if (save_in_flight_ || slot >= spool_tiles_.size()) {
        return;
    }
    const auto& tile = spool_tiles_[slot];
    if (!tile.favorite()) {
        handle_common_spool(tile.common);
        return;
    }
    if (const auto* ef = catalog_ ? catalog_->resolve_id(tile.product_id) : nullptr) {
        apply_catalog_pick(*ef);
    }
}

void AmsEditOverlay::handle_common_spool(size_t index) {
    const auto& common = spool_assign::common_spools();
    if (save_in_flight_ || index >= common.size() || !catalog_) {
        return;
    }
    const auto& pick = common[index];
    SpoolEditSelection picked = apply_family_change(sel_, pick.material, *catalog_);
    picked.brand = "Generic";
    sel_ = picked;
    selection_moved_ = true;
    set_draft_colors({pick.rgb});
    rebuild_option_lists();
    update_summary();
    update_temp_display();
}

void AmsEditOverlay::apply_size_chip(int chip, float remaining_g, float total_g) {
    size_chip_ = chip;
    size_remaining_g_ = remaining_g;
    size_total_g_ = total_g;
    update_summary();
}

void AmsEditOverlay::stage_assign_form() {
    // Assign Spool's form describes the spool going in, the values it rests
    // on included.
    stage_shown_selection();
    stage_pending_color_into_working();
    stage_size_into_working();
}

void AmsEditOverlay::stage_size_into_working() {
    if (lv_subject_get_int(&mode_subject_) != kModeAssign) {
        return;
    }
    working_info_.total_weight_g = size_total_g_;
    working_info_.remaining_weight_g = size_remaining_g_;
}

void AmsEditOverlay::handle_assign_local() {
    if (save_in_flight_ || !commit_lane_settings_for_assign()) {
        return;
    }
    stage_assign_form();
    // The lane leaves whatever tracked spool it held: it now holds one no
    // tracker knows.
    if (has_tracked_spool(working_info_)) {
        working_info_.clear_spoolman_link();
    }
    commit_and_close();
}

void AmsEditOverlay::show_assigned_toast(const SlotInfo& before, const SlotInfo& after,
                                         bool created, bool undoable) {
    const int slot = slot_index_;
    const std::string lane = editor_lane_label(slot);
    const std::string name =
        helix::compose_filament_label(after.brand, after.spool_name, after.material, " ");
    const std::string message = lane + ": " + name;
    std::string base_detail;
    if (created && after.spoolman_id > 0) {
        base_detail =
            fmt::format(fmt::runtime(lv_tr("Added to Spoolman as #{}")), after.spoolman_id);
    }
    // Print Label, where a label printer is set up and the spool is Spoolman's
    // (a new one already printed its label; this is the reprint).
    bool offer_label = false;
    SpoolInfo label;
#if HELIX_HAS_LABEL_PRINTER
    if (after.spoolman_id > 0 && helix::LabelPrinterSettingsManager::instance().is_configured()) {
        offer_label = true;
        label = label_spool();
    }
#endif

    // Everything the toast says is captured here: a new spool's toast waits for
    // its label print, and by then this editor may show another slot.
    auto present = [slot, before, after, undoable, message, base_detail, offer_label, label,
                    target = target_](const std::string& label_note) {
        struct Payload {
            int slot_index = -1;
            SlotInfo before;
            SlotInfo after;
            SpoolInfo label;    ///< the spool Print Label prints
            SpoolTarget target; ///< where a target's Undo goes
            /// AmsState::backend_generation() when the save closed: a backend
            /// change since means the slot index may name another printer's lane.
            uint64_t backend_generation = 0;
        };
        // Each toast gets its own payload: toasts stack, and Undo or Print Label on
        // an older one must act on its own lane. Payloads outlive their toasts (a
        // tap's action runs deferred); the oldest go once more are kept than the
        // toast stack can show.
        static std::deque<std::unique_ptr<Payload>> s_payloads;
        constexpr size_t kKeptPayloads = 8;
        s_payloads.push_back(
            std::make_unique<Payload>(Payload{slot, before, after, label, target}));
        while (s_payloads.size() > kKeptPayloads) {
            s_payloads.pop_front();
        }
        Payload* payload = s_payloads.back().get();
        payload->backend_generation = AmsState::instance().backend_generation();

        std::string detail = base_detail;
        if (!label_note.empty()) {
            detail = detail.empty() ? label_note : detail + "\n" + label_note;
        }

        helix::ToastAction print_label;
#if HELIX_HAS_LABEL_PRINTER
        if (offer_label) {
            print_label = helix::ToastAction{
                lv_tr("Print Label"),
                [](void* user_data) { print_label_for(static_cast<Payload*>(user_data)->label); },
                payload};
        }
#else
        (void)offer_label;
#endif
        const char* detail_text = detail.empty() ? nullptr : detail.c_str();
        // A save that rewrote a Spoolman record cannot be undone from the lane
        // alone: putting the lane back would leave it contradicting its spool.
        if (!undoable) {
            if (print_label.callback) {
                ToastManager::instance().show_with_action(
                    ToastSeverity::SUCCESS, message.c_str(), print_label.text, print_label.callback,
                    print_label.user_data, 6000, nullptr, {}, detail_text);
            } else if (detail_text) {
                ToastManager::instance().show_with_detail(ToastSeverity::SUCCESS, message.c_str(),
                                                          detail_text, 6000);
            } else {
                ToastManager::instance().show(ToastSeverity::SUCCESS, message.c_str(), 6000);
            }
            return;
        }
        ToastManager::instance().show_with_action(
            ToastSeverity::SUCCESS, message.c_str(), lv_tr("Undo"),
            [](void* user_data) {
                const auto* undo = static_cast<Payload*>(user_data);
                AmsBackend* backend = AmsState::instance().get_backend();
                if (undo->slot_index == -1) {
                    return;
                }
                const bool target = undo->slot_index == kSpoolTargetSlot;
                if (undo->slot_index != -2 && !target &&
                    (!backend ||
                     AmsState::instance().backend_generation() != undo->backend_generation)) {
                    ToastManager::instance().show(
                        ToastSeverity::WARNING,
                        lv_tr("Not undone: the printer changed since that save."), 4000);
                    return;
                }
                // Undo puts back what was there only while the lane still holds
                // what this save put in: anything that changed it since wins.
                const SlotInfo now = read_back_slot(undo->slot_index, undo->target, SlotInfo{});
                if (!spool_assign::undo_still_applies(now, undo->after)) {
                    ToastManager::instance().show(
                        ToastSeverity::WARNING,
                        lv_tr("Not undone: the lane changed since that save."), 4000);
                    return;
                }
                spdlog::info("[AmsEditOverlay] Undo assign on slot {}", undo->slot_index);
                if (undo->slot_index == -2) {
                    // The external spool has a commit of its own.
                    AmsState::instance().commit_external_spool_edit(undo->before);
                    return;
                }
                if (target) {
                    if (undo->target.undo) {
                        undo->target.undo();
                    }
                    return;
                }
                const AmsError err = AmsState::instance().commit_slot_edit(
                    undo->slot_index, undo->after, undo->before, SlotEditOrigin::User);
                if (!err.success() && !err.partially_applied) {
                    ToastManager::instance().show(
                        ToastSeverity::WARNING,
                        fmt::format(fmt::runtime(lv_tr("Not undone: {}")), err.user_msg).c_str(),
                        4000);
                }
            },
            payload, 6000, nullptr, print_label, detail_text);
    };

#if HELIX_HAS_LABEL_PRINTER
    // A spool this save created printed its label at once: the one toast
    // reports how that went, after the print answers.
    if (created && new_spool_label_) {
        auto hold = std::exchange(new_spool_label_, nullptr);
        hold->when_settled([present](const helix::LabelOutcomeHold::Outcome& outcome) {
            present(new_spool_label_note(outcome));
        });
        // A printer that is slow to answer (a sleeping Bluetooth one takes
        // ~25 s) must not hold back the save's toast and its Undo: past a short
        // grace the toast shows alone and the label reports on its own.
        if (!hold->settled()) {
            helix::run_after_ms(kNewSpoolLabelGraceMs, [hold, present]() {
                if (hold->stop_waiting([](const helix::LabelOutcomeHold::Outcome& outcome) {
                        label_outcome_toasts(outcome.printed, outcome.error);
                    })) {
                    present({});
                }
            });
        }
        return;
    }
#endif
    present({});
}

void AmsEditOverlay::fetch_recents() {
    // Recents come from Spoolman history: the recency-sorted spool list. One
    // fetch on open; without Spoolman the rows stay in catalog order.
    auto* spoolman_subj = lv_xml_get_subject(nullptr, "printer_has_spoolman");
    if (!spoolman_subj || lv_subject_get_int(spoolman_subj) != 1) {
        return;
    }
    if (!api_) {
        return;
    }
    recents_pending_ = true;
    auto token = lifetime_.token();
    api_->spoolman().get_spoolman_spools(
        [this, token](const std::vector<SpoolInfo>& spools) {
            token.defer([this, spools]() {
                recents_pending_ = false;
                recents_loaded_ = true;
#if !defined(HELIX_PLATFORM_ESP32)
                // spoolman_types.cpp is scoped out of the ESP32 image; the
                // rows there stay in catalog order.
                recent_families_ = recent_material_families(spools);
                recent_brands_ = recent_brands(spools);
#endif
                // cached_spools_ doubles as the picker's warm cache; a later
                // populate_picker() refetches anyway.
                if (lv_subject_get_int(&view_mode_subject_) == kViewEditor) {
                    rebuild_option_lists();
                }
            });
        },
        [this, token](const MoonrakerError& err) {
            spdlog::debug("[AmsEditOverlay] recents fetch skipped: {}", err.message);
            token.defer([this]() { recents_pending_ = false; });
        });
}

void AmsEditOverlay::refresh_tag_state() {
    tag_.reset();
    auto* backend = AmsState::instance().get_backend();
    if (backend && slot_index_ >= 0) {
        tag_ = backend->tag_reading(slot_index_);
        if (!tag_) {
            tag_ = spool_tags::assigned_tag_reading(
                backend->get_slot_info(slot_index_),
                spool_tags::controller().assigned_scan(slot_index_));
        }
    }
    update_tag_reset();
    update_tag_badges();
}

SlotInfo AmsEditOverlay::shown_slot() const {
    // What the form shows right now: the staged selection, the pending
    // colour and the temperature line, over the working copy.
    SlotInfo shown = working_info_;
    if (selection_moved_ && catalog_) {
        shown.material = selected_type(sel_, *catalog_);
        shown.brand = sel_.brand;
        const auto* ef = sel_.product_id.empty() ? nullptr : catalog_->resolve_id(sel_.product_id);
        shown.product_name = ef ? ef->name : std::string();
    }
    if (details_color_set_) {
        shown.color_rgb = details_color_;
        shown.multi_color_hexes.clear();
        shown.color_mode.clear();
    }
    shown.nozzle_temp_min = shown_nozzle_min_;
    shown.nozzle_temp_max = shown_nozzle_max_;
    shown.bed_temp = shown_bed_temp_;
    return shown;
}

void AmsEditOverlay::update_tag_badges() {
    if (!subjects_initialized_) {
        return;
    }
    ams::TagProvenance prov;
    if (tag_) {
        prov = ams::tag_provenance(*tag_, shown_slot());
    }
    using ams::TagField;
    lv_subject_set_int(&tag_badge_visible_subject_, prov.any() ? 1 : 0);
    lv_subject_set_int(&tag_material_subject_, prov.from_tag(TagField::Material) ? 1 : 0);
    lv_subject_set_int(&tag_brand_subject_, prov.from_tag(TagField::Brand) ? 1 : 0);
    lv_subject_set_int(&tag_product_subject_, prov.from_tag(TagField::Product) ? 1 : 0);
    lv_subject_set_int(&tag_color_subject_, prov.from_tag(TagField::Color) ? 1 : 0);
    lv_subject_set_int(
        &tag_temps_subject_,
        (prov.from_tag(TagField::NozzleTemp) || prov.from_tag(TagField::BedTemp)) ? 1 : 0);
}

void AmsEditOverlay::reseed_details_for_spool() {
    // Seed the logistics fields from what we know about the spool
    // working_info_ names (meaningful for managed slots; the section hides
    // otherwise, but seeding is harmless). A managed slot's open path then
    // refreshes these from the server record.
    detail_original_ = SpoolInfo{};
    detail_original_.id = working_info_.spoolman_id;
    detail_original_.filament_id = working_info_.spoolman_filament_id;
    detail_original_.vendor = working_info_.brand;
    detail_original_.material = working_info_.material;
    detail_original_.filament_name = working_info_.spool_name;
    detail_original_.remaining_weight_g = working_info_.remaining_weight_g;
    detail_original_.initial_weight_g = working_info_.total_weight_g;
    detail_original_.spool_weight_g = working_info_.total_weight_g;
    detail_working_ = detail_original_;
    details_spool_id_ = 0;
    logistics_pending_ = false;
}

void AmsEditOverlay::enter_editor() {
    catalog_ = printer::FilamentCatalog::load_full();
    editor_entered_ = true;

    set_view(kViewEditor);
    populate_editor_view();
    refresh_tag_state();
    if (!recents_loaded_ && !recents_pending_) {
        fetch_recents();
    }
    // Linked slots: one fetch refreshes the identity and the More fields.
    if (!linked_fetch_pending_ && details_spool_id_ != working_info_.spoolman_id) {
        fetch_linked_spool();
    }

    spdlog::debug("[AmsEditOverlay] Entered editor view");
}

bool AmsEditOverlay::slot_has_colour(const SlotInfo& info) {
    if (info.color_rgb == kAmsDefaultSlotColor) {
        return false;
    }
    // Black with nothing else known is the empty default some firmware
    // reports, not a colour anyone chose.
    return info.color_rgb != 0 || !info.color_name.empty() || !info.material.empty();
}

std::vector<uint32_t> AmsEditOverlay::color_row_recents(const std::vector<uint32_t>& recents,
                                                        uint32_t current, size_t room) {
    std::vector<uint32_t> out;
    for (uint32_t c : recents) {
        if (out.size() == room) {
            break;
        }
        if (c != current) {
            out.push_back(c);
        }
    }
    return out;
}

size_t AmsEditOverlay::recents_room(int row_width, int fixed_tiles, int chip, int gap, size_t cap,
                                    int rows) {
    if (chip <= 0 || row_width < chip) {
        return 0;
    }
    // n tiles take n chips and n - 1 gaps, on each of @p rows rows.
    const int per_row = (row_width + gap) / (chip + gap);
    return std::min(cap,
                    static_cast<size_t>(std::max(0, per_row * std::max(1, rows) - fixed_tiles)));
}

void AmsEditOverlay::size_color_row() {
    // The row wraps, so its recents are counted from its measured width.
    if (overlay_root_) {
        lv_obj_update_layout(overlay_root_);
        lv_obj_t* row = find_widget("color_row");
        lv_obj_t* tile = find_widget("btn_all_colors");
        const int width = row ? lv_obj_get_content_width(row) : 0;
        // A hidden row or tile measures 0 wide; it keeps what it measured before.
        if (row && tile && width > 0 && lv_obj_get_width(tile) > 0) {
            row_width_ = width;
            row_gap_ = lv_obj_get_style_pad_column(row, LV_PART_MAIN);
            row_chip_ = lv_obj_get_width(tile);
            row_rows_ = color_row_rows(row);
        }
    }
    update_color_row();
}

int AmsEditOverlay::color_row_rows(lv_obj_t* row) const {
    // DECLARATIVE_OK: measured layout. The swatches take the height the page
    // leaves under the row once everything after it is in.
    // The page's child that holds the row; the rows after it share the height.
    lv_obj_t* page = find_widget("filament_page");
    lv_obj_t* holder = row;
    while (holder && lv_obj_get_parent(holder) != page) {
        holder = lv_obj_get_parent(holder);
    }
    if (!page || !holder || row_chip_ <= 0) {
        return 1;
    }
    lv_area_t page_box;
    lv_obj_get_content_coords(page, &page_box);
    const int gap = lv_obj_get_style_pad_row(page, LV_PART_MAIN);
    int below = 0;
    bool after = false;
    for (uint32_t i = 0; i < lv_obj_get_child_count(page); ++i) {
        lv_obj_t* child = lv_obj_get_child(page, static_cast<int32_t>(i));
        if (child == holder) {
            after = true;
        } else if (after && !lv_obj_is_hidden(child)) {
            below += lv_obj_get_height(child) + gap;
        }
    }
    const int pads = lv_obj_get_style_pad_top(row, LV_PART_MAIN) +
                     lv_obj_get_style_pad_bottom(row, LV_PART_MAIN);
    lv_area_t row_box;
    lv_obj_get_coords(row, &row_box);
    // The row's max height caps the lines however tall the page is.
    const int room =
        std::min(page_box.y2 - row_box.y1 - below, lv_obj_get_style_max_height(row, LV_PART_MAIN)) -
        pads;
    return std::max(1, (room + row_gap_) / (row_chip_ + row_gap_));
}

size_t AmsEditOverlay::recent_room() const {
    if (row_width_ <= 0) {
        return 4; // not measured yet: a phone-width row's worth
    }
    // The dots, the recents and the rainbow tile share the lines; "+" lives on
    // the color page.
    const int dots = multi_color_editable() ? shown_colors() : 1;
    const int fixed = dots + 1;
    return recents_room(row_width_, fixed, row_chip_, row_gap_, swatch_cap(), row_rows_);
}

void AmsEditOverlay::populate_editor_view() {
    if (!catalog_) {
        catalog_ = printer::FilamentCatalog::load_full();
    }
    rebuild_option_lists();
    update_summary();
    update_temp_display();
    populate_detail_fields();
    populate_lane_dropdowns();
}

void AmsEditOverlay::repopulate() {
    // The view subject is C++-owned, so it keeps its value across the rebuild
    // and the fresh widgets bind to the right branch on their own. What does
    // not survive is the content each view populates on entry.
    const int view = lv_subject_get_int(&view_mode_subject_);
    switch (view) {
    case kViewEditor:
    default:
        populate_editor_view();
        refresh_tag_state();
        if (lv_subject_get_int(&mode_subject_) == kModeAssign) {
            refresh_spool_list();
        }
        break;
    }
    spdlog::debug("[AmsEditOverlay] Repopulated view {}", view);
}

// Summary / temps / weight

void AmsEditOverlay::update_summary() {
    update_spool_disagreement();
    update_firmware_material_note();

    update_color_row();

    // What is left: a spool going in reads the size it is being given, and an
    // unknown weight reads as a full spool of the lane's size.
    const ShownWeight shown_weight = shown_spool_weight();
    const std::string remaining = fmt::format("{:.0f} g", shown_weight.remaining_g);
    snprintf(remaining_buf_, sizeof(remaining_buf_), "%s", remaining.c_str());
    lv_subject_set_string(&remaining_text_subject_, remaining_buf_);
    const int pct =
        std::max(0, helix::spool_remaining_percent(shown_weight.remaining_g, shown_weight.total_g));
    {
        SlotInfo shown = shown_slot();
        // A spool going in is what the form's resting values say until a pick.
        if (shown.material.empty() && lv_subject_get_int(&adding_subject_) == 1 && catalog_) {
            shown.material = selected_type(sel_, *catalog_);
            shown.brand = sel_.brand;
        }
        // A lane nobody has described is not a generic PLA: it says so.
        const std::string product = shown.material.empty() && shown.brand.empty() &&
                                            shown.product_name.empty() && shown.spool_name.empty()
                                        ? std::string(lv_tr("Not set"))
                                        : product_line_of(shown);
        snprintf(product_line_buf_, sizeof(product_line_buf_), "%s", product.c_str());
        lv_subject_set_string(&product_line_subject_, product_line_buf_);
        const std::string material_line = material_color_line(
            product_line_of(shown, false), shown.material,
            slot_has_colour(shown) ? std::string(color_name_buf_) : std::string());
        snprintf(material_line_buf_, sizeof(material_line_buf_), "%s", material_line.c_str());
        lv_subject_set_string(&material_line_subject_, material_line_buf_);
    }
    if (lv_obj_t* spool = find_widget("edit_spool")) {
        // The spool shows the draft: every color of a multi-color one.
        SlotInfo drawn = working_info_;
        const std::vector<uint32_t> colors = draft_colors();
        drawn.color_rgb = colors.front();
        drawn.multi_color_hexes = colors.size() >= 2 ? join_color_list(colors) : std::string();
        drawn.color_mode = colors.size() >= 2 ? draft_mode() : std::string();
        drawn.translucent = draft_translucent();
        spool_canvas_set_filament(spool, drawn);
        ui_spool_canvas_set_fill_level(spool, static_cast<float>(pct) / 100.0f);
    }

    refresh_lane_strip();
    update_header_and_panel();
    update_tag_badges();
    update_tag_reset();
    refresh_spool_list();
}

void AmsEditOverlay::refresh_lane_strip() {
    if (!subjects_initialized_) {
        return;
    }
    const AmsBackend* backend = AmsState::instance().get_backend();
    int count = 0;
    if (backend && slot_index_ >= 0) {
        count = std::min(static_cast<int>(kMaxLaneChips), backend->get_system_info().total_slots);
    }
    s_lane_colors.ensure_size(kMaxLaneChips);
    s_lane_labels.ensure_size(kMaxLaneChips);
    s_lane_filled.ensure_size(kMaxLaneChips);
    for (int i = 0; i < count; ++i) {
        const SlotInfo lane = backend->get_slot_info(i);
        s_lane_colors.set_color(static_cast<size_t>(i), lane.color_rgb);
        s_lane_filled.set_int(static_cast<size_t>(i), lane_has_filament(lane) ? 1 : 0);
        s_lane_labels.set_string(static_cast<size_t>(i), std::to_string(helix::ui::lane_number(i)));
    }
    if (lv_subject_get_int(&lane_count_subject_) != count) {
        lv_subject_set_int(&lane_count_subject_, count);
    }
    const int selected = count > 0 ? slot_index_ : -1;
    if (lv_subject_get_int(&lane_selected_subject_) != selected) {
        lv_subject_set_int(&lane_selected_subject_, selected);
    }
}

namespace {
/// A product's label under its brand's heading: the catalog names a product with its
/// brand ("Bambu ABS" under Bambu Lab), so a leading whole-word match of the brand, or
/// of its first word, comes off. A name that would end up empty stays whole.
std::string product_label_under(const std::string& name, const std::string& brand) {
    const auto strip_word_prefix = [&](const std::string& prefix) -> std::string {
        if (prefix.empty() || name.size() <= prefix.size() ||
            !helix::text_io::equals_ignore_case(name.substr(0, prefix.size()), prefix) ||
            std::isalnum(static_cast<unsigned char>(name[prefix.size()])) != 0) {
            return {};
        }
        const size_t from = name.find_first_not_of(" -", prefix.size());
        return from == std::string::npos ? std::string() : name.substr(from);
    };
    if (std::string whole = strip_word_prefix(brand); !whole.empty()) {
        return whole;
    }
    if (std::string first = strip_word_prefix(brand.substr(0, brand.find(' '))); !first.empty()) {
        return first;
    }
    return name;
}
} // namespace

void AmsEditOverlay::open_brand_panel() {
    if (!subjects_initialized_) {
        return;
    }
    if (!catalog_) {
        set_page(kPageFilament);
        return;
    }
    // Brands this lane holds, then the printer's other lanes, then those picked
    // recently, then the favorites, come first.
    std::vector<std::string> first;
    const auto note = [&](const std::string& brand) {
        if (brand.empty()) {
            return;
        }
        for (const std::string& seen : first) {
            if (helix::text_io::equals_ignore_case(seen, brand)) {
                return;
            }
        }
        first.push_back(brand);
    };
    const bool lane_described = !working_info_.material.empty() || !working_info_.brand.empty();
    if (lane_described) {
        note(sel_.brand);
    }
    if (const AmsBackend* backend = AmsState::instance().get_backend()) {
        const int lanes = backend->get_system_info().total_slots;
        for (int i = 0; i < lanes; ++i) {
            note(backend->get_slot_info(i).brand);
        }
    }
    for (const std::string& brand : recent_brands_) {
        note(brand);
    }
    for (const std::string& id : helix::filament_favorites::load_favorite_ids()) {
        if (const auto* ef = catalog_->resolve_id(id)) {
            note(ef->brand);
        }
    }
    panel_brands_.clear();
    const std::vector<std::string> all = catalog_->all_brands();
    for (const std::string& brand : first) {
        for (const std::string& known : all) {
            if (helix::text_io::equals_ignore_case(known, brand)) {
                panel_brands_.push_back(known);
                break;
            }
        }
    }
    for (const std::string& known : all) {
        bool listed = false;
        for (const std::string& have : panel_brands_) {
            listed = listed || helix::text_io::equals_ignore_case(have, known);
        }
        if (!listed) {
            panel_brands_.push_back(known);
        }
    }
    s_brand_labels.ensure_size(panel_brands_.size());
    for (size_t i = 0; i < panel_brands_.size(); ++i) {
        s_brand_labels.set_string(i, panel_brands_[i]);
    }
    lv_subject_set_int(&brand_count_subject_, static_cast<int>(panel_brands_.size()));
    panel_undo_.reset();
    brand_panel_confirmed_ = false;
    if (lv_subject_get_int(&save_state_subject_) == kSaveFailed) {
        set_save_state(kSaveIdle);
    }
    panel_brand_ = -1;
    panel_product_ = -1;
    panel_products_.clear();
    lv_subject_set_int(&product_count_subject_, 0);
    lv_subject_set_int(&product_selected_subject_, -1);
    lv_subject_set_int(&brand_selected_subject_, -1);
    lv_subject_set_int(&panel_ready_subject_, 0);
    // An unset lane starts with nothing picked; a described one shows its brand and
    // product marked.
    if (lane_described) {
        const std::string type = selected_type(sel_, *catalog_);
        const std::string name = !working_info_.spool_name.empty() ? working_info_.spool_name
                                                                   : working_info_.product_name;
        for (size_t i = 0; i < panel_brands_.size(); ++i) {
            if (!helix::text_io::equals_ignore_case(panel_brands_[i], sel_.brand)) {
                continue;
            }
            handle_brand_chip(static_cast<int>(i));
            int found = -1;
            for (size_t p = 0; p < panel_products_.size() && found < 0; ++p) {
                const auto& ef = *panel_products_[p];
                if (!sel_.product_id.empty()
                        ? ef.id == sel_.product_id
                        : (!name.empty() && helix::text_io::equals_ignore_case(ef.name, name))) {
                    found = static_cast<int>(p);
                }
            }
            if (found < 0 && sel_.product_id.empty() && name.empty()) {
                // A brand with the material only: its product of that material.
                for (size_t p = 0; p < panel_products_.size() && found < 0; ++p) {
                    if (helix::text_io::equals_ignore_case(panel_products_[p]->type, type)) {
                        found = static_cast<int>(p);
                    }
                }
            }
            if (found >= 0) {
                panel_product_ = found;
                lv_subject_set_int(&product_selected_subject_, found);
                lv_subject_set_int(&panel_ready_subject_, 1);
            }
            break;
        }
    }
    brand_panel_open_ = true;
    helix::ui::get_ams_edit_filament_panel().open(lv_obj_get_parent(overlay_root_));
    scroll_brand_panel_to_pick();
}

void AmsEditOverlay::scroll_brand_panel_to_pick() {
    lv_obj_t* screen = lv_obj_get_screen(overlay_root_);
    const auto bring = [&](const char* column, int index) {
        lv_obj_t* col = screen ? lv_obj_find_by_name(screen, column) : nullptr;
        if (index < 0 || !col) {
            return;
        }
        lv_obj_update_layout(col);
        if (lv_obj_t* row = lv_obj_get_child(col, index)) {
            lv_obj_scroll_to_view(row, LV_ANIM_OFF);
        }
    };
    bring("brand_column", panel_brand_);
    bring("product_column", panel_product_);
}

void AmsEditOverlay::handle_brand_panel_closed() {
    brand_panel_open_ = false;
    if (!brand_panel_confirmed_) {
        drop_brand_panel_pick();
    }
    brand_panel_confirmed_ = false;
}

void AmsEditOverlay::handle_brand_chip(int index) {
    if (index < 0 || index >= static_cast<int>(panel_brands_.size()) || !catalog_) {
        return;
    }
    panel_brand_ = index;
    panel_product_ = -1;
    // Only the products the firmware accepts, as the Filament form lists them.
    const auto allowed = firmware_materials();
    panel_products_.clear();
    for (const auto* ef : catalog_->products_for_brand(panel_brands_[static_cast<size_t>(index)])) {
        if (printer::type_allowed(allowed, ef->type)) {
            panel_products_.push_back(ef);
        }
    }
    // The "Other" row after the products is the brand without a catalog product.
    s_product_labels.ensure_size(panel_products_.size() + 1);
    s_product_details.ensure_size(panel_products_.size() + 1);
    for (size_t i = 0; i < panel_products_.size(); ++i) {
        const auto& ef = *panel_products_[i];
        s_product_labels.set_string(
            i, product_label_under(ef.name, panel_brands_[static_cast<size_t>(index)]));
        s_product_details.set_string(i, ef.type);
    }
    s_product_labels.set_string(panel_products_.size(), lv_tr("Other"));
    s_product_details.set_string(panel_products_.size(), "");
    lv_subject_set_int(&product_count_subject_, static_cast<int>(panel_products_.size()) + 1);
    lv_subject_set_int(&brand_selected_subject_, index);
    lv_subject_set_int(&product_selected_subject_, -1);
    lv_subject_set_int(&panel_ready_subject_, 0);
    spdlog::info("[AmsEditOverlay] Slot {}: brand list pick '{}' ({} products)", slot_index_,
                 panel_brands_[static_cast<size_t>(index)], panel_products_.size());
}

void AmsEditOverlay::handle_product_chip(int index) {
    if (index < 0 || index > static_cast<int>(panel_products_.size()) || panel_brand_ < 0) {
        return;
    }
    panel_product_ = index;
    lv_subject_set_int(&product_selected_subject_, index);
    lv_subject_set_int(&panel_ready_subject_, 1);
    const std::string& brand = panel_brands_[static_cast<size_t>(panel_brand_)];
    if (index < static_cast<int>(panel_products_.size())) {
        const auto& ef = *panel_products_[static_cast<size_t>(index)];
        spdlog::info("[AmsEditOverlay] Slot {}: product list pick brand='{}' product='{}' "
                     "material='{}'",
                     slot_index_, brand, ef.name, ef.type);
    } else {
        spdlog::info("[AmsEditOverlay] Slot {}: product list pick brand='{}' product='Other'",
                     slot_index_, brand);
    }
}

void AmsEditOverlay::confirm_brand_panel() {
    if (panel_brand_ < 0 || panel_product_ < 0 || lv_subject_get_int(&panel_ready_subject_) == 0) {
        return;
    }
    const PanelUndo before{working_info_, sel_, selection_moved_};
    if (!save_in_flight_) {
        set_save_state(kSaveIdle);
    }
    const std::string brand = panel_brands_[static_cast<size_t>(panel_brand_)];
    if (panel_product_ < static_cast<int>(panel_products_.size())) {
        const auto ef = *panel_products_[static_cast<size_t>(panel_product_)];
        spdlog::info("[AmsEditOverlay] Slot {}: Confirm brand='{}' product='{}' material='{}'",
                     slot_index_, ef.brand, ef.name, ef.type);
        apply_catalog_pick(ef);
    } else {
        spdlog::info("[AmsEditOverlay] Slot {}: Confirm brand='{}' product='Other'", slot_index_,
                     brand);
        sel_.brand = brand;
        sel_.product_id.clear();
        selection_moved_ = true;
        if (working_info_.material.empty()) {
            // A brand with no catalog product on a lane with no material: the material is
            // asked for on the Filament form, never assumed.
            brand_awaits_material_ = true;
            brand_panel_confirmed_ = true;
            panel_undo_.reset();
            helix::nav::go_back();
            rebuild_option_lists();
            set_page(kPageFilament);
            return;
        }
        rebuild_option_lists();
        update_summary();
        update_temp_display();
    }
    // A spool still being added has nowhere to go yet: its Assign button saves it.
    if (keeps_editor_open()) {
        commit_live();
    }
    if (lv_subject_get_int(&save_state_subject_) == kSaveFailed) {
        // Refused: the panel stays, with the reason, until the user backs out.
        panel_undo_ = before;
        return;
    }
    panel_undo_.reset();
    brand_panel_confirmed_ = true;
    helix::nav::go_back();
}

void AmsEditOverlay::drop_brand_panel_pick() {
    if (panel_undo_) {
        working_info_ = panel_undo_->working;
        sel_ = panel_undo_->sel;
        selection_moved_ = panel_undo_->selection_moved;
        panel_undo_.reset();
        rebuild_option_lists();
        update_summary();
        update_temp_display();
    }
    if (lv_subject_get_int(&save_state_subject_) == kSaveFailed) {
        set_save_state(kSaveIdle);
    }
}

void AmsEditOverlay::switch_lane(int index) {
    const AmsBackend* backend = AmsState::instance().get_backend();
    if (!subjects_initialized_ || !backend || index < 0 || index == slot_index_ ||
        index >= backend->get_system_info().total_slots) {
        return;
    }
    if (resave_queued_) {
        // The change that waits for the running save has no session to ride once the lane moves.
        spdlog::info("[AmsEditOverlay] Not leaving slot {}: a change is still waiting to save",
                     slot_index_);
        return;
    }
    if (save_pending_for(index)) {
        ToastManager::instance().show(ToastSeverity::INFO, lv_tr("Still saving this spool…"), 2500);
        return;
    }
    // A save still running for the lane left behind finishes from its capture.
    const SlotInfo info = backend->get_slot_info(index);
    spdlog::info("[AmsEditOverlay] Switching from slot {} to slot {}", slot_index_, index);
    slot_index_ = index;
    start_lane_session(info);
    load_lane_settings();
#if HELIX_HAS_AMS_DEVICE_EXTRAS
    update_measured_row(info);
#endif
    open_lane_page(info, false);
    observe_lane();
    update_ui();
}

void AmsEditOverlay::update_header_and_panel() {
    if (!subjects_initialized_) {
        return;
    }
    update_page_title();
}

std::string AmsEditOverlay::temps_line(int nozzle_min, int nozzle_max, int bed_temp) {
    std::string line;
    char buf[32];
    if (nozzle_min > 0 || nozzle_max > 0) {
        helix::ui::temperature::format_temperature_range(nozzle_min, nozzle_max, buf, sizeof(buf));
        line = std::string(lv_tr("Nozzle")) + " " + buf;
    }
    if (bed_temp > 0) {
        helix::ui::temperature::format_temperature_range(bed_temp, bed_temp, buf, sizeof(buf));
        if (!line.empty()) {
            line += " \xC2\xB7 ";
        }
        line += std::string(lv_tr("Bed")) + " " + buf;
    }
    return line;
}

void AmsEditOverlay::update_temp_display() {
    if (!overlay_root_) {
        return;
    }

    // Live per tap: the product's temperatures when a product is selected,
    // else the material database's range for the selected type, else the
    // slot's stored values.
    int nozzle_min = working_info_.nozzle_temp_min;
    int nozzle_max = working_info_.nozzle_temp_max;
    int bed_temp = working_info_.bed_temp;
    const std::string type = catalog_ ? selected_type(sel_, *catalog_) : working_info_.material;
    bool from_catalog = false;
    if (catalog_ && !sel_.product_id.empty()) {
        if (const auto* ef = catalog_->resolve_id(sel_.product_id)) {
            nozzle_min = ef->nozzle_min;
            nozzle_max = ef->nozzle_max;
            bed_temp = ef->bed_temp;
            from_catalog = true;
        }
    }
    // A moved selection names a material the stored temps may not describe
    // (a linked slot carries ITS spool's range), so the database answer wins
    // once the user has picked a family with no product attached.
    // A lane with no material holds no temperatures of its own either: any it
    // still carries belong to the spool that left.
    if (!from_catalog && !type.empty() &&
        (selection_moved_ || working_info_.material.empty() ||
         (nozzle_min == 0 && nozzle_max == 0 && bed_temp == 0))) {
        if (auto mat = filament::find_material(type)) {
            nozzle_min = mat->nozzle_min;
            nozzle_max = mat->nozzle_max;
            bed_temp = mat->bed_temp;
        }
    }

    // A product or lane that gives a nozzle range but no bed temperature borrows the
    // material database's.
    if (bed_temp == 0 && !type.empty()) {
        if (auto mat = filament::find_material(type)) {
            bed_temp = mat->bed_temp;
        }
    }
    snprintf(temp_buf_, sizeof(temp_buf_), "%s",
             temps_line(nozzle_min, nozzle_max, bed_temp).c_str());
    lv_subject_set_string(&temp_text_subject_, temp_buf_);
    update_header_and_panel();
    shown_nozzle_min_ = nozzle_min;
    shown_nozzle_max_ = nozzle_max;
    shown_bed_temp_ = bed_temp;
    update_tag_badges();
}

// Internal Methods

void AmsEditOverlay::update_ui() {
    if (!overlay_root_) {
        return;
    }

    auto* spoolman_subj = lv_xml_get_subject(nullptr, "printer_has_spoolman");
    bool has_spoolman = spoolman_subj && lv_subject_get_int(spoolman_subj) == 1;
    const bool managed = has_spoolman && working_info_.spoolman_id > 0;
    lv_subject_set_int(&is_managed_subject_, managed ? 1 : 0);

#if defined(HELIX_PLATFORM_ESP32)
    const bool scan_ok = false; // no camera on the v1 Core+AMS cut
#else
    const bool scan_ok = has_spoolman;
#endif
    lv_subject_set_int(&scan_enabled_subject_, scan_ok ? 1 : 0);

    // Clear acts on what the slot holds now, not on the edits staged over it.
    // A slot whose link another program owns has no Clear here; the slot menu
    // greys its own with the reason.
    const AmsBackend* clear_backend = AmsState::instance().get_backend();
    const bool clear_refused = slot_index_ == kSpoolTargetSlot ||
                               (slot_index_ >= 0 && clear_backend &&
                                !clear_backend->clear_spool_refusal(slot_index_).empty());
    lv_subject_set_int(
        &clear_visible_subject_,
        AmsContextMenu::should_show_clear_spool(original_info_) && !clear_refused ? 1 : 0);
    // The lane the print draws from cannot be cleared mid-job: Clear greys out
    // with the reason, as the lane menu's does.
    const bool print_blocks = lane_feeds_print(slot_index_);
    lv_subject_set_int(&clear_blocked_subject_, print_blocks ? 1 : 0);
    const std::string hint =
        print_blocks ? helix::ui::clear_spool_blocked_hint(
                           helix::lane_noun_for(*clear_backend, slot_index_), slot_index_)
                     : std::string();
    snprintf(clear_hint_buf_, sizeof(clear_hint_buf_), "%s", hint.c_str());
    lv_subject_set_string(&clear_hint_subject_, clear_hint_buf_);

    // Spool number beside the tracked mark.
    if (managed) {
        snprintf(spoolman_id_buf_, sizeof(spoolman_id_buf_), "#%d", working_info_.spoolman_id);
    } else {
        spoolman_id_buf_[0] = '\0';
    }
    lv_subject_set_string(&spoolman_id_subject_, spoolman_id_buf_);

    update_summary();
    update_temp_display();
}

bool AmsEditOverlay::selection_dirty() const {
    return selection_moved_ || details_color_set_ || multi_set_ ||
           (translucent_set_ && draft_translucent_ != working_info_.translucent);
}

bool AmsEditOverlay::is_dirty() const {
    const bool identity_dirty = working_info_.color_rgb != original_info_.color_rgb ||
                                working_info_.material != original_info_.material ||
                                working_info_.brand != original_info_.brand ||
                                working_info_.translucent != original_info_.translucent ||
                                working_info_.spoolman_id != original_info_.spoolman_id;
    const bool weight_dirty =
        std::abs(working_info_.remaining_weight_g - original_info_.remaining_weight_g) > 0.1f ||
        std::abs(working_info_.total_weight_g - original_info_.total_weight_g) > 0.1f;
    // The More-section fields ride the same save (build_spool_patches), so an
    // edit there alone must light Save and prompt on Back.
    const bool details_dirty = detail_working_.price != detail_original_.price ||
                               detail_working_.location != detail_original_.location ||
                               detail_working_.lot_nr != detail_original_.lot_nr ||
                               detail_working_.comment != detail_original_.comment;
    return identity_dirty || weight_dirty || details_dirty || selection_dirty() ||
           lane_settings_dirty();
}

bool AmsEditOverlay::identity_locked(const SlotInfo& original, const SlotInfo& working,
                                     bool spoolman_available) {
    if (spoolman_available) {
        return false;
    }
    // Only the spool the editor opened on.
    return original.spoolman_id > 0 && working.spoolman_id == original.spoolman_id;
}

// Lane settings: Assigned Tool and Endless Spool backup

void AmsEditOverlay::load_lane_settings() {
    lane_original_ = {};
    backup_candidates_.clear();
    lane_tool_count_ = 0;
    AmsBackend* backend = slot_index_ >= 0 ? AmsState::instance().get_backend() : nullptr;
    bool tool_row = false;
    bool backup_row = false;
    bool backup_editable = false;
    std::string tool_refusal;
    if (backend) {
        const AmsSystemInfo info = backend->get_system_info();
        lane_tool_count_ = info.total_slots;
        backup_candidates_ = lane_settings::backup_candidates(info.present_slots(), slot_index_);
        tool_row = lane_settings::show_tool_row(backend);
        if (tool_row) {
            lane_original_.tool = lane_settings::assigned_tool(*backend, slot_index_);
            tool_refusal =
                lane_settings::tool_row_refusal(*backend, slot_index_, lane_original_.tool);
        }
        const auto caps = backend->get_endless_spool_capabilities();
        backup_row =
            lane_settings::show_backup_row(caps, backend->get_endless_spool_config(), slot_index_);
        if (backup_row) {
            lane_original_.backup = lane_settings::backup_of(*backend, slot_index_);
            backup_editable = caps.editable();
        }
    }
    lane_working_ = lane_original_;
    lv_subject_set_int(&lane_visible_subject_, backend ? 1 : 0);
    lv_subject_set_int(&tool_row_visible_subject_, tool_row ? 1 : 0);
    lv_subject_set_int(&tool_editable_subject_, tool_refusal.empty() ? 1 : 0);
    lv_subject_set_string(&tool_refusal_subject_, tool_refusal.c_str());
    lv_subject_set_int(&backup_row_visible_subject_, backup_row ? 1 : 0);
    lv_subject_set_int(&backup_editable_subject_, backup_editable ? 1 : 0);
    update_lane_line();
}

void AmsEditOverlay::populate_lane_dropdowns() {
    if (lv_obj_t* dd = find_widget("tool_dropdown")) {
        // No backend write unmaps a lane, so None is offered only to a lane
        // that has no tool already.
        tool_none_offered_ = lane_original_.tool < 0;
        lv_dropdown_set_options(
            dd, lane_settings::tool_options(lane_tool_count_, tool_none_offered_).c_str());
        // [None,] T0, T1...
        lv_dropdown_set_selected(dd, static_cast<uint32_t>(std::max(
                                         0, lane_working_.tool + (tool_none_offered_ ? 1 : 0))));
    }
    if (lv_obj_t* dd = find_widget("backup_dropdown")) {
        AmsBackend* backend = AmsState::instance().get_backend();
        lv_dropdown_set_options(
            dd, lane_settings::backup_options(backend ? backend->lane_noun() : active_lane_noun(),
                                              backup_candidates_, slot_index_,
                                              lane_settings::eligibility_of(backend))
                    .c_str());
        // None=0, then each candidate in order.
        const auto it =
            std::find(backup_candidates_.begin(), backup_candidates_.end(), lane_working_.backup);
        const int selected = it == backup_candidates_.end()
                                 ? 0
                                 : 1 + static_cast<int>(it - backup_candidates_.begin());
        lv_dropdown_set_selected(dd, static_cast<uint32_t>(selected));
    }
}

void AmsEditOverlay::handle_tool_selected(int index) {
    lane_working_.tool = index - (tool_none_offered_ ? 1 : 0);
    stage_lane_settings();
}

void AmsEditOverlay::handle_backup_selected(int index) {
    const int backup = index > 0 && index <= static_cast<int>(backup_candidates_.size())
                           ? backup_candidates_[static_cast<size_t>(index - 1)]
                           : -1;
    AmsBackend* backend = AmsState::instance().get_backend();
    if (backend && lane_settings::backup_refused(slot_index_, backup,
                                                 lane_settings::eligibility_of(backend))) {
        lane_settings::notify_backup_refused(*backend, slot_index_, backup);
        populate_lane_dropdowns(); // back to what is staged
        return;
    }
    lane_working_.backup = backup;
    stage_lane_settings();
}

void AmsEditOverlay::stage_lane_settings() {
    // A lone dropdown saves when it changes.
    update_lane_line();
    commit_live_if_dirty();
}

bool AmsEditOverlay::commit_lane_settings_for_save() {
    if (commit_lane_settings()) {
        return true;
    }
    // The refusal has toasted why. The refused field goes back to what the
    // lane holds; the spool's own edits stay staged for the next Save.
    lane_working_ = lane_original_;
    populate_lane_dropdowns();
    update_lane_line();
    report_save_problem(true, is_dirty() ? lv_tr("The lane settings weren't changed, and the spool "
                                                 "wasn't saved. Change the spool again to save it.")
                                         : lv_tr("The lane settings weren't changed."));
    return false;
}

bool AmsEditOverlay::lane_settings_dirty() const {
    return (lane_working_.tool >= 0 && lane_working_.tool != lane_original_.tool) ||
           lane_working_.backup != lane_original_.backup;
}

bool AmsEditOverlay::commit_lane_settings() {
    if (!lane_settings_dirty()) {
        return true;
    }
    AmsBackend* backend = AmsState::instance().get_backend();
    if (!backend) {
        // The lane went with its backend; there is nothing left to write to.
        spdlog::warn("[AmsEditOverlay] No backend for slot {}; lane settings not written",
                     slot_index_);
        return true;
    }
    bool all_written = true;
    if (lane_working_.tool >= 0 && lane_working_.tool != lane_original_.tool) {
        if (lane_settings::commit_assigned_tool(*backend, slot_index_, lane_working_.tool)) {
            lane_original_.tool = lane_working_.tool;
        } else {
            all_written = false;
        }
    }
    if (lane_working_.backup != lane_original_.backup) {
        if (lane_settings::commit_backup(*backend, slot_index_, lane_working_.backup)) {
            lane_original_.backup = lane_working_.backup;
        } else {
            all_written = false;
        }
    }
    return all_written;
}

// Colour staging (shared by the grid, the HSV view and Reset to tag)

uint32_t AmsEditOverlay::pending_color() const {
    return details_color_set_ ? details_color_ : working_info_.color_rgb;
}

std::vector<uint32_t> AmsEditOverlay::split_color_list(const std::string& csv) {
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

std::string AmsEditOverlay::join_color_list(const std::vector<uint32_t>& colors) {
    std::string out;
    for (uint32_t c : colors) {
        out += (out.empty() ? "" : ",") + helix::color_to_hex_string(c);
    }
    return out;
}

std::vector<uint32_t> AmsEditOverlay::draft_colors() const {
    const std::string& csv = multi_set_           ? draft_multi_
                             : details_color_set_ ? std::string()
                                                  : working_info_.multi_color_hexes;
    std::vector<uint32_t> list = split_color_list(csv);
    if (list.size() >= 2) {
        return list;
    }
    return {pending_color()};
}

std::string AmsEditOverlay::draft_mode() const {
    const std::string mode =
        helix::color_mode::normalize(multi_set_ ? draft_mode_ : working_info_.color_mode);
    return mode.empty() ? std::string(helix::color_mode::kGradient) : mode;
}

bool AmsEditOverlay::multi_color_capable() const {
    if (const AmsBackend* backend = AmsState::instance().get_backend();
        backend && backend->stores_multi_color()) {
        return true;
    }
    auto* spoolman = lv_xml_get_subject(nullptr, "printer_has_spoolman");
    return working_info_.spoolman_id > 0 && spoolman && lv_subject_get_int(spoolman) == 1;
}

void AmsEditOverlay::reset_color_draft() {
    details_color_ = working_info_.color_rgb;
    details_color_set_ = false;
    multi_set_ = false;
    draft_multi_.clear();
    draft_mode_.clear();
    translucent_set_ = false;
    draft_translucent_ = false;
    selected_seg_ = 0;
}

void AmsEditOverlay::handle_translucent(bool on) {
    // The tag states the filament's translucency; an edit would never be sent.
    if (lv_subject_get_int(&translucent_locked_subject_) != 0) {
        return;
    }
    translucent_set_ = true;
    draft_translucent_ = on;
    if (color_page_open_) {
        helix::ui::get_color_picker_page().view().set_translucent(on);
    }
    update_summary();
}

void AmsEditOverlay::set_draft_colors(const std::vector<uint32_t>& picked) {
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
    multi_set_ = true;
    details_color_ = colors.front();
    details_color_set_ = true;
    if (colors.size() >= 2) {
        draft_multi_ = join_color_list(colors);
        draft_mode_ = mode;
    } else {
        draft_multi_.clear();
        draft_mode_.clear();
    }
    selected_seg_ = std::clamp(selected_seg_, 0, shown_colors() - 1);
    update_summary();
}

void AmsEditOverlay::commit_result_to_lane(const EditResult& result) {
    if (!result.saved || result.slot_index < 0) {
        return;
    }
    AmsBackend* backend = AmsState::instance().get_backend();
    if (!backend) {
        return;
    }
    // The lane as it is before the commit: its unlink arm (clear the server's active
    // spool) needs the old link.
    const SlotInfo original = backend->get_slot_info(result.slot_index);
    const AmsError err = AmsState::instance().commit_slot_edit(
        result.slot_index, original, result.slot_info, SlotEditOrigin::User);
    // The editor reports the outcome inline.
    if (err.success() || err.partially_applied) {
        offer_edit_follow_up(result.slot_index, original, result.slot_info);
    }
}

void AmsEditOverlay::restore_color_draft() {
    if (!color_snapshot_) {
        return;
    }
    const ColorDraftSnapshot& snap = *color_snapshot_;
    details_color_ = snap.details_color;
    details_color_set_ = snap.details_color_set;
    multi_set_ = snap.multi_set;
    draft_multi_ = snap.multi;
    draft_mode_ = snap.mode;
    selected_seg_ = snap.selected_seg;
    translucent_set_ = snap.translucent_set;
    draft_translucent_ = snap.draft_translucent;
    lv_subject_set_int(&translucent_subject_, snap.translucent);
    lv_subject_set_int(&color_mode_subject_, snap.color_mode);
    update_color_row();
    update_summary();
}

void AmsEditOverlay::apply_color(uint32_t rgb) {
    std::vector<uint32_t> colors = draft_colors();
    if (colors.size() >= 2) {
        if (!multi_color_capable()) {
            // The lane keeps one color: a pick replaces the spool's colors.
            set_draft_colors({rgb});
            return;
        }
        selected_seg_ = std::clamp(selected_seg_, 0, shown_colors() - 1);
        colors[static_cast<size_t>(selected_seg_)] = rgb;
        set_draft_colors(colors);
        return;
    }
    details_color_ = helix::ams::picked_color(rgb);
    details_color_set_ = true;
    update_summary();
}

void AmsEditOverlay::handle_seg_tap(int index) {
    if (index < 0 || index >= (multi_color_editable() ? shown_colors() : 1)) {
        return;
    }
    if (index == selected_seg_) {
        if (!color_page_open_) {
            open_color_page();
        }
        return;
    }
    selected_seg_ = index;
    update_color_row();
    edit_selected_on_color_page();
}

void AmsEditOverlay::handle_seg_hold(int index) {
    std::vector<uint32_t> colors = draft_colors();
    if (!multi_color_editable() || index < 0 || index >= shown_colors()) {
        return;
    }
    colors.erase(colors.begin() + index);
    if (selected_seg_ >= index && selected_seg_ > 0) {
        --selected_seg_;
    }
    set_draft_colors(colors);
}

void AmsEditOverlay::add_color() {
    std::vector<uint32_t> colors = draft_colors();
    if (!multi_color_capable() || colors.size() >= kMaxColors) {
        return;
    }
    // The newest recent the spool does not already show, else white.
    uint32_t next = 0xFFFFFF;
    for (uint32_t c : helix::ColorRecents::list(helix::ColorRecents::Kind::Filament)) {
        if (std::find(colors.begin(), colors.end(), c) == colors.end()) {
            next = c;
            break;
        }
    }
    colors.push_back(next);
    selected_seg_ = static_cast<int>(colors.size()) - 1;
    set_draft_colors(colors);
    if (color_page_open_) {
        edit_selected_on_color_page();
    } else {
        open_color_page();
    }
}

void AmsEditOverlay::edit_selected_on_color_page() {
    // The open color page edits whichever color is selected now.
    if (!color_page_open_) {
        return;
    }
    const std::vector<uint32_t> colors = draft_colors();
    const auto i = static_cast<size_t>(std::clamp(selected_seg_, 0, shown_colors() - 1));
    if (i < colors.size()) {
        helix::ui::get_color_picker_page().view().set_color(colors[i]);
    }
}

void AmsEditOverlay::handle_color_mode(int mode_index) {
    std::vector<uint32_t> colors = draft_colors();
    if (mode_index == kColorModeSingle) {
        // The spool keeps the color being edited.
        if (colors.size() >= 2) {
            const auto keep = static_cast<size_t>(std::clamp(selected_seg_, 0, shown_colors() - 1));
            selected_seg_ = 0;
            set_draft_colors({colors[keep]});
            edit_selected_on_color_page();
        }
        update_color_row();
        return;
    }
    if (!multi_color_capable()) {
        update_color_row();
        return;
    }
    // From Single: a second color to edit, then the mode picked.
    if (colors.size() < 2) {
        add_color();
        colors = draft_colors();
        if (colors.size() < 2) {
            update_color_row();
            return;
        }
    }
    draft_mode_ = std::string(mode_index == kColorModeCoaxial ? helix::color_mode::kCoaxial
                                                              : helix::color_mode::kGradient);
    multi_set_ = true;
    set_draft_colors(colors);
}

#if HELIX_HAS_AMS_DEVICE_EXTRAS
void AmsEditOverlay::update_measured_row(const SlotInfo& info) {
    if (!subjects_initialized_) {
        return;
    }
    lv_subject_set_int(&measured_shown_subject_, info.has_scan() ? 1 : 0);
    measured_rgb_ = info.scanned_color_rgb.value_or(0);
    lv_subject_set_int(&measured_color_subject_, static_cast<int>(measured_rgb_));
    const std::string td = info.scanned_td >= 0.0f
                               ? fmt::format(fmt::runtime(lv_tr("TD {:.1f}")), info.scanned_td)
                               : std::string{};
    lv_subject_set_string(&measured_text_subject_, td.c_str());
}

void AmsEditOverlay::use_measured_color() {
    if (lv_subject_get_int(&measured_shown_subject_) == 0) {
        return;
    }
    set_draft_colors({measured_rgb_});
}
#endif // HELIX_HAS_AMS_DEVICE_EXTRAS

void AmsEditOverlay::handle_recent_color(int index) {
    if (index < 0 || static_cast<size_t>(index) >= color_row_.size()) {
        return;
    }
    apply_color(color_row_[static_cast<size_t>(index)]);
}

void AmsEditOverlay::open_color_page() {
    if (!overlay_root_) {
        return;
    }
    helix::ui::ColorPickerConfig cfg;
    cfg.palette = helix::ColorPalette::Filament;
    cfg.strip = helix::ui::ColorStrip::FilamentRecents;
    // The printer's lane colors lead the strip, in lane order.
    cfg.lead_colors = [] {
        std::vector<uint32_t> lanes;
        if (const AmsBackend* backend = AmsState::instance().get_backend()) {
            const int count = backend->get_system_info().total_slots;
            for (int i = 0; i < count; ++i) {
                const SlotInfo lane = backend->get_slot_info(i);
                if (lane_has_filament(lane) && lane.color_rgb != 0) {
                    lanes.push_back(lane.color_rgb);
                }
            }
        }
        return lanes;
    };
    const std::vector<uint32_t> colors = draft_colors();
    const uint32_t editing = colors[static_cast<size_t>(
        std::clamp(selected_seg_, 0, (multi_color_editable() ? shown_colors() : 1) - 1))];
    // One draft: the page edits the editor's pending color (the selected one
    // of several) live, Back keeps it, and only Save commits it. A lane that
    // can store several colors gets the color options row on the page.
    color_snapshot_ = ColorDraftSnapshot{details_color_,
                                         details_color_set_,
                                         multi_set_,
                                         draft_multi_,
                                         draft_mode_,
                                         selected_seg_,
                                         translucent_set_,
                                         draft_translucent_,
                                         lv_subject_get_int(&translucent_subject_),
                                         lv_subject_get_int(&color_mode_subject_)};
    color_page_confirmed_ = false;
    cfg.confirm = true;
    color_page_open_ = true;
    helix::ui::get_color_picker_page().open(
        lv_obj_get_parent(overlay_root_), editing, cfg,
        [](uint32_t rgb) { get_ams_edit_overlay().apply_color(rgb); },
        [] {
            auto& editor = get_ams_edit_overlay();
            editor.color_page_open_ = false;
            // Back drops the pick; only Confirm keeps it.
            if (editor.color_page_confirmed_) {
                editor.update_color_row();
                editor.commit_live_if_dirty();
            } else {
                editor.restore_color_draft();
            }
            editor.color_snapshot_.reset();
            editor.color_page_confirmed_ = false;
        },
        multi_color_capable() ? "ams_edit_multi_color" : "",
        [](uint32_t rgb) {
            get_ams_edit_overlay().apply_color(rgb);
            get_ams_edit_overlay().color_page_confirmed_ = true;
        });
    // The readout shows the draft as every swatch does, its translucency included.
    helix::ui::get_color_picker_page().view().set_translucent(draft_translucent());
}

void AmsEditOverlay::update_color_row() {
    if (!subjects_initialized_) {
        return;
    }
    const std::vector<uint32_t> colors = draft_colors();
    const bool capable = multi_color_capable();
    // A list the lane cannot store shows read-only (the spool drawing's split)
    // behind one dot, like a single color, and a pick replaces it.
    const bool multi = colors.size() >= 2;
    const bool editable = multi && capable;
    const int dots = editable ? shown_colors() : 1;
    selected_seg_ = std::clamp(selected_seg_, 0, dots - 1);
    const uint32_t current = colors[static_cast<size_t>(selected_seg_)];
    const std::string list = multi ? join_color_list(colors) : std::string();
    lv_subject_set_string(&color_current_multi_subject_, list.c_str());
    const bool color_set = details_color_set_ || slot_has_colour(working_info_);
    const std::string name = !color_set ? std::string()
                             : details_color_set_
                                 ? helix::get_color_name_from_hex(details_color_)
                                 : helix::ams::slot_color_name(working_info_.color_rgb);
    lv_subject_set_string(&color_name_subject_, name.c_str());

    s_seg_colors.ensure_size(kMaxColors);
    for (size_t i = 0; i < static_cast<size_t>(dots); ++i) {
        s_seg_colors.set_color(i, colors[i]);
    }
    const auto set_int = [](helix::Subject& subject, int value) {
        if (lv_subject_get_int(&subject) != value) {
            lv_subject_set_int(&subject, value);
        }
    };
    set_int(seg_count_subject_, dots);
    set_int(seg_selected_subject_, selected_seg_);
    set_int(multi_capable_subject_, capable ? 1 : 0);
    set_int(color_mode_subject_, !editable ? kColorModeSingle
                                 : draft_mode() == helix::color_mode::kCoaxial
                                     ? kColorModeCoaxial
                                     : kColorModeGradient);
    set_int(translucent_subject_, draft_translucent() ? 1 : 0);
    const AmsBackend* backend = AmsState::instance().get_backend();
    set_int(translucent_locked_subject_,
            backend && backend->tag_owns_filament_record(slot_index_) ? 1 : 0);

    // As many recents as size_color_row() measured room for.
    // The newest recents first, then the color page's filament palette to fill
    // what room is left.
    std::vector<uint32_t> offered = helix::ColorRecents::list(helix::ColorRecents::Kind::Filament);
    for (uint32_t c : helix::color_palette(helix::ColorPalette::Filament)) {
        if (std::find(offered.begin(), offered.end(), c) == offered.end()) {
            offered.push_back(c);
        }
    }
    color_row_ = color_row_recents(offered, current, recent_room());
    s_recent_colors.ensure_size(swatch_cap());
    for (size_t i = 0; i < color_row_.size(); ++i) {
        s_recent_colors.set_color(i, color_row_[i]);
    }
    set_int(recent_count_subject_, static_cast<int>(color_row_.size()));
}

void AmsEditOverlay::handle_picker_search(const char* text) {
    if (cached_spools_.empty()) {
        return;
    }
    render_spool_list(text ? text : "");
}

void AmsEditOverlay::handle_reset_to_tag() {
    // Every field the tag states goes back to the tag's values - material,
    // brand, product line, colour, temperatures, total weight - through the
    // shared ams::reset_to_tag(). The editor's staging (selection, pending
    // colour) re-derives from the restored slot, and dirty state follows the
    // working/original diff: a slot that never left the tag's values resets
    // clean, one edited past them resets dirty.
    if (!tag_) {
        return;
    }
    working_info_ = ams::reset_to_tag(working_info_, *tag_);
    identity_reset_ = true;
    sel_ = selection_from_slot(working_info_);
    selection_moved_ = false;
    reset_color_draft();
    rebuild_option_lists();
    update_summary();
    update_temp_display();
    refresh_tag_state();
}

// More section / weight / logistics

AmsEditOverlay::ShownWeight AmsEditOverlay::shown_spool_weight() const {
    // A spool going in reads the size it is being given. An unknown size is a
    // spool of the default size, and an unknown weight a full one: the one
    // answer the summary shows and the steps, the drag bar and the keypad
    // start from.
    const bool assign = subjects_initialized_ && lv_subject_get_int(&mode_subject_) == kModeAssign;
    ShownWeight w;
    w.total_g = assign ? size_total_g_ : working_info_.total_weight_g;
    if (w.total_g <= 0) {
        w.total_g = spool_assign::kDefaultSpoolGrams;
    }
    w.remaining_g = assign ? size_remaining_g_ : working_info_.remaining_weight_g;
    if (w.remaining_g < 0) {
        w.remaining_g = w.total_g;
    }
    return w;
}

void AmsEditOverlay::handle_weight_tap() {
    const float shown = shown_spool_weight().remaining_g;
    ui_keypad_config_t config = {.initial_value = shown,
                                 .min_value = 0,
                                 .max_value = 100000,
                                 .title_label = lv_tr("Remaining weight"),
                                 .unit_label = "g",
                                 .allow_decimal = false,
                                 .allow_negative = false,
                                 .callback =
                                     [](float value, void* user_data) {
                                         static_cast<AmsEditOverlay*>(user_data)->apply_weight(
                                             value);
                                     },
                                 .user_data = this};
    // A spool's usual remaining weights: one tap sets one.
    config.presets = {250.0f, 500.0f, 750.0f, 1000.0f};
    ui_keypad_show(&config);
}

void AmsEditOverlay::apply_weight(float grams) {
    stage_weight(grams);
    if (lv_subject_get_int(&mode_subject_) == kModeEdit) {
        commit_live();
    }
}

void AmsEditOverlay::stage_weight(float grams) {
    // What is left of a spool of the size the summary shows, never less than
    // what is left.
    const float total = std::max(grams, shown_spool_weight().total_g);
    if (lv_subject_get_int(&mode_subject_) == kModeAssign) {
        apply_size_chip(spool_assign::kPartialChip, grams, total);
        return;
    }
    working_info_.remaining_weight_g = grams;
    if (working_info_.total_weight_g <= 0) {
        working_info_.total_weight_g = total;
    }
    update_summary();
}

void AmsEditOverlay::populate_detail_fields() {
    // Negative values are the "unknown" sentinel — render blank rather than a
    // literal "-1" (and a blank field can't trip the negative-value Save
    // validation on an untouched, weight-unknown untracked slot).
    const std::string price = format_spool_price(detail_working_.price);
    const struct {
        const char* widget;
        std::string value;
    } fields[] = {
        {"detail_field_price", price},
        {"detail_field_location", detail_working_.location},
        {"detail_field_lot_nr", detail_working_.lot_nr},
        {"detail_field_comment", detail_working_.comment},
    };
    for (const auto& f : fields) {
        lv_obj_t* w = find_widget(f.widget);
        if (w) {
            lv_textarea_set_text(w, f.value.c_str());
        }
    }
}

void AmsEditOverlay::read_detail_fields() {
    auto text_of = [this](const char* name) -> std::string {
        lv_obj_t* w = find_widget(name);
        const char* t = w ? lv_textarea_get_text(w) : nullptr;
        return t ? t : "";
    };
    // The field shows the price at two decimals; text that still reads as the
    // stored price keeps it exactly, so an untouched open is not an edit.
    std::string s = text_of("detail_field_price");
    if (s == format_spool_price(detail_original_.price)) {
        detail_working_.price = detail_original_.price;
    } else {
        detail_working_.price = s.empty() ? 0 : std::atof(s.c_str());
    }
    detail_working_.location = text_of("detail_field_location");
    detail_working_.lot_nr = text_of("detail_field_lot_nr");
    detail_working_.comment = text_of("detail_field_comment");
}

// Scan QR / label printing

void AmsEditOverlay::handle_scan_qr() {
#if !defined(HELIX_PLATFORM_ESP32)
    if (save_in_flight_) {
        return;
    }
    spdlog::info("[AmsEditOverlay] Scan QR requested for slot {}", slot_index_);

    // The scanner overlay pushes ON TOP of the editor. Our on_deactivate
    // treats that as "covered": session state and the view subject survive.
    auto& scanner = helix::ui::get_qr_scanner_overlay();
    scanner.show(
        lv_screen_active(), slot_index_,
        [](const SpoolInfo& spool) {
            // Scanner result arrives outside our activation — marshal via the
            // queue and re-validate on the singleton, which lives for the
            // process. No direct backend write: the editor repopulates and the
            // user confirms with Save.
            helix::ui::queue_update("AmsEditOverlay::handle_scan_qr", [spool]() {
                auto& editor = get_ams_edit_overlay();
                if (!editor.get_root()) {
                    return;
                }
                editor.apply_scanned_spool(spool);
                NOTIFY_INFO("{}", fmt::format(fmt::runtime(lv_tr("{} {} scanned")), spool.vendor,
                                              spool.material));
            });
        },
        []() { spdlog::debug("[AmsEditOverlay] QR scan cancelled - editor resumes"); });
#endif
}

#if HELIX_HAS_LABEL_PRINTER
void AmsEditOverlay::handle_print_label() {
    print_label_for(label_spool());
}

SpoolInfo AmsEditOverlay::label_spool() const {
    SpoolInfo spool_info;
    bool found = false;
    for (const auto& spool : cached_spools_) {
        if (spool.id == working_info_.spoolman_id) {
            spool_info = spool;
            found = true;
            break;
        }
    }

    if (!found) {
        spool_info.id = working_info_.spoolman_id;
        spool_info.vendor = working_info_.brand;
        spool_info.material = working_info_.material;
        spool_info.filament_name = working_info_.spool_name;
        spool_info.remaining_weight_g = working_info_.remaining_weight_g;
        spool_info.initial_weight_g = working_info_.total_weight_g;
    }
    return spool_info;
}

void AmsEditOverlay::print_label_for(const SpoolInfo& spool_info) {
    auto& settings = helix::LabelPrinterSettingsManager::instance();
    if (!settings.is_configured()) {
        ToastManager::instance().show(ToastSeverity::INFO,
                                      lv_tr("Set up your label printer in Settings"), 3000);
        return;
    }

    if (!helix::maybe_show_ipp_print_modal(spool_info, label_outcome_toasts)) {
        ToastManager::instance().show(ToastSeverity::INFO, helix::printing_label_message().c_str(),
                                      2000);
        helix::print_spool_label(spool_info, label_outcome_toasts);
    }
}

void AmsEditOverlay::label_outcome_toasts(bool success, const std::string& error) {
    if (success) {
        ToastManager::instance().show(ToastSeverity::SUCCESS, lv_tr("Label printed"), 2000);
    } else {
        spdlog::error("[AmsEditOverlay] Print failed: {}", error);
        ToastManager::instance().show(ToastSeverity::ERROR,
                                      helix::friendly_label_printer_error(error).c_str(), 5000);
    }
}

std::string AmsEditOverlay::new_spool_label_note(const helix::LabelOutcomeHold::Outcome& outcome) {
    if (outcome.printed) {
        return lv_tr("Label printed");
    }
    spdlog::error("[AmsEditOverlay] New spool's label failed: {}", outcome.error);
    return fmt::format(fmt::runtime(lv_tr("The label didn't print: {}")),
                       helix::friendly_label_printer_error(outcome.error));
}

void AmsEditOverlay::print_new_spool_label() {
    const SpoolInfo spool_info = label_spool();
    // An IPP printer asks for copies and size first: that dialog is the user's
    // own print, and it reports its own outcome.
    if (helix::maybe_show_ipp_print_modal(spool_info, label_outcome_toasts)) {
        return;
    }
    release_new_spool_label();
    auto hold = std::make_shared<helix::LabelOutcomeHold>();
    new_spool_label_ = hold;
    helix::print_spool_label(spool_info, [hold](bool success, const std::string& error) {
        hold->settle(success, error);
    });
}

void AmsEditOverlay::release_new_spool_label() {
    // No closing toast will carry this print's outcome: it reports on its own.
    if (auto hold = std::exchange(new_spool_label_, nullptr)) {
        hold->when_settled([](const helix::LabelOutcomeHold::Outcome& outcome) {
            label_outcome_toasts(outcome.printed, outcome.error);
        });
    }
}
#endif

// Save Orchestration

void AmsEditOverlay::apply_material_defaults(const std::string& material) {
    // No product: temperatures follow the material's database range.
    working_info_.nozzle_temp_recommended = 0;
    working_info_.catalog_id.clear();
    working_info_.product_name.clear();
    if (auto mat = filament::find_material(material)) {
        working_info_.nozzle_temp_min = mat->nozzle_min;
        working_info_.nozzle_temp_max = mat->nozzle_max;
        working_info_.bed_temp = mat->bed_temp;
    }
}

void AmsEditOverlay::stage_shown_selection() {
    // An unlinked lane with no material shows the form's default type, so a
    // lane saved with only a color picked is a spool of the material the
    // dropdown shows. A linked lane's material is its spool's.
    if (working_info_.material.empty() && !has_tracked_spool(working_info_)) {
        selection_moved_ = true;
    }
    stage_selection_into_working();
}

void AmsEditOverlay::stage_selection_into_working() {
    if (!selection_moved_ || !catalog_) {
        return;
    }
    const std::string type = selected_type(sel_, *catalog_);
    working_info_.material = type;
    working_info_.brand = helix::text_io::equals_ignore_case(sel_.brand, "Generic")
                              ? std::string("Generic")
                              : sel_.brand;
    if (!sel_.product_id.empty()) {
        if (const auto* ef = catalog_->resolve_id(sel_.product_id)) {
            working_info_.nozzle_temp_min = ef->nozzle_min;
            working_info_.nozzle_temp_max = ef->nozzle_max;
            working_info_.nozzle_temp_recommended = ef->nozzle_recommended;
            working_info_.bed_temp = ef->bed_temp;
            working_info_.catalog_id = ef->id;
            working_info_.product_name = ef->name;
            // A Spoolman name describes the spool the old identity named.
            helix::ams::drop_stale_spool_name(original_info_, working_info_);
            return;
        }
    }
    apply_material_defaults(type);
    helix::ams::drop_stale_spool_name(original_info_, working_info_);
}

void AmsEditOverlay::fire_completion(bool saved) {
    if (completion_fired_) {
        return;
    }
    completion_fired_ = true;
    spdlog::info("[AmsEditOverlay] fire_completion saved={} slot={} spoolman_id={} material={}",
                 saved, slot_index_, working_info_.spoolman_id, working_info_.material);
    if (completion_callback_) {
        EditResult result;
        result.saved = saved;
        result.slot_index = slot_index_;
        result.slot_info = working_info_;
        completion_callback_(result);
    }
}

void AmsEditOverlay::close_editor(bool saved) {
    // Guarded like fire_completion: a second close (prompt double-tap, close
    // callback racing the Save path) must not pop whatever screen opened
    // after us.
    if (completion_fired_) {
        return;
    }
    fire_completion(saved);
    helix::nav::go_back();
}

// Event Handlers

bool AmsEditOverlay::handle_clear_spool() {
    // A target is no lane: its owner clears it, never the backend.
    if (save_in_flight_ || slot_index_ == kSpoolTargetSlot) {
        return false;
    }
    // The lane menus' Clear, so a slot clears the same way from either place. It
    // needs no Spoolman: the slot's record is ours. The clear is the commit, so
    // the caller is told nothing saved. A refused clear (the print draws from
    // the lane, the backend says no) has said why and changes nothing here.
    spdlog::info("[AmsEditOverlay] Clear spool for slot {}", slot_index_);
    if (!clear_slot_spool(slot_index_)) {
        return false;
    }
    // The lane opens on its empty page, remembering the spool that came out.
    last_held_ = original_info_;
    SlotInfo cleared;
    cleared.slot_index = original_info_.slot_index;
    cleared.global_index = original_info_.global_index;
    cleared.status = original_info_.status;
    cleared.color_rgb = kAmsDefaultSlotColor;
    cleared.mapped_tool = original_info_.mapped_tool;
    original_info_ = cleared;
    working_info_ = cleared;
    sel_ = selection_from_slot(working_info_);
    selection_moved_ = false;
    reset_color_draft();
    reseed_details_for_spool();
    set_mode(kModeAssign);
    lv_subject_set_int(&adding_subject_, 0);
    list_return_page_ = kPageEmpty;
    update_ui();
    update_empty_page();
    set_page(kPageEmpty);
    return true;
}

int AmsEditOverlay::lane_spool_archive_home() const {
    // The spool the lane holds now, and the tracker to archive it in.
    if (original_info_.spoolman_id > 0 && spoolman_set_up()) {
        return 1;
    }
#if !defined(HELIX_PLATFORM_ESP32) // the K-Touch image has no spool registry
    if (spool_link_of(original_info_).local_spool_id > 0 && registry_picker_source() != nullptr) {
        return 2;
    }
#endif
    return 0;
}

#if !defined(HELIX_PLATFORM_ESP32)
void AmsEditOverlay::archive_registry_spool(int spool_id) {
    const std::shared_ptr<helix::ISpoolSource> source = registry_picker_source();
    if (source == nullptr) {
        return;
    }
    spdlog::info("[AmsEditOverlay] Archiving registry spool {}", spool_id);
    source->archive(
        spool_id, [] {},
        [](const std::string& message) {
            spdlog::error("[AmsEditOverlay] Archiving the registry spool failed: {}", message);
            helix::ui::queue_update("AmsEditOverlay::archive_failed", [] {
                ToastManager::instance().show(ToastSeverity::WARNING,
                                              lv_tr("Couldn't archive the spool"), 3000);
            });
        });
}
#endif

void AmsEditOverlay::handle_reapply_linked_spool() {
    if (save_in_flight_ || !lane_contradicts_linked_spool()) {
        return;
    }
    remember_form_for_note_action();
    const SpoolInfo& spool = detail_original_;
    spdlog::info("[AmsEditOverlay] Re-applying spool {} to slot {}", spool.id, slot_index_);
    // The lane's catalog product and its temperatures survive only a fix that keeps
    // both the material and the vendor, such as a colour-only one.
    const bool material_differs =
        !spool.material.empty() &&
        !helix::text_io::equals_ignore_case(spool.material, working_info_.material);
    const bool vendor_differs = !spool.vendor.empty() && !helix::text_io::equals_ignore_case(
                                                             spool.vendor, working_info_.brand);
    if (material_differs) {
        working_info_.material = spool.material;
    }
    if (!spool.vendor.empty()) {
        working_info_.brand = spool.vendor;
    }
    if (material_differs || vendor_differs) {
        apply_material_defaults(working_info_.material);
    }
    working_info_.spool_name = spool.filament_name;
    uint32_t rgb = 0;
    if (!spool.color_hex.empty() && helix::parse_hex_color(spool.color_hex.c_str(), rgb)) {
        working_info_.color_rgb = rgb;
        working_info_.color_name.clear();
        working_info_.multi_color_hexes.clear();
        working_info_.color_mode.clear();
    }
    sel_ = selection_from_slot(working_info_);
    selection_moved_ = false;
    reset_color_draft();
    handle_save();
}

void AmsEditOverlay::handle_unlink_disagreeing_spool() {
    if (save_in_flight_ || !lane_contradicts_linked_spool()) {
        return;
    }
    spdlog::info("[AmsEditOverlay] Unlinking disagreeing spool {} from slot {}",
                 working_info_.spoolman_id, slot_index_);
    remember_form_for_note_action();
    stage_selection_into_working();
    stage_pending_color_into_working();
    working_info_.unlink_as_different_filament(original_info_);
    handle_save();
}

void AmsEditOverlay::handle_back() {
    int view = lv_subject_get_int(&view_mode_subject_);
    switch (lv_subject_get_int(&page_subject_)) {
    case kPageLane:
        set_page(kPageSummary);
        return;
    case kPageFilament:
        set_page(kPageSummary);
        // A brand waiting for its material has nothing to write yet.
        if (!brand_awaits_material_) {
            commit_live_if_dirty();
        }
        return;
    case kPageDetails:
        // Back leaves the whole Filament form: what was changed saves now.
        set_page(kPageSummary);
        commit_live_if_dirty();
        return;
    case kPageList:
        if (list_return_page_ == kPageSummary && held_form_) {
            restore_form(*held_form_);
            held_form_.reset();
            update_ui();
            rebuild_option_lists();
            update_temp_display();
            set_page(kPageSummary);
            return;
        }
        if (list_return_page_ == kPageSummary && back_to_edit_spool()) {
            set_page(kPageSummary);
            return;
        }
        if (list_return_page_ != kPageList) {
            set_page(list_return_page_);
            return;
        }
        break;
    case kPageSummary:
        // A spool going into an empty lane, unsaved: back to the empty page.
        if (lv_subject_get_int(&mode_subject_) == kModeAssign &&
            spool_assign::screen_for_lane(original_info_) != spool_assign::LaneScreen::Edit) {
            working_info_ = original_info_;
            sel_ = selection_from_slot(working_info_);
            selection_moved_ = false;
            reset_color_draft();
            update_summary();
            lv_subject_set_int(&adding_subject_, 0);
            set_page(kPageEmpty);
            return;
        }
        break;
    default:
        break;
    }
    switch (view) {
    case kViewEditor:
    default:
        if (back_to_edit_spool()) {
            return;
        }
        if (save_in_flight_) {
            return; // a change is still on its way to the printer
        }
        spdlog::debug("[AmsEditOverlay] Back on editor - cancelling");
        working_info_ = original_info_;
        close_editor(false);
        break;
    }
}

bool AmsEditOverlay::should_create_new_spool(const SlotInfo& working_info, bool add_requested) {
    return add_requested && working_info.spoolman_id == 0 &&
           helix::SpoolmanSlotSaver::is_filament_complete(working_info);
}

AmsEditOverlay::SpoolContradiction
AmsEditOverlay::contradiction_with_spool(const SlotInfo& lane, const SpoolInfo& spool) {
    SpoolContradiction result;
    result.material = !lane.material.empty() && !spool.material.empty() &&
                      !helix::FilamentMapper::materials_match(lane.material, spool.material);
    uint32_t spool_rgb = 0;
    if (helix::ams::is_declarable_color(lane.color_rgb) && !spool.color_hex.empty() &&
        helix::parse_hex_color(spool.color_hex.c_str(), spool_rgb)) {
        result.color = !helix::FilamentMapper::colors_match(lane.color_rgb, spool_rgb);
    }
    return result;
}

bool AmsEditOverlay::lane_contradicts_linked_spool() const {
    if (working_info_.spoolman_id <= 0 || working_info_.spoolman_id != original_info_.spoolman_id ||
        details_spool_id_ != working_info_.spoolman_id) {
        return false;
    }
    const AmsBackend* backend = AmsState::instance().get_backend();
    return backend && backend->firmware_owns_lane_identity() &&
           contradiction_with_spool(original_info_, detail_original_).any();
}

AmsEditOverlay::SpoolmanView AmsEditOverlay::spoolman_view() const {
    SpoolmanView view{original_info_, working_info_};
    if (!lane_contradicts_linked_spool()) {
        return view;
    }
    const SpoolInfo& spool = detail_original_;
    if (!spool.material.empty()) {
        view.base.material = spool.material;
    }
    if (!spool.vendor.empty()) {
        view.base.brand = spool.vendor;
    }
    uint32_t rgb = 0;
    if (!spool.color_hex.empty() && helix::parse_hex_color(spool.color_hex.c_str(), rgb)) {
        view.base.color_rgb = rgb;
    }
    if (working_info_.material == original_info_.material) {
        view.target.material = view.base.material;
    }
    if (working_info_.brand == original_info_.brand) {
        view.target.brand = view.base.brand;
    }
    if (working_info_.color_rgb == original_info_.color_rgb) {
        view.target.color_rgb = view.base.color_rgb;
    }
    view.base.catalog_id = view.target.catalog_id;
    view.base.product_name = view.target.product_name;
    return view;
}

AmsEditOverlay::FormSnapshot AmsEditOverlay::capture_form() const {
    return FormSnapshot{working_info_,
                        sel_,
                        selection_moved_,
                        details_color_,
                        details_color_set_,
                        multi_set_,
                        draft_multi_,
                        draft_mode_,
                        lv_subject_get_int(&mode_subject_),
                        lv_subject_get_int(&adding_subject_),
                        size_chip_,
                        size_remaining_g_,
                        size_total_g_};
}

void AmsEditOverlay::restore_form(const FormSnapshot& form) {
    working_info_ = form.working;
    sel_ = form.selection;
    selection_moved_ = form.selection_moved;
    details_color_ = form.details_color;
    details_color_set_ = form.details_color_set;
    multi_set_ = form.multi_set;
    draft_multi_ = form.draft_multi;
    draft_mode_ = form.draft_mode;
    size_chip_ = form.size_chip;
    size_remaining_g_ = form.size_remaining_g;
    size_total_g_ = form.size_total_g;
    lv_subject_set_int(&adding_subject_, form.adding);
    set_mode(form.mode);
}

void AmsEditOverlay::remember_form_for_note_action() {
    note_action_form_ = capture_form();
}

void AmsEditOverlay::restore_form_after_note_action() {
    if (!note_action_form_) {
        return;
    }
    restore_form(*note_action_form_);
    note_action_form_.reset();
    if (editor_entered_) {
        rebuild_option_lists();
        update_summary();
        update_temp_display();
    }
}

void AmsEditOverlay::update_spool_disagreement() {
    if (!subjects_initialized_) {
        return;
    }
    const bool disagrees = lane_contradicts_linked_spool();
    if (disagrees) {
        const SpoolContradiction differs =
            contradiction_with_spool(original_info_, detail_original_);
        std::string stated;
        if (differs.material) {
            stated = detail_original_.material;
        }
        uint32_t rgb = 0;
        if (differs.color && helix::parse_hex_color(detail_original_.color_hex.c_str(), rgb)) {
            const std::string color = helix::get_color_name_from_hex(rgb);
            stated += stated.empty() ? color : ", " + color;
        }
        // What the spool says leads, so a narrow line cuts the words after it.
        const std::string note = fmt::format(fmt::runtime(lv_tr("{} on the linked spool")), stated);
        snprintf(spool_disagreement_buf_, sizeof(spool_disagreement_buf_), "%s", note.c_str());
        lv_subject_set_string(&spool_disagreement_text_subject_, spool_disagreement_buf_);
    }
    lv_subject_set_int(&spool_disagrees_subject_, disagrees ? 1 : 0);
}

void AmsEditOverlay::update_firmware_material_note() {
    if (!subjects_initialized_) {
        return;
    }
    const AmsBackend* backend = AmsState::instance().get_backend();
    const auto* codes = backend ? backend->as<helix::ISlotMaterialCodes>() : nullptr;
    const bool lacks =
        codes && slot_index_ >= 0 && codes->firmware_lacks_slot_material(slot_index_);
    lv_subject_set_int(&firmware_lacks_material_subject_, lacks ? 1 : 0);
}

bool AmsEditOverlay::needs_identity_confirmation(const SlotInfo& original, const SlotInfo& edited) {
    if (!has_tracked_spool(edited)) {
        return false; // nothing linked to clobber
    }
    if (spool_link_of(edited) != spool_link_of(original)) {
        return false; // a relink is not an edit of the linked spool
    }
    auto changes = helix::SpoolmanSlotSaver::detect_changes(original, edited);
    if (!changes.any()) {
        return false;
    }
    return is_material_identity_change(original, edited);
}

void AmsEditOverlay::stage_pending_color_into_working() {
    if (translucent_set_) {
        working_info_.translucent = draft_translucent_;
    }
    if (multi_set_) {
        std::vector<uint32_t> list = split_color_list(draft_multi_);
        if (list.size() >= 2) {
            for (uint32_t& c : list) {
                c = helix::ams::picked_color(c);
            }
            working_info_.color_rgb = list.front();
            working_info_.color_name.clear();
            working_info_.multi_color_hexes = join_color_list(list);
            working_info_.color_mode = draft_mode();
            return;
        }
    }
    if (!details_color_set_)
        return;
    working_info_.color_rgb = details_color_;
    // The hex is the colour. A stored name would describe the previous one,
    // and every label that wants words computes them from the hex.
    working_info_.color_name.clear();
    working_info_.multi_color_hexes.clear();
    working_info_.color_mode.clear();
}

void AmsEditOverlay::handle_add_to_spoolman() {
    // Add to Spoolman & Assign: create a Spoolman spool from what the form
    // describes and link the lane to it. Stages the selection first so the
    // created spool carries the dropdowns' identity, not the pre-edit one.
    if (save_in_flight_) {
        return;
    }
    stage_assign_form();
    const helix::MissingFilamentFields missing =
        helix::SpoolmanSlotSaver::missing_filament_fields(working_info_);
    if (missing.any()) {
        report_save_problem(true, missing_filament_message(missing));
        return;
    }
    if (!commit_lane_settings_for_assign()) {
        return;
    }
    do_spoolman_save(helix::SpoolmanSlotSaver::LinkIntent::CreateAndRebind);
}

#if !defined(HELIX_PLATFORM_ESP32)
void AmsEditOverlay::handle_add_to_registry() {
    // Add & Assign without Spoolman: make a spool in the printer's registry from what the form
    // describes and link the lane to it. The form's selection is staged first so the spool
    // carries the dropdowns' identity, not the pre-edit one.
    if (save_in_flight_) {
        return;
    }
    stage_assign_form();
    if (working_info_.material.empty()) {
        report_save_problem(true, lv_tr("A spool needs a material."));
        return;
    }
    if (!helix::ams::is_declarable_color(working_info_.color_rgb)) {
        report_save_problem(true, lv_tr("A spool needs a color."));
        return;
    }
    if (!commit_lane_settings_for_assign()) {
        return;
    }
    run_registry_create(capture_save());
}

void AmsEditOverlay::run_registry_create(const SaveCapture& cap) {
    const std::shared_ptr<helix::ISpoolSource> source = registry_picker_source();
    if (source == nullptr || !source->caps().create) {
        report_save_problem(save_is_live(cap), lv_tr("Couldn't add the spool."));
        return;
    }
    const SpoolInfo draft = spool_assign::spool_drafted_from_lane(cap.saving);
    auto token = object_lifetime_.token();
    if (cap.session == session_) {
        save_in_flight_ = true;
        set_save_state(kSaveWaiting);
    }
    begin_slot_save(cap.slot_index);
    source->create(
        draft,
        [this, token, cap](const SpoolInfo& made) {
            token.defer("AmsEditOverlay::registry_created", [this, cap, made]() {
                if (cap.session == session_) {
                    save_in_flight_ = false;
                    set_save_state(kSaveIdle);
                }
                // The spool as the registry holds it is linked whole, as a pick does.
                SlotInfo committed = cap.saving;
                apply_spool_to_slot(committed, made);
                deliver_commit(cap, committed);
                end_slot_save(cap.slot_index);
            });
        },
        [this, token, cap](const std::string& message) {
            spdlog::warn("[AmsEditOverlay] The registry did not add the spool: {}", message);
            token.defer("AmsEditOverlay::registry_create_failed", [this, cap]() {
                const bool live = save_is_live(cap);
                if (cap.session == session_) {
                    save_in_flight_ = false;
                    set_save_state(kSaveIdle);
                }
                report_save_problem(live, lv_tr("Couldn't add the spool. Nothing changed on this "
                                                "printer."));
                end_slot_save(cap.slot_index);
            });
        });
}
#endif

void AmsEditOverlay::handle_link_to_spoolman() {
    // The spool the lane holds, as it stands: the same find-or-create the
    // Add New Spool path runs, then the summary shows it linked.
    if (save_in_flight_ || !spoolman_set_up() || working_info_.spoolman_id > 0) {
        return;
    }
    stage_selection_into_working();
    stage_pending_color_into_working();
    const helix::MissingFilamentFields missing =
        helix::SpoolmanSlotSaver::missing_filament_fields(working_info_);
    if (missing.any()) {
        // A toast, like the add's other failures: the summary keeps its rows.
        report_save_problem(false, missing_filament_message(missing));
        return;
    }
    SaveCapture cap = capture_save();
    cap.keep_editor = true;
    cap.report_by_toast = true;
    run_spoolman_save(cap, helix::SpoolmanSlotSaver::LinkIntent::CreateAndRebind);
}

void AmsEditOverlay::commit_live_if_dirty() {
    if (keeps_editor_open() && is_dirty()) {
        commit_live();
    }
}

bool AmsEditOverlay::keeps_editor_open() const {
    return subjects_initialized_ && lv_subject_get_int(&mode_subject_) == kModeEdit &&
           lv_subject_get_int(&adding_subject_) == 0;
}

SlotInfo AmsEditOverlay::rebase_edits(const SlotInfo& base, const SlotInfo& edited, SlotInfo onto) {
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
    return onto;
}

void AmsEditOverlay::commit_live() {
    if (!save_in_flight_) {
        handle_save();
        return;
    }
    // A second confirm: staged now, resent when the running save settles.
    if (lv_subject_get_int(&mode_subject_) == kModeEdit) {
        stage_shown_selection();
        stage_pending_color_into_working();
    }
    if (!resave_queued_) {
        queued_base_ = last_saving_;
    }
    queued_edit_ = working_info_;
    if (details_color_set_ || multi_set_) {
        queued_picked_colors_ = draft_colors(); // the draft is reset before the resend
    }
    resave_queued_ = true;
    spdlog::info("[AmsEditOverlay] Slot {}: a save is running, the next change waits for it",
                 slot_index_);
}

void AmsEditOverlay::park_queued_edit() {
    if (!resave_queued_) {
        return;
    }
    parked_edits_.push_back({session_, slot_index_, queued_base_, queued_edit_});
    resave_queued_ = false;
}

void AmsEditOverlay::settle_orphaned_save(const SaveCapture& cap,
                                          helix::ams::PendingOutcome outcome,
                                          const std::string& reason) {
    const std::string lane = editor_lane_label(cap.slot_index);
    const bool saved = outcome == helix::ams::PendingOutcome::Echoed;
    const auto parked = std::find_if(parked_edits_.begin(), parked_edits_.end(),
                                     [&](const ParkedEdit& p) { return p.session == cap.session; });
    if (!saved) {
        ToastManager::instance().show(
            ToastSeverity::ERROR,
            fmt::format(fmt::runtime(lv_tr("{}: {}")), lane, not_saved_message(outcome, reason))
                .c_str(),
            5000);
    }
    if (parked == parked_edits_.end()) {
        return;
    }
    const ParkedEdit edit = *parked;
    parked_edits_.erase(parked);
    const AmsBackend* backend = AmsState::instance().get_backend();
    if (saved && cap.owed && backend && cap.slot_index >= 0) {
        EditResult result;
        result.saved = true;
        result.slot_index = cap.slot_index;
        result.slot_info =
            rebase_edits(edit.base, edit.edit, backend->get_slot_info(cap.slot_index));
        spdlog::info("[AmsEditOverlay] Slot {}: sending the change that waited after the editor "
                     "moved on",
                     cap.slot_index);
        cap.owed(result);
        return;
    }
    ToastManager::instance().show(
        ToastSeverity::WARNING,
        fmt::format(fmt::runtime(lv_tr("{}: the second change was not saved")), lane).c_str(),
        5000);
}

void AmsEditOverlay::resume_queued_save(const SlotInfo& settled) {
    if (!resave_queued_) {
        return;
    }
    resave_queued_ = false;
    working_info_ = rebase_edits(queued_base_, queued_edit_, settled);
    sel_ = selection_from_slot(working_info_);
    spdlog::info("[AmsEditOverlay] Slot {}: sending the change that waited", slot_index_);
    handle_save();
}

void AmsEditOverlay::keep_queued_edit_after_failure() {
    if (!resave_queued_) {
        return;
    }
    resave_queued_ = false;
    working_info_ = rebase_edits(queued_base_, queued_edit_, working_info_);
}

void AmsEditOverlay::handle_save() {
    // The editor stays open while an async Spoolman save runs; a second Save
    // from the prompt or the header would start a second find-or-create.
    if (save_in_flight_) {
        return;
    }

    spdlog::info("[AmsEditOverlay] Saving edits for slot {}", slot_index_);
    keep_after_save_ = true;

    // A spool going in (Not Listed? Add New Spool) is filed in Spoolman when
    // the Add to Spoolman box is ticked, else assigned to the lane alone.
    if (lv_subject_get_int(&adding_subject_) == 1) {
        save_new_spool(spoolman_set_up() && lv_subject_get_int(&add_to_spoolman_subject_) == 1);
        return;
    }

    set_save_state(kSaveIdle);
    read_detail_fields();
    if (detail_working_.price < 0) {
        report_save_problem(true, lv_tr("Values must not be negative"));
        return;
    }

    // Assign Spool's Save (Back's unsaved-changes prompt) commits what its
    // form says, the spool size included, as its own actions do.
    if (lv_subject_get_int(&mode_subject_) == kModeAssign) {
        stage_assign_form();
    } else {
        stage_shown_selection();
        stage_pending_color_into_working();
    }

    // The More section's Spoolman-owned fields (price/location/lot/notes):
    // PATCH the spool record's diff before committing, the way the identity
    // outcomes write theirs. When the identity prompt owns this save, the
    // PATCH instead rides the Update arm inside do_spoolman_save - so a
    // material change and a Notes edit in one Save lose nothing - while
    // Cancel stays a true abort and the Unlink arm drops logistics by design
    // (the spool leaves our record). Fields are written only once the record
    // of the spool the slot now names has landed: before that they hold no
    // server values to diff against.
    const bool details_loaded =
        working_info_.spoolman_id > 0 && details_spool_id_ == working_info_.spoolman_id;
    const bool has_logistics_diff = [this]() {
        nlohmann::json a;
        nlohmann::json b;
        SpoolmanSlotSaver::build_spool_patches(detail_original_, detail_working_, a, b);
        return !a.empty() || !b.empty();
    }();
    const bool spoolman_reachable = api_ && get_printer_state().is_spoolman_available();
    if (working_info_.spoolman_id > 0 && !details_loaded && has_logistics_diff &&
        spoolman_reachable) {
        // The record those fields edit has not arrived, so there is nothing to
        // diff them against. Keep them, ask for the record again, and say so
        // rather than closing on a Save that wrote them nowhere.
        report_save_problem(
            true, lv_tr("This spool's details haven't loaded from Spoolman yet. Try again."));
        if (!linked_fetch_pending_) {
            fetch_linked_spool();
        }
        return;
    }

    // The lane's settings go to the backend, not to Spoolman, so they land
    // whatever the spool's own save does next.
    const bool lane_changed = lane_settings_dirty();
    if (!commit_lane_settings_for_save()) {
        return;
    }
    if (lane_changed && !is_dirty()) {
        // Only the lane's settings changed: there is no slot edit to commit.
        if (!keeps_editor_open()) {
            close_editor(false);
        }
        return;
    }

    if (working_info_.spoolman_id > 0 && !details_loaded && has_logistics_diff) {
        // Spoolman is unreachable, so the record never will arrive. The
        // slot's own edits commit now; the More edits stay in the editor.
        SaveCapture cap = capture_save();
        cap.stay_open = true;
        commit_capture(cap);
        return;
    }
    const SpoolmanView spoolman = spoolman_view();
    const bool spoolman_writable = may_write_spoolman_now(spoolman.base, spoolman.target);
    logistics_pending_ = has_logistics_diff && details_loaded && !spoolman_writable;
    if (details_loaded && api_ && !logistics_pending_ && spoolman_writable) {
        nlohmann::json spool_patch;
        nlohmann::json filament_patch;
        SpoolmanSlotSaver::build_spool_patches(detail_original_, detail_working_, spool_patch,
                                               filament_patch);
        // The More fields are all spool-level (build_spool_patches files only
        // colour under the filament, and these fields never carry one), so the
        // shared filament record is never written from here.
        if (!spool_patch.empty()) {
            const int spool_id = detail_working_.id;
            save_in_flight_ = true;
            set_save_state(kSaveWaiting);
            // Owed to Spoolman and the slot, not to the screen: the rest of the
            // save runs from what this Save captured, editor open or not.
            auto token = object_lifetime_.token();
            const SaveCapture cap = capture_save();
            begin_slot_save(cap.slot_index);
            auto on_saved = [this, token, cap]() {
                token.defer("AmsEditOverlay::logistics_saved", [this, cap]() {
                    if (cap.session == session_) {
                        save_in_flight_ = false;
                        set_save_state(kSaveIdle);
                        detail_original_ = detail_working_;
                    }
                    SaveCapture next = cap;
                    next.more_saved = true;
                    commit_capture(next);
                    end_slot_save(cap.slot_index);
                });
            };
            auto on_error = [this, token, cap, spool_id](const MoonrakerError& err) {
                spdlog::error("[AmsEditOverlay] Logistics PATCH for spool {} failed: {}", spool_id,
                              err.message);
                token.defer("AmsEditOverlay::logistics_error", [this, cap]() {
                    if (cap.session == session_) {
                        save_in_flight_ = false;
                        set_save_state(kSaveIdle);
                    }
                    report_save_problem(save_is_live(cap), lv_tr("Failed to save spool"));
                    if (cap.session == session_) {
                    }
                    end_slot_save(cap.slot_index);
                });
            };
            api_->spoolman().update_spoolman_spool(spool_id, spool_patch, on_saved, on_error);
            return; // commit continues from the callback
        }
    }

    commit_capture(capture_save());
}

bool AmsEditOverlay::save_pending_for(int slot_index) const {
    const auto it = pending_saves_.find(slot_index);
    return it != pending_saves_.end() && it->second > 0;
}

void AmsEditOverlay::begin_slot_save(int slot_index) {
    ++pending_saves_[slot_index];
}

void AmsEditOverlay::end_slot_save(int slot_index) {
    auto it = pending_saves_.find(slot_index);
    if (it != pending_saves_.end() && --it->second <= 0) {
        pending_saves_.erase(it);
    }
}

AmsEditOverlay::SaveCapture AmsEditOverlay::capture_save() const {
    SaveCapture cap;
    cap.session = session_;
    cap.slot_index = slot_index_;
    const SpoolmanView spoolman = spoolman_view();
    cap.original = spoolman.base;
    cap.spoolman_target = spoolman.target;
    cap.saving = working_info_;
    cap.keep_editor = keep_after_save_ && keeps_editor_open();
    last_saving_ = working_info_;
    cap.owed = completion_callback_;
    if (details_color_set_ || multi_set_) {
        cap.picked_colors = draft_colors();
    } else if (!queued_picked_colors_.empty()) {
        cap.picked_colors = std::move(queued_picked_colors_);
    }
    queued_picked_colors_.clear();
    cap.chained_spool_id = detail_working_.id;
    // The More fields ride the Update arm when the identity prompt owns this
    // save, so a combined material+Notes Save loses nothing. They are all
    // spool-level; the filament half of the diff is always empty here.
    if (logistics_pending_) {
        nlohmann::json filament_patch;
        SpoolmanSlotSaver::build_spool_patches(detail_original_, detail_working_,
                                               cap.chained_spool_patch, filament_patch);
    }
    return cap;
}

bool AmsEditOverlay::save_is_live(const SaveCapture& cap) const {
    return cap.session == session_ && !completion_fired_;
}

void AmsEditOverlay::remember_saved_colors(const SaveCapture& cap) {
    helix::ColorRecents::remember_all(helix::ColorRecents::Kind::Filament, cap.picked_colors);
}

SlotInfo AmsEditOverlay::on_lane_as_it_is_now(const SaveCapture& cap,
                                              const SlotInfo& committed) const {
    // The edit was made against cap.original. When the lane has moved since (a spool
    // swapped, filament used), only the fields the user changed go onto it as it is now.
    const AmsBackend* backend = AmsState::instance().get_backend();
    if (!backend || cap.slot_index < 0 || cap.session != session_ ||
        committed.spoolman_id != cap.original.spoolman_id) {
        return committed;
    }
    const SlotInfo now = backend->get_slot_info(cap.slot_index);
    if (!lane_contents_differ(now, lane_baseline_)) {
        return committed;
    }
    spdlog::info("[AmsEditOverlay] Slot {} changed since the edit began: sending only the edited "
                 "fields",
                 cap.slot_index);
    return rebase_edits(cap.original, committed, now);
}

void AmsEditOverlay::deliver_commit(const SaveCapture& cap, const SlotInfo& committed_edit) {
    const SlotInfo committed = on_lane_as_it_is_now(cap, committed_edit);
    // Every save that reaches the slot passes here once, whether the editor
    // stays open, closes after it, or closed before it finished.
    helix::usage::count(helix::usage::Action::SlotEditSaved);
    if (cap.stay_open && save_is_live(cap)) {
#if HELIX_HAS_LABEL_PRINTER
        // The editor stays open: no closing toast will carry the label.
        release_new_spool_label();
#endif
        remember_saved_colors(cap);
        // Commit the slot and keep the editor, holding the edits that could
        // not be saved.
        if (cap.owed) {
            EditResult result;
            result.saved = true;
            result.slot_index = cap.slot_index;
            result.slot_info = committed;
            cap.owed(result);
        }
        original_info_ = committed;
        working_info_ = committed;
        sel_ = selection_from_slot(working_info_);
        selection_moved_ = false;
        reset_color_draft();
        update_summary();
        report_save_problem(true, lv_tr("Saved. Spoolman is offline, so price, location, lot "
                                        "and notes stay here unsaved."));
        return;
    }
    if (save_is_live(cap)) {
        working_info_ = committed;
        commit_then_await(cap, committed);
        return;
    }
#if HELIX_HAS_LABEL_PRINTER
    release_new_spool_label();
#endif
    if (cap.owed) {
        spdlog::info("[AmsEditOverlay] Save for slot {} finished after the editor closed; "
                     "committing it",
                     cap.slot_index);
        remember_saved_colors(cap);
        EditResult late;
        late.saved = true;
        late.slot_index = cap.slot_index;
        late.slot_info = committed;
        cap.owed(late);
    }
}

std::string AmsEditOverlay::not_saved_message(helix::ams::PendingOutcome outcome,
                                              const std::string& reason) {
    std::string why = reason;
    if (why.empty()) {
        why = outcome == helix::ams::PendingOutcome::TimedOut
                  ? lv_tr("the printer did not confirm it")
                  : lv_tr("the printer refused it");
    }
    return fmt::format(fmt::runtime(lv_tr("Not saved: {}. Try again.")), why);
}

void AmsEditOverlay::set_save_state(int state, const std::string& error) {
    if (!subjects_initialized_) {
        return;
    }
    snprintf(save_error_buf_, sizeof(save_error_buf_), "%s", error.c_str());
    lv_subject_set_string(&save_error_subject_, save_error_buf_);
    if (state == kSaveWaiting) {
        update_save_wait_text();
        if (!save_wait_action_observer_) {
            save_wait_action_observer_ = helix::ui::observe<int>(
                AmsState::instance().get_ams_action_subject(), this,
                [](AmsEditOverlay* self, int) { self->update_save_wait_text(); },
                AmsState::instance().get_subjects_lifetime());
        }
    } else {
        save_wait_action_observer_.reset();
    }
    lv_subject_set_int(&save_state_subject_, state);
}

std::string AmsEditOverlay::save_wait_reason(const AmsBackend& backend, const AmsSystemInfo& info) {
    if (!ams_action_is_busy(info.action)) {
        return {};
    }
    const int slot =
        info.operation_working_slot >= 0 ? info.operation_working_slot : info.path_active_slot();
    // Each lane of a parallel system is its own head, and the head is what a
    // load or unload works on; elsewhere the lane names the operation.
    std::string where;
    if (slot >= 0) {
        where = backend.get_topology() == PathTopology::PARALLEL
                    ? helix::ui::active_slot_head_name_label(backend, slot)
                    : helix::ui::backend_lane_label(backend, slot);
    }
    const bool loading = info.action == AmsAction::LOADING;
    const bool unloading = info.action == AmsAction::UNLOADING;
    if (where.empty()) {
        return loading     ? lv_tr("Saves when the load finishes.")
               : unloading ? lv_tr("Saves when the unload finishes.")
                           : lv_tr("Saves when the filament operation finishes.");
    }
    const char* format = loading     ? lv_tr("Saves when the load on {} finishes.")
                         : unloading ? lv_tr("Saves when the unload on {} finishes.")
                                     : lv_tr("Saves when the filament operation on {} finishes.");
    return fmt::format(fmt::runtime(format), where);
}

void AmsEditOverlay::update_save_wait_text() {
    if (!subjects_initialized_) {
        return;
    }
    std::string text;
    if (const AmsBackend* backend = AmsState::instance().get_backend()) {
        text = save_wait_reason(*backend, backend->get_system_info());
    }
    if (text.empty()) {
        text = lv_tr("Saving...");
    }
    if (text == save_wait_text_buf_) {
        return;
    }
    snprintf(save_wait_text_buf_, sizeof(save_wait_text_buf_), "%s", text.c_str());
    lv_subject_set_string(&save_wait_text_subject_, save_wait_text_buf_);
}

void AmsEditOverlay::commit_then_await(const SaveCapture& cap, const SlotInfo& committed) {
    // The caller's completion commits the edit; the editor stays until the lane
    // holds it, so a write that does not stick leaves the user's values here.
    AmsBackend* backend = AmsState::instance().get_backend();
    const helix::ams::LaneId lane =
        backend ? backend->lane_id(cap.slot_index) : helix::ams::kInvalidLaneId;
    const std::uint64_t filed_before = helix::ams::pending_filings(lane);
    // Only a result the completion leaves is this save's: one an earlier
    // caller left on the slot and never took says nothing about it.
    (void)AmsState::instance().take_slot_edit_result(cap.slot_index);
    if (cap.owed) {
        EditResult result;
        result.saved = true;
        result.slot_index = cap.slot_index;
        result.slot_info = committed;
        cap.owed(result);
    }
    if (const std::optional<AmsError> err =
            AmsState::instance().take_slot_edit_result(cap.slot_index);
        err && !err->success() && !err->partially_applied) {
        finish_awaited_save(cap, helix::ams::PendingOutcome::Failed, err->user_msg);
        return;
    }
    save_in_flight_ = true;
    set_save_state(kSaveWaiting);
    begin_slot_save(cap.slot_index);
    auto token = object_lifetime_.token();
    // A write that fails at once (a refusal, a reply already in) has ended
    // before this waits; filed_before lets the store report it.
    helix::ams::await_pending(
        lane, filed_before,
        [this, token, cap](helix::ams::PendingOutcome outcome, const std::string& reason) {
            token.defer("AmsEditOverlay::save_settled", [this, cap, outcome, reason]() {
                end_slot_save(cap.slot_index);
                finish_awaited_save(cap, outcome, reason);
            });
        });
}

void AmsEditOverlay::finish_awaited_save(const SaveCapture& cap, helix::ams::PendingOutcome outcome,
                                         const std::string& reason) {
    if (cap.session != session_ || completion_fired_) {
#if HELIX_HAS_LABEL_PRINTER
        release_new_spool_label();
#endif
        settle_orphaned_save(cap, outcome, reason);
        return;
    }
    save_in_flight_ = false;
    if (outcome == helix::ams::PendingOutcome::Echoed && cap.keep_editor) {
        remember_saved_colors(cap);
        set_save_state(kSaveIdle);
        const SlotInfo settled = read_back_slot(cap.slot_index, target_, working_info_);
        const int added_spool_id = created_spool_id_;
        original_info_ = settled;
        working_info_ = settled;
        lane_baseline_ = settled;
        sel_ = selection_from_slot(working_info_);
        selection_moved_ = false;
        created_spool_id_ = 0;
        reset_color_draft();
        update_ui();
        update_summary();
        if (added_spool_id > 0) {
            ToastManager::instance().show(
                ToastSeverity::SUCCESS,
                fmt::format(fmt::runtime(lv_tr("Added to Spoolman as #{}")), added_spool_id)
                    .c_str(),
                2500);
        }
        resume_queued_save(settled);
        return;
    }
    if (outcome == helix::ams::PendingOutcome::Echoed) {
        remember_saved_colors(cap);
        set_save_state(kSaveIdle);
        // The callback already has the edit: close without firing it again.
        completion_fired_ = true;
        helix::nav::go_back();
        // Every saved assignment joins the printer's lane history, the list
        // Assign Spool offers without Spoolman.
        if (api_) {
            lane_spool_history::record(*api_, working_info_);
        }
        // What the lane settled on, which a backend may have normalized from
        // the form: Undo checks the lane against this.
        const SlotInfo settled = read_back_slot(cap.slot_index, target_, working_info_);
        // Undo reverts the lane: a save that changed nothing on it (notes,
        // price, location, lot) or rewrote a Spoolman record has nothing it
        // can put back.
        const bool undoable =
            !edited_spoolman_record_ && spool_assign::save_changed_lane(original_info_, settled);
        // A target that holds nothing (the panel's Add) has no place to name; the spool shows
        // in its list.
        if (slot_index_ != kSpoolTargetSlot || target_.commit) {
            show_assigned_toast(original_info_, settled, created_spool_id_ > 0, undoable);
        }
        return;
    }
    spdlog::warn("[AmsEditOverlay] Save for slot {} did not stick: {}", cap.slot_index,
                 reason.empty() ? "no echo" : reason);
#if HELIX_HAS_LABEL_PRINTER
    release_new_spool_label();
#endif
    // The lane shows what Moonraker holds again; the form keeps the user's
    // values, so Save is live for a retry and Back asks before discarding.
    original_info_ = read_back_slot(cap.slot_index, target_, original_info_);
    restore_form_after_note_action();
    keep_queued_edit_after_failure();
    set_save_state(kSaveFailed, not_saved_message(outcome, reason));
}

void AmsEditOverlay::commit_and_close() {
    keep_after_save_ = false;
    commit_capture(capture_save());
}

void AmsEditOverlay::commit_capture(const SaveCapture& cap) {
    const bool live = save_is_live(cap);
    const SlotInfo& original = cap.original;
    const SlotInfo& saving = cap.saving;
    const SlotInfo& spoolman_target = cap.spoolman_target;

    // Spoolman can go away between staging a brand or material and saving it.
    // The change has nowhere to go, and committing it locally would leave the
    // slot claiming an identity the server never heard.
    if (identity_locked(original, saving, get_printer_state().is_spoolman_available()) &&
        (spoolman_target.brand != original.brand ||
         spoolman_target.material != original.material)) {
        report_save_problem(live,
                            lv_tr("Spoolman is offline, so brand and material can't be saved."));
        return;
    }

    // Switching the linked spool is a pure RELINK, not an edit of the linked
    // spool's record.
    if (saving.spoolman_id > 0 && saving.spoolman_id != original.spoolman_id) {
        spdlog::info("[AmsEditOverlay] Relink slot {} to spool {} (was {})", cap.slot_index,
                     saving.spoolman_id, original.spoolman_id);
        deliver_commit(cap, saving);
        return;
    }

    // A lane on a registry spool follows the same rule with no server: another filament asks
    // whether to update the record or unlink, and weights ride the lane edit.
    if (spool_link_of(saving).local_spool_id > 0) {
#if !defined(HELIX_PLATFORM_ESP32) // the K-Touch image has no spool registry
        if (needs_identity_confirmation(original, spoolman_target)) {
            if (live) {
                prompt_identity_change_then_save();
            }
            return;
        }
#endif
        deliver_commit(cap, saving);
        return;
    }

    if (api_ && get_printer_state().is_spoolman_available()) {
        if (needs_identity_confirmation(original, spoolman_target)) {
            // Only an open editor can ask. A detached save never gets here: the
            // logistics PATCH that runs ahead of this needs no prompt.
            if (live) {
                prompt_identity_change_then_save();
            }
            return;
        }
        if (saving.spoolman_id > 0 &&
            helix::SpoolmanSlotSaver::detect_changes(original, spoolman_target).any()) {
            run_spoolman_save(cap, helix::SpoolmanSlotSaver::LinkIntent::UpdateLinked);
            return; // the save's completion commits
        }
    }

    // No Spoolman changes (or no Spoolman): commit locally now.
    deliver_commit(cap, saving);
}

void AmsEditOverlay::restore_original_values() {
    working_info_ = original_info_;
    sel_ = selection_from_slot(working_info_);
    selection_moved_ = false;
    reset_color_draft();
    set_save_state(kSaveIdle);
    rebuild_option_lists();
    update_summary();
    update_temp_display();
}

void AmsEditOverlay::stay_open_after_failed_save() {
    restore_form_after_note_action();
}

const char* AmsEditOverlay::missing_filament_message(const helix::MissingFilamentFields& missing) {
    if (missing.brand) {
        return lv_tr("Spoolman needs a brand for this filament.");
    }
    if (missing.material) {
        return lv_tr("Spoolman needs a material for this filament.");
    }
    if (missing.color) {
        return lv_tr("Spoolman needs a color for this filament.");
    }
    return nullptr;
}

void AmsEditOverlay::report_save_problem(bool live, const char* message) {
    if (message == nullptr) {
        return;
    }
    if (live) {
        restore_form_after_note_action();
        keep_queued_edit_after_failure();
        set_save_state(kSaveFailed, message);
        // A panel, the color page or the keypad covers the summary's line: say it there too.
        lv_obj_t* top = NavigationManager::instance().top_overlay();
        if (top != nullptr && top != overlay_root_) {
            ToastManager::instance().show(ToastSeverity::WARNING, message, 4000);
        }
        return;
    }
    ToastManager::instance().show(ToastSeverity::WARNING, message, 4000);
}

#if !defined(HELIX_PLATFORM_ESP32)
void AmsEditOverlay::run_registry_save(const SaveCapture& cap) {
    const int id = spool_link_of(cap.saving).local_spool_id;
    const std::shared_ptr<helix::ISpoolSource> source = helix::registry_spool_source();
    const std::optional<SpoolInfo> held = helix::held_registry_spool(id);
    if (!held) {
        report_save_problem(save_is_live(cap), lv_tr("That spool is no longer in the registry."));
        return;
    }
    const SpoolInfo edited = spool_assign::spool_edited_by_lane(*held, cap.saving);
    // Owed to the registry and the slot, not to the screen: the commit comes from the
    // capture, so it lands even when the editor closes before the registry answers.
    auto token = object_lifetime_.token();
    if (cap.session == session_) {
        save_in_flight_ = true;
        set_save_state(kSaveWaiting);
    }
    begin_slot_save(cap.slot_index);
    source->edit(
        *held, edited,
        [this, token, cap]() {
            token.defer("AmsEditOverlay::registry_saved", [this, cap]() {
                if (cap.session == session_) {
                    save_in_flight_ = false;
                    set_save_state(kSaveIdle);
                }
                // The record now states the new identity, and the lane shows it from the
                // record once that is read back. Re-describing the lane here would unlink it
                // from a spool the edit just made match.
                SlotInfo committed = cap.saving;
                committed.material = cap.original.material;
                committed.brand = cap.original.brand;
                committed.spool_name = cap.original.spool_name;
                deliver_commit(cap, committed);
                end_slot_save(cap.slot_index);
            });
        },
        [this, token, cap](const std::string& message) {
            spdlog::warn("[AmsEditOverlay] The registry did not save spool: {}", message);
            token.defer("AmsEditOverlay::registry_save_failed", [this, cap]() {
                const bool live = save_is_live(cap);
                if (cap.session == session_) {
                    save_in_flight_ = false;
                    set_save_state(kSaveIdle);
                }
                report_save_problem(live, lv_tr("Couldn't save the spool. Nothing changed on this "
                                                "printer."));
                end_slot_save(cap.slot_index);
            });
        });
}
#endif

void AmsEditOverlay::do_spoolman_save(helix::SpoolmanSlotSaver::LinkIntent intent) {
    run_spoolman_save(capture_save(), intent);
}

void AmsEditOverlay::run_spoolman_save(const SaveCapture& cap,
                                       helix::SpoolmanSlotSaver::LinkIntent intent) {
    // Owed to Spoolman and the slot, not to the screen: the commit comes from
    // the capture, so it lands even when the editor closes (a navbar tap, a
    // new session) before Spoolman answers.
    auto token = object_lifetime_.token();
    auto saver = std::make_shared<helix::SpoolmanSlotSaver>(
        api_, get_printer_state().get_discovery().filament_diameter_mm());
    // The offer arrives on the Spoolman reply's thread; the dialog is LVGL.
    saver->set_similar_filament_chooser(
        [token, slot_index = cap.slot_index](
            const FilamentInfo& similar,
            std::function<void(helix::SpoolmanSlotSaver::SimilarChoice)> answer) {
            token.defer("AmsEditOverlay::offer_similar_filament", [similar, slot_index,
                                                                   answer = std::move(answer)]() {
                const auto rgb = helix::parse_hex_color(
                    helix::spoolman::normalize_color_hex(similar.color_hex).substr(0, 6));
                const std::string name = helix::spoolman::filament_display_name(
                    similar, rgb ? helix::get_color_name_from_hex(*rgb) : "");
                get_ams_edit_overlay().offer_similar_filament(name, slot_index, answer);
            });
        });
    // One save at a time: the editor stays open while this runs.
    if (cap.session == session_) {
        save_in_flight_ = true;
        set_save_state(kSaveWaiting);
    }
    begin_slot_save(cap.slot_index);
    saver->save(
        cap.original, cap.spoolman_target, intent,
        [this, token, cap, saver, intent](const helix::SaveResult& result) {
            // Spoolman callback arrives on a background thread — defer
            // to the UI thread before touching LVGL.
            token.defer([this, cap, result, intent]() {
                const bool live = save_is_live(cap);
                // The summary's one-tap add says what went wrong in a toast;
                // the lane and the form were never touched.
                const bool report_live = live && !cap.report_by_toast;
                if (cap.session == session_) {
                    save_in_flight_ = false;
                    set_save_state(kSaveIdle);
                }
                if (result.missing.any()) {
                    spdlog::info("[AmsEditOverlay] Spoolman save stopped: the filament is "
                                 "missing a field it is identified by");
                    report_save_problem(report_live, missing_filament_message(result.missing));
                    end_slot_save(cap.slot_index);
                    return;
                }
                if (result.cancelled) {
                    // The user declined at the similar-filament offer: the
                    // identity save wrote nothing. A More PATCH that ran ahead
                    // of it did land, and an editor that has closed keeps no
                    // edits, so both say so.
                    if (cap.more_saved) {
                        report_save_problem(
                            report_live,
                            lv_tr("Spoolman saved the price, location, lot and notes, but "
                                  "not the rest. Nothing else changed on this printer."));
                    } else if (!live) {
                        report_save_problem(
                            report_live,
                            lv_tr("Couldn't save to Spoolman. Nothing changed on this printer."));
                    } else {
                        stay_open_after_failed_save();
                    }
                    end_slot_save(cap.slot_index);
                    return;
                }
                if (!result.success) {
                    spdlog::error("[AmsEditOverlay] Spoolman save failed; nothing written");
                    // A More PATCH that ran ahead of this save did land.
                    report_save_problem(
                        report_live,
                        cap.more_saved ? lv_tr("Spoolman saved the price, location, lot and notes, "
                                               "but not the rest. Nothing else changed on this "
                                               "printer.")
                                       : lv_tr("Couldn't save to Spoolman. Nothing changed on this "
                                               "printer."));
                    end_slot_save(cap.slot_index);
                    return;
                }
                SlotInfo committed = cap.saving;
                helix::SpoolmanSlotSaver::apply_save_result_identity(committed, result);
                SlotInfo spool_now = cap.spoolman_target;
                helix::SpoolmanSlotSaver::apply_save_result_identity(spool_now, result);
                // What Spoolman now holds never rewrites a lane it disagrees with.
                if (cap.spoolman_target.material != cap.saving.material ||
                    cap.spoolman_target.brand != cap.saving.brand ||
                    cap.spoolman_target.color_rgb != cap.saving.color_rgb) {
                    committed.material = cap.saving.material;
                    committed.brand = cap.saving.brand;
                    committed.color_rgb = cap.saving.color_rgb;
                }
                if (result.repointed_filament) {
                    // The spool now carries the identity this save
                    // wrote. File it as the lane's Spoolman record
                    // BEFORE committing: the consumer commit keeps a
                    // linked spool's own identity, and the record it
                    // would otherwise read is the pre-repoint one the
                    // next fetch has not replaced yet.
                    SpoolInfo repointed;
                    repointed.id = committed.spoolman_id;
                    repointed.filament_id = result.new_filament_id;
                    repointed.vendor_id = result.new_vendor_id;
                    repointed.vendor = spool_now.brand;
                    repointed.material = spool_now.material;
                    repointed.filament_name = spool_now.spool_name;
                    repointed.color_hex = "#" + helix::spoolman::color_hex_for(
                                                    spool_now.color_rgb, spool_now.translucent);
                    if (auto* owner = AmsState::instance().get_backend()) {
#if !defined(HELIX_PLATFORM_ESP32)
                        // spoolman_manager.cpp is scoped out of the ESP32
                        // image; the repointed record there re-reads on the
                        // next poll instead.
                        SpoolmanManager::apply_fetched_spool(*owner, cap.slot_index, repointed);
#endif
                    }
                }
                if (live) {
                    working_info_ = committed;
                    // The closing toast names the spool this save created.
                    if (result.created_new_spool) {
                        created_spool_id_ = committed.spoolman_id;
                    }
                    if (intent == helix::SpoolmanSlotSaver::LinkIntent::UpdateLinked) {
                        edited_spoolman_record_ = true;
                    }
#if HELIX_HAS_LABEL_PRINTER
                    // A spool new to Spoolman gets its label printed at once.
                    if (result.created_new_spool &&
                        helix::LabelPrinterSettingsManager::instance().is_configured()) {
                        print_new_spool_label();
                    }
#endif
                } else if (result.created_new_spool) {
                    ToastManager::instance().show(ToastSeverity::INFO, lv_tr("Added to Spoolman"),
                                                  2500);
                }

                // Close the editor that is still showing this save, or hand the
                // commit straight to the callback the save began with.
                const int saved_spool_id = committed.spoolman_id;
                auto deliver = [this, cap, committed, saved_spool_id]() {
                    deliver_commit(cap, committed);
                    end_slot_save(cap.slot_index);
                    SpoolmanManager::refresh_spool(saved_spool_id);
                };

                const bool chain = !cap.chained_spool_patch.empty() &&
                                   cap.chained_spool_id == saved_spool_id && api_;
                if (!chain) {
                    deliver();
                    return;
                }
                // Spoolman callbacks arrive on a background thread; the commit
                // itself goes through the queue (L01). The chained PATCH is
                // best-effort: the identity save already succeeded, so a
                // failure says what did not save and commits anyway.
                auto token2 = object_lifetime_.token();
                auto finish = [token2, deliver](bool more_saved) {
                    token2.defer("AmsEditOverlay::chained_logistics_done", [deliver, more_saved]() {
                        if (!more_saved) {
                            ToastManager::instance().show(
                                ToastSeverity::WARNING,
                                lv_tr("Saved to Spoolman, but the spool's price, location, lot "
                                      "and notes didn't save."),
                                4000);
                        }
                        deliver();
                    });
                };
                api_->spoolman().update_spoolman_spool(
                    saved_spool_id, cap.chained_spool_patch, [finish]() { finish(true); },
                    [finish](const MoonrakerError& err) {
                        spdlog::error("[AmsEditOverlay] chained logistics PATCH failed: {}",
                                      err.message);
                        finish(false);
                    });
            });
        });
}

bool AmsEditOverlay::may_write_spoolman_now(const SlotInfo& original, const SlotInfo& edited) {
    return !needs_identity_confirmation(original, edited);
}

bool AmsEditOverlay::is_material_identity_change(const SlotInfo& original, const SlotInfo& edited) {
    if (!helix::FilamentMapper::materials_match(original.material, edited.material)) {
        return true;
    }
    // A brand-only move changes which filament the spool should point at,
    // exactly like a material move; Spoolman's detect_changes includes it.

    if (!helix::text_io::equals_ignore_case(original.brand, edited.brand)) {
        return true;
    }
    return !helix::FilamentMapper::colors_match(original.color_rgb, edited.color_rgb);
}

void AmsEditOverlay::prompt_identity_change_then_save() {
    // A Spoolman-linked slot whose material/brand/colour changed. The two real
    // outcomes: move the spool to the matching filament (creating one if
    // needed — the saver repoints, it never edits the shared filament record),
    // or unlink and keep the slot local. Cancel/dismiss aborts the save
    // entirely: nothing written, edits stay staged.
    auto true_abort = [] {
        auto& editor = get_ams_edit_overlay();
        if (editor.keeps_editor_open()) {
            // A live editor holds no staged edit: the lane keeps what it had.
            editor.restore_original_values();
        } else {
            editor.stay_open_after_failed_save();
        }
    };

    ConfirmOptions opts;
    opts.cancel_text = lv_tr("Unlink, keep on this slot");
    opts.on_cancel = [] {
        // Keep the slot's edited values lane-local; nothing reaches Spoolman.
        auto& editor = get_ams_edit_overlay();
        editor.working_info_.unlink_as_different_filament(editor.original_info_);
        if (editor.keeps_editor_open()) {
            editor.deliver_commit(editor.capture_save(), editor.working_info_);
            return;
        }
        editor.close_editor(true);
    };
    opts.on_dismiss = true_abort;
    opts.owner_token = lifetime_.token();
    const bool local = spool_link_of(original_info_).local_spool_id > 0;
    lv_obj_t* dlg = modal_confirm(
        lv_tr("Different filament?"),
        local ? lv_tr("This doesn't match the linked spool. Update it, or unlink and keep it on "
                      "this slot?")
              : lv_tr("This doesn't match the linked Spoolman spool. Update it in Spoolman, or "
                      "unlink and keep it on this slot?"),
        ModalSeverity::Warning, local ? lv_tr("Update spool") : lv_tr("Update in Spoolman"),
        [] {
            auto& editor = get_ams_edit_overlay();
#if !defined(HELIX_PLATFORM_ESP32)
            if (spool_link_of(editor.original_info_).local_spool_id > 0) {
                editor.run_registry_save(editor.capture_save());
                return;
            }
#endif
            editor.do_spoolman_save(helix::SpoolmanSlotSaver::LinkIntent::UpdateLinked);
        },
        opts);
    if (!dlg) {
        spdlog::warn("[AmsEditOverlay] identity confirmation failed to show; aborting save");
        close_editor(false);
    }
}

void AmsEditOverlay::offer_similar_filament(
    const std::string& filament_name, int slot_index,
    std::function<void(helix::SpoolmanSlotSaver::SimilarChoice)> answer) {
    using Choice = helix::SpoolmanSlotSaver::SimilarChoice;
    // One reply per offer, whichever of the three paths reaches it.
    auto reply = std::make_shared<std::function<void(Choice)>>(std::move(answer));
    auto send = [reply](Choice choice) {
        if (*reply) {
            auto once = std::move(*reply);
            *reply = nullptr;
            once(choice);
        }
    };

    ConfirmOptions opts;
    opts.cancel_text = lv_tr("Add new");
    opts.on_cancel = [send] { send(Choice::CreateNew); };
    opts.on_dismiss = [send] { send(Choice::Cancel); };
    // The save outlives the editor, so the answer must too: the editor closing
    // under the dialog would otherwise strand the slot's save for good.
    opts.owner_token = object_lifetime_.token();
    // Named by lane: the editor may have closed, and the dialog then stands
    // over whatever screen is up.
    const std::string message = fmt::format(
        fmt::runtime(lv_tr("Spoolman already has \"{}\" from this brand in a close color. Use "
                           "it for lane {}, or add a new filament?")),
        filament_name, helix::ui::lane_number(slot_index));
    lv_obj_t* dlg = modal_confirm(
        lv_tr("Use existing filament?"), message.c_str(), ModalSeverity::Info,
        lv_tr("Use existing"), [send] { send(Choice::UseExisting); }, opts);
    if (!dlg) {
        spdlog::warn("[AmsEditOverlay] similar-filament offer failed to show; adding a new one");
        send(Choice::CreateNew);
    }
}

// Callback Registration

void AmsEditOverlay::register_callbacks() {
    register_xml_callbacks({
        {"ams_edit_back_cb", [](lv_event_t*) { get_ams_edit_overlay().handle_back(); }},
        {"ams_edit_star_cb", [](lv_event_t*) { get_ams_edit_overlay().handle_star_toggle(); }},
        {"ams_edit_spool_tile_cb",
         [](lv_event_t* e) {
             // spool_tile_<n>
             const char* name = lv_obj_get_name(lv_event_get_current_target_obj(e));
             const char* digit = name ? std::strrchr(name, '_') : nullptr;
             if (digit) {
                 get_ams_edit_overlay().handle_spool_tile(
                     static_cast<size_t>(std::atoi(digit + 1)));
             }
         }},
        {"ams_edit_row_use_cb",
         [](lv_event_t* e) {
             // The Use button sits in its row; the row carries its position.
             lv_obj_t* row = lv_obj_get_parent(lv_event_get_current_target_obj(e));
             const auto index =
                 static_cast<size_t>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(row)));
             get_ams_edit_overlay().handle_row_use(index);
         }},
        {"ams_edit_recent_cb",
         [](lv_event_t* e) {
             if (const auto i = helix::ui::event_user_int(e)) {
                 get_ams_edit_overlay().handle_recent_color(*i);
             }
         }},
        {"ams_edit_color_page_cb", [](lv_event_t*) { get_ams_edit_overlay().open_color_page(); }},
        // Without device extras the Measured row never shows, so its button has nothing to do.
        {"ams_edit_use_measured_cb",
         [](lv_event_t*) {
#if HELIX_HAS_AMS_DEVICE_EXTRAS
             get_ams_edit_overlay().use_measured_color();
#endif
         }},
        {"ams_edit_seg_cb",
         [](lv_event_t* e) {
             if (const auto i = helix::ui::event_user_int(e)) {
                 get_ams_edit_overlay().handle_seg_tap(*i);
             }
         }},
        {"ams_edit_seg_hold_cb",
         [](lv_event_t* e) {
             const auto i = helix::ui::event_user_int(e);
             auto& editor = get_ams_edit_overlay();
             if (i && editor.draft_is_multi()) {
                 editor.handle_seg_hold(*i);
                 helix::ui::end_press(e);
             }
         }},
        {"ams_edit_add_color_cb", [](lv_event_t*) { get_ams_edit_overlay().add_color(); }},
        {"ams_edit_translucent_cb",
         [](lv_event_t* e) {
             get_ams_edit_overlay().handle_translucent(
                 lv_obj_has_state(lv_event_get_target_obj(e), LV_STATE_CHECKED));
         }},
        {"ams_edit_color_mode_cb",
         [](lv_event_t* e) {
             get_ams_edit_overlay().handle_color_mode(
                 static_cast<int>(lv_dropdown_get_selected(lv_event_get_target_obj(e))));
         }},
        {"ams_edit_reset_tag_cb",
         [](lv_event_t*) { get_ams_edit_overlay().handle_reset_to_tag(); }},
        {"ams_edit_clear_spool_cb",
         [](lv_event_t*) { get_ams_edit_overlay().show_clear_confirm(); }},
        {"ams_edit_clear_confirm_cb",
         [](lv_event_t*) { get_ams_edit_overlay().handle_clear_confirm(); }},
        {"ams_edit_clear_cancel_cb",
         [](lv_event_t*) { get_ams_edit_overlay().handle_clear_cancel(); }},
        {"ams_edit_new_spool_cb", [](lv_event_t*) { get_ams_edit_overlay().handle_new_spool(); }},
        {"ams_edit_choose_spool_cb",
         [](lv_event_t*) { get_ams_edit_overlay().handle_new_spool(); }},
        {"ams_edit_add_spool_cb", [](lv_event_t*) { get_ams_edit_overlay().handle_save(); }},
        {"ams_edit_add_new_spool_cb",
         [](lv_event_t*) { get_ams_edit_overlay().handle_add_new_spool(); }},
        {"ams_edit_same_filament_cb",
         [](lv_event_t*) { get_ams_edit_overlay().handle_same_filament(); }},
        {"ams_edit_open_filament_cb",
         [](lv_event_t*) { get_ams_edit_overlay().open_brand_panel(); }},
        {"ams_edit_brand_chip_cb",
         [](lv_event_t* e) {
             if (const auto i = helix::ui::event_user_int(e)) {
                 get_ams_edit_overlay().handle_brand_chip(*i);
             }
         }},
        {"ams_edit_product_chip_cb",
         [](lv_event_t* e) {
             if (const auto i = helix::ui::event_user_int(e)) {
                 get_ams_edit_overlay().handle_product_chip(*i);
             }
         }},
        {"ams_edit_panel_confirm_cb",
         [](lv_event_t*) { get_ams_edit_overlay().confirm_brand_panel(); }},
        {"ams_edit_open_lane_cb", [](lv_event_t*) { get_ams_edit_overlay().handle_lane_row(); }},
        {"ams_edit_open_details_cb",
         [](lv_event_t*) { get_ams_edit_overlay().set_page(kPageDetails); }},
        {"ams_edit_link_spoolman_cb",
         [](lv_event_t*) { get_ams_edit_overlay().handle_link_to_spoolman(); }},
        {"ams_edit_lane_chip_cb",
         [](lv_event_t* e) {
             if (const auto i = helix::ui::event_user_int(e)) {
                 get_ams_edit_overlay().switch_lane(*i);
             }
         }},
        {"ams_edit_reapply_spool_cb",
         [](lv_event_t*) { get_ams_edit_overlay().handle_reapply_linked_spool(); }},
        {"ams_edit_unlink_spool_cb",
         [](lv_event_t*) { get_ams_edit_overlay().handle_unlink_disagreeing_spool(); }},
        {"ams_edit_detail_field_changed_cb",
         [](lv_event_t*) {
             auto& editor = get_ams_edit_overlay();
             editor.read_detail_fields();
         }},
        {"ams_edit_weight_cb", [](lv_event_t*) { get_ams_edit_overlay().handle_weight_tap(); }},
        {"ams_edit_material_dd_cb",
         [](lv_event_t* e) {
             get_ams_edit_overlay().handle_option_selected(0, helix::ui::event_selected(e));
         }},
        {"ams_edit_brand_dd_cb",
         [](lv_event_t* e) {
             get_ams_edit_overlay().handle_option_selected(2, helix::ui::event_selected(e));
         }},
        {"ams_edit_product_dd_cb",
         [](lv_event_t* e) {
             get_ams_edit_overlay().handle_option_selected(3, helix::ui::event_selected(e));
         }},
        {"ams_edit_tool_dd_cb",
         [](lv_event_t* e) { get_ams_edit_overlay().handle_tool_selected(event_selected(e)); }},
        {"ams_edit_backup_dd_cb",
         [](lv_event_t* e) { get_ams_edit_overlay().handle_backup_selected(event_selected(e)); }},
        {"ams_edit_print_label_cb",
         [](lv_event_t*) {
#if HELIX_HAS_LABEL_PRINTER
             get_ams_edit_overlay().handle_print_label();
#endif
         }},
        {"ams_edit_scan_qr_cb", [](lv_event_t*) { get_ams_edit_overlay().handle_scan_qr(); }},
        {"ams_edit_picker_search_cb",
         [](lv_event_t* e) {
             const char* text = lv_textarea_get_text(lv_event_get_target_obj(e));
             get_ams_edit_overlay().picker_search_debounce_.schedule(text ? text : "");
         }},
        {"ams_edit_picker_retry_cb",
         [](lv_event_t*) {
             spdlog::info("[AmsEditOverlay] Picker retry requested by user");
             get_ams_edit_overlay().populate_picker();
         }},
    });
}

} // namespace helix::ui
