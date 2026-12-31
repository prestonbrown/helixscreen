// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_edit_overlay.h"

#include "ui_ams_context_menu.h"
#include "ui_ams_detail.h"
#include "ui_ams_device_operations_overlay.h"
#include "ui_ams_edit_filament_panel.h"
#include "ui_ams_lane_settings.h"
#include "ui_button.h"
#include "ui_callback_helpers.h"
#include "ui_color_picker_page.h"
#include "ui_component_keypad.h"
#include "ui_error_reporting.h"
#include "ui_filament_catalog_picker.h"
#include "ui_nav.h"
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
#include "filament_picker_match.h"
#include "filament_variants.h"
#include "format_utils.h"
#include "helix/xml/indexed_subject_pool.h"
#include "klipper_extruder_naming.h"
#include "label_printer_settings.h"
#include "lane_pressure_advance.h"
#include "lane_spool_history.h"
#include "lane_translation.h"
#include "nozzle_size.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "spool_assign.h"
#include "spool_assigned_notice.h"
#include "spool_change.h"
#include "spool_registry.h"
#include "spool_remaining_format.h"
#include "spool_save_queue.h"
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
#include <array>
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
/// ams_edit_brand_fav_<i>: 1 on the Favorites row, which leads with a filled star.
helix::xml::IndexedSubjectPool s_brand_favorite{"ams_edit_brand_fav",
                                                helix::xml::IndexedSubjectPool::Type::Int};
/// ams_edit_product_star_<i>: 0 no star, 1 outline, 2 filled.
helix::xml::IndexedSubjectPool s_product_star{"ams_edit_product_star",
                                              helix::xml::IndexedSubjectPool::Type::Int};
/// The panel's material chips, ams_edit_pick_filter_label_<i>: the common materials, then
/// every other one the catalog has, alphabetically.
helix::xml::IndexedSubjectPool s_filter_labels{"ams_edit_pick_filter_label",
                                               helix::xml::IndexedSubjectPool::Type::String};
/// The color page's record chips: ams_edit_color_chip_label_<i> and ams_edit_color_chip_color_<i>.
helix::xml::IndexedSubjectPool s_color_chip_labels{"ams_edit_color_chip_label",
                                                   helix::xml::IndexedSubjectPool::Type::String};
helix::xml::IndexedSubjectPool s_color_chip_colors{"ams_edit_color_chip_color",
                                                   helix::xml::IndexedSubjectPool::Type::Color};
constexpr size_t kMaxColorChips = 24;
constexpr std::array<const char*, 5> kQuickMaterials{"PLA", "PETG", "ABS", "ASA", "TPU"};

/// The common materials first, in kQuickMaterials order, then the rest alphabetically.
std::vector<std::string> quick_materials_first(std::vector<std::string> names) {
    std::vector<std::string> ordered;
    for (const char* quick : kQuickMaterials) {
        for (auto it = names.begin(); it != names.end(); ++it) {
            if (helix::text_io::equals_ignore_case(*it, quick)) {
                ordered.push_back(std::move(*it));
                names.erase(it);
                break;
            }
        }
    }
    std::sort(names.begin(), names.end(), [](const std::string& a, const std::string& b) {
        return std::lexicographical_compare(
            a.begin(), a.end(), b.begin(), b.end(),
            [](unsigned char x, unsigned char y) { return std::tolower(x) < std::tolower(y); });
    });
    ordered.insert(ordered.end(), std::make_move_iterator(names.begin()),
                   std::make_move_iterator(names.end()));
    return ordered;
}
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

/// The editor's name for the slot it edits: active_place_label(), or the spool
/// target's own label.
std::string editor_lane_label(int slot_index) {
    if (slot_index == AmsEditOverlay::kSpoolTargetSlot) {
        return get_ams_edit_overlay().place_label();
    }
    return helix::ui::active_place_label(slot_index);
}

/// The Clear Lane confirmation. Its buttons are XML callbacks
/// (ams_edit_clear_confirm_cb / ams_edit_clear_cancel_cb).
class ClearLaneModal : public Modal {
  public:
    explicit ClearLaneModal(std::function<void()> on_closed) : on_closed_(std::move(on_closed)) {}
    const char* get_name() const override {
        return "Clear Lane";
    }
    const char* component_name() const override {
        return "ams_clear_lane_modal";
    }
    /// ESC, a backdrop tap and every other close but the dialog's own buttons answer No.
    void on_cancel() override {
        hide(ModalCloseReason::ButtonPress);
        on_closed_();
    }
    void on_dismissed() override {
        on_closed_();
    }

  private:
    std::function<void()> on_closed_;
};

/// "Polymaker PolyTerra", or "Generic PETG": the brand and the product, each left
/// off where the spool's name already says it, then the material unless they name it
/// (or @p with_material is off); the material alone when there is no brand.
std::string product_line_of(const SlotInfo& info, bool with_material = true) {
    const std::string& product = !info.spool_name.empty() ? info.spool_name : info.product_name;
    return helix::compose_filament_label(info.brand, product,
                                         with_material ? info.material : std::string());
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
          [this](const std::string& query) { handle_picker_search(query.c_str()); }),
      pick_search_debounce_([this](const std::string& query) { handle_pick_search(query); }) {}

AmsEditOverlay::~AmsEditOverlay() {
    // Deinitialize subjects first to disconnect observers [L041]
    deinit_subjects();
}

lv_obj_t* AmsEditOverlay::find_widget(const char* name) const {
    return overlay_root_ ? lv_obj_find_by_name(overlay_root_, name) : nullptr;
}

// Pure selection decisions

void AmsEditOverlay::rest_selection() {
    form_.rest_selection(editor_.state.is_new);
}

// Public API

bool AmsEditOverlay::show_for_slot(lv_obj_t* parent, int slot_index, const SlotInfo& initial_info,
                                   IMoonrakerAPI* api, bool open_on_picker) {
    return show_for_place(
        parent, slot_index == kExternalSpoolSlot ? external_place() : lane_place(slot_index), api,
        open_on_picker ? EditorEvent::Entry::List : EditorEvent::Entry::Holder, initial_info);
}

bool AmsEditOverlay::show_for_place(lv_obj_t* parent, SpoolPlace place, IMoonrakerAPI* api,
                                    EditorEvent::Entry entry, std::optional<SlotInfo> initial) {
    const int slot_index = place.slot_index;
    if (ask_before_reopen([=] { show_for_place(parent, place, api, entry, initial); },
                          slot_index)) {
        return true;
    }
    // A save for this slot that outlived its editor has not committed yet;
    // an editor opened now would show, and could save, the pre-save slot.
    if (SpoolSaveQueue::instance().busy(slot_index)) {
        ToastManager::instance().show(ToastSeverity::INFO, lv_tr("Still saving this spool…"), 2500);
        return false;
    }
    SlotInfo initial_info = read_spool_place(place, initial);
    // Every piece of per-session state starts from THIS slot. A picker-entry
    // session never runs enter_editor() up front, so nothing may be left for
    // it to inherit from the previous slot.
    slot_index_ = slot_index;
    place_ = std::move(place);
    api_ = api;
    closed_ = false;
    pending_clear_.reset();
    pending_change_.reset();
    pending_open_ = nullptr;
    // The previous session's lane stops being followed before this one opens.
    lane_observer_.reset();
    backend_observer_.reset();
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
    picker_dropped_ = false;
    spools_from_tracker_ = false;
    picker_search_debounce_.cancel();

    // Always prefer the active screen so the overlay renders above everything
    lv_obj_t* screen = lv_screen_active();
    if (!show(screen ? screen : parent)) {
        spdlog::error("[AmsEditOverlay] Failed to push overlay for slot {}", slot_index);
        return false;
    }
    // After show(): the first one initializes the subjects these write.
    // The list cleared above is not loaded yet: a summary or filter change must not
    // render the previous session's list state before this session's load lands.
    lv_subject_set_int(&picker_state_subject_, 0);
    load_lane_settings();
#if HELIX_HAS_AMS_DEVICE_EXTRAS
    update_measured_row(initial_info);
#endif

    open_lane_page(initial_info, entry);
    observe_lane();

    spdlog::debug(
        "[AmsEditOverlay] Shown for slot {} (spoolman_id={}, brand={}, material={}, status={})",
        slot_index, initial_info.spoolman_id, initial_info.brand, initial_info.material,
        slot_status_to_string(initial_info.status));
    return true;
}

bool AmsEditOverlay::ask_before_reopen(std::function<void()> reopen, int slot) {
    // Another holder asked for over a draft asks first, as the lane strip does.
    if (!subjects_initialized_ || !editor_entered_ || closed_ ||
        screen(editor_) != EditorScreen::Editing) {
        return false;
    }
    if (!is_visible()) {
        // A page covers the draft (the color page, a keypad): the draft stays, and the reopen
        // waits for the user to finish it.
        ToastManager::instance().show(ToastSeverity::INFO,
                                      lv_tr("Save or discard your changes first"), 2500);
        return true;
    }
    EditorEvent elsewhere;
    elsewhere.kind = EditorEvent::Kind::LaneStrip;
    elsewhere.slot = slot;
    elsewhere.busy = SpoolSaveQueue::instance().busy(slot);
    if (!elsewhere.busy) {
        pending_open_ = std::move(reopen);
    }
    dispatch(elsewhere);
    return true;
}

void AmsEditOverlay::start_lane_session(const SlotInfo& info) {
    added_spool_ = {};
    ++session_;
    form_.original = info;
    form_.lane_baseline = info;
    last_held_ = info;
    form_.working = info;
    color_page_open_ = false;
    editor_entered_ = false;
    rest_selection();
    form_.selection_moved = false;
    identity_reset_ = false;
    reset_color_draft();
    tag_.reset();
    linked_fetch_pending_ = false;
    reseed_details_for_spool();
}

void AmsEditOverlay::open_lane_page(const SlotInfo& info, EditorEvent::Entry entry) {
    // Per-session state is set HERE (covered-safe: on_deactivate must not touch it, since it
    // also fires when the QR scanner merely covers us). The editor opens on the state the lane
    // gives, or on the spools list over it.
    EditorEvent open;
    open.kind = EditorEvent::Kind::Open;
    open.read = info;
    open.entry = entry;
    open.generation = AmsState::instance().backend_generation();
    filament_cache_.reset();
    (void)step(editor_, open); // enter_editor() fetches the record, the list loads below
    rest_selection();
    enter_editor();
    // The empty screen's Choose opens the list: it starts loading now.
    if (entry == EditorEvent::Entry::List || screen(editor_) == EditorScreen::Empty) {
        populate_picker();
    }
    lv_subject_set_int(&add_to_spoolman_subject_, 0);
    lv_subject_set_int(&print_label_subject_, 0);
    update_empty_page();
    render();
}

void AmsEditOverlay::observe_lane() {
    lane_observer_.reset();
    backend_observer_.reset();
    // The editor follows changes to the holder from here on, not a difference between what its
    // opener passed and what the backend reads.
    form_.lane_baseline =
        spool_change::read_place(slot_index_, place_.read).value_or(form_.original);
    auto& ams = AmsState::instance();
    if (slot_index_ == kSpoolTargetSlot || !ams.are_subjects_initialized()) {
        return;
    }
    // The external spool has no sensor, but a print uses it up and other screens edit it.
    lane_observer_ = helix::ui::observe<int>(
        slot_index_ == kExternalSpoolSlot ? ams.get_external_spool_color_subject()
                                          : ams.get_slots_version_subject(),
        this, [](AmsEditOverlay* self, int) { self->feed_read(); }, ams.get_subjects_lifetime());
    if (slot_index_ != kExternalSpoolSlot) {
        // A backend replaced under a lane (a printer retarget) is another holder.
        backend_observer_ = helix::ui::observe<int>(
            ams.get_backend_count_subject(), this,
            [](AmsEditOverlay* self, int) { self->feed_read(); }, ams.get_subjects_lifetime());
    }
}

void AmsEditOverlay::feed_read() {
    // Covered (a keypad, the scanner) or closing, the editor stays put; on_activate() catches up
    // when it shows again.
    if (!subjects_initialized_ || !editor_entered_ || !is_visible() || closed_ || !lane_observer_) {
        return;
    }
    const uint64_t generation = AmsState::instance().backend_generation();
    const std::optional<SlotInfo> now = spool_change::read_place(slot_index_, place_.read);
    if (!now && generation == editor_.state.generation) {
        return; // the backend has no such lane
    }
    if (slot_index_ >= 0) {
        refresh_lane_strip();
        refresh_tag_state();
#if HELIX_HAS_AMS_DEVICE_EXTRAS
        if (now && generation == editor_.state.generation) {
            // A scan can still land on the spool while it is open.
            update_measured_row(*now);
        }
#endif
    }
    if (now && generation == editor_.state.generation &&
        now->status == form_.lane_baseline.status &&
        !spool_change::contents_differ(*now, form_.lane_baseline)) {
        return;
    }
    EditorEvent read;
    read.kind = EditorEvent::Kind::Read;
    read.read = now.value_or(form_.lane_baseline);
    read.generation = generation;
    dispatch(read);
    if (!closed_) {
        reload_form();
    }
}

void AmsEditOverlay::reload_form() {
    if (!editor_entered_) {
        return;
    }
    rebuild_option_lists();
    update_ui();
    populate_detail_fields();
    update_empty_page();
}

void AmsEditOverlay::fetch_linked_spool() {
    // Gate on Spoolman availability: firing the fetch on a Spoolman-less
    // printer is one doomed RPC + warn log per overlay open.
    auto* spoolman_subj = lv_xml_get_subject(nullptr, "printer_has_spoolman");
    const bool has_spoolman = spoolman_subj && lv_subject_get_int(spoolman_subj) == 1;
    if (!has_spoolman || form_.working.spoolman_id <= 0 || !api_) {
        return;
    }
    const int spool_id = form_.working.spoolman_id;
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
    if (form_.working.spoolman_id != spool_id) {
        return; // the slot was relinked while this was in flight
    }

    // Identity: the server's record is authoritative for the spool the editor
    // opened on, so it feeds the original (the diff base) and, unless the
    // user already picked or reset an identity, the working copy. A relinked
    // spool already carries its record's identity.
    // A change on its way to that record already says more than this read of it.
    if (form_.original.spoolman_id == spool_id && !save_running()) {
        const bool keep_working = form_.selection_moved || identity_reset_;
        // Where the lane's firmware owns its identity and this record
        // contradicts it, the lane's values stand and the note names the spool.
        const AmsBackend* backend = AmsState::instance().get_backend();
        const bool lane_values_stand = backend && backend->firmware_owns_lane_identity() &&
                                       contradiction_with_spool(form_.original, spool).any();
        if (spool.filament_id > 0) {
            form_.working.spoolman_filament_id = spool.filament_id;
        }
        if (spool.vendor_id > 0) {
            form_.working.spoolman_vendor_id = spool.vendor_id;
        }
        // The record states the filament whole, so an id it no longer carries
        // goes too.
        form_.working.spoolman_orca_filament_id = spool.orca_filament_id;
        std::vector<SlotInfo*> targets{&form_.original};
        if (!keep_working) {
            targets.push_back(&form_.working);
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
                      spool_id, form_.working.brand, form_.working.material);
        // A pick or a reset made before the record landed stays the user's.
        if (!keep_working) {
            rest_selection();
            if (!form_.details_color_set) {
                form_.details_color = form_.working.color_rgb;
            }
        }
    }

    // More fields: the record's values, except a field already typed into.
    const SpoolInfo seed = form_.detail_original;
    const SpoolInfo typed = form_.detail_working;
    form_.detail_original = spool;
    form_.detail_working = spool;
    if (typed.price != seed.price) {
        form_.detail_working.price = typed.price;
    }
    if (typed.location != seed.location) {
        form_.detail_working.location = typed.location;
    }
    if (typed.lot_nr != seed.lot_nr) {
        form_.detail_working.lot_nr = typed.lot_nr;
    }
    if (typed.comment != seed.comment) {
        form_.detail_working.comment = typed.comment;
    }
    form_.details_spool_id = spool_id;
    update_pa_row();

    if (editor_entered_) {
        rebuild_option_lists();
        update_summary();
        update_temp_display();
        populate_detail_fields();
    }
}

void AmsEditOverlay::apply_scanned_spool(const SpoolInfo& spool) {
    // A scanned spool goes in at once, as one picked from the list does; the form keeps what it
    // showed until the spool is in.
    const SlotInfo form = form_.working;
    SlotInfo scanned;
    apply_spool_to_slot(scanned, spool);
    scanned.slot_index = form.slot_index;
    scanned.global_index = form.global_index;
    form_.working = scanned;
    const bool differs = form_.is_dirty();
    SpoolChange change = change_from_form(spool.id > 0 ? SpoolOp::Take : SpoolOp::Untracked);
    form_.working = form;
    if (!differs) {
        return; // the spool already in the lane
    }
    EditorEvent pick;
    pick.kind = EditorEvent::Kind::ListPick;
    pick.tracked = spool.id > 0;
    confirm_change(pick, std::move(change));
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

    // DECLARATIVE_OK: measured layout. The Color tile shows its name only
    // where the row's width leaves room for all of it.
    if (lv_obj_t* edit_row = find_widget("edit_row")) {
        lv_obj_add_event_cb(
            edit_row, [](lv_event_t*) { get_ams_edit_overlay().fit_color_name(); },
            LV_EVENT_SIZE_CHANGED, nullptr);
    }

    spdlog::debug("[AmsEditOverlay] Overlay created");
    return overlay_root_;
}

void AmsEditOverlay::on_ui_destroyed() {}

void AmsEditOverlay::on_dismissed() {
    lane_observer_.reset();
    backend_observer_.reset();
    if (!closed_ && subjects_initialized_) {
        // Taken away other than by Back (home, the navbar, a disconnect, a printer switch).
        EditorEvent left;
        left.kind = EditorEvent::Kind::Left;
        for (const EditorEffect& effect : step(editor_, left)) {
            if (effect.kind == EditorEffect::Kind::Toast) {
                show_toast(effect);
            }
        }
    }
    closed_ = true;
    close_identity_dialog();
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
        if (!linked_fetch_pending_ && form_.details_spool_id != form_.working.spoolman_id) {
            fetch_linked_spool();
        }
        if (!recents_pending_ && !recents_loaded_) {
            fetch_recents();
        }
        // The spools list's load died with the cover too.
        if (picker_dropped_) {
            populate_picker();
        }
        // The holder may have filled or run out while the editor was covered.
        feed_read();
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
        picker_dropped_ = picker_pending_;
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
        UI_MANAGED_SUBJECT_INT(add_to_spoolman_subject_, 0, "ams_edit_add_to_spoolman", subjects_);
        UI_MANAGED_SUBJECT_INT(adding_subject_, 0, "ams_edit_adding", subjects_);
        UI_MANAGED_SUBJECT_INT(print_label_subject_, 0, "ams_edit_print_label", subjects_);
        UI_MANAGED_SUBJECT_INT(dirty_subject_, 0, "ams_edit_dirty", subjects_);
        UI_MANAGED_SUBJECT_INT(save_ready_subject_, 1, "ams_edit_save_ready", subjects_);
        UI_MANAGED_SUBJECT_INT(changed_filament_subject_, 0, "ams_edit_changed_filament",
                               subjects_);
        UI_MANAGED_SUBJECT_INT(changed_color_subject_, 0, "ams_edit_changed_color", subjects_);
        UI_MANAGED_SUBJECT_INT(changed_remaining_subject_, 0, "ams_edit_changed_remaining",
                               subjects_);
        s_lane_colors.ensure_size(kMaxLaneChips);
        s_lane_labels.ensure_size(kMaxLaneChips);
        UI_MANAGED_SUBJECT_INT(brand_count_subject_, 0, "ams_edit_brand_count", subjects_);
        UI_MANAGED_SUBJECT_INT(brand_selected_subject_, -1, "ams_edit_brand_selected", subjects_);
        UI_MANAGED_SUBJECT_INT(product_count_subject_, 0, "ams_edit_product_count", subjects_);
        UI_MANAGED_SUBJECT_INT(product_selected_subject_, -1, "ams_edit_product_selected",
                               subjects_);
        UI_MANAGED_SUBJECT_INT(pick_filter_subject_, -1, "ams_edit_pick_filter", subjects_);
        UI_MANAGED_SUBJECT_STRING(pick_no_detail_subject_, pick_no_detail_buf_, "",
                                  "ams_edit_pick_no_detail", subjects_);
        UI_MANAGED_SUBJECT_INT(pick_no_star_subject_, 0, "ams_edit_pick_no_star", subjects_);
        UI_MANAGED_SUBJECT_INT(pick_asking_subject_, 0, "ams_edit_pick_asking", subjects_);
        UI_MANAGED_SUBJECT_STRING(pick_prompt_subject_, pick_prompt_buf_, "",
                                  "ams_edit_pick_prompt", subjects_);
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
        UI_MANAGED_SUBJECT_INT(color_name_fits_subject_, 1, "ams_edit_color_name_fits", subjects_);
        s_recent_colors.ensure_size(swatch_cap());
        UI_MANAGED_SUBJECT_INT(recent_count_subject_, 0, "ams_edit_recent_count", subjects_);
        // The color dots (ams_edit_color_dots.xml).
        s_seg_colors.ensure_size(kMaxColors);
        UI_MANAGED_SUBJECT_INT(multi_capable_subject_, 0, "ams_edit_multi_capable", subjects_);
        s_color_chip_labels.ensure_size(kMaxColorChips);
        s_color_chip_colors.ensure_size(kMaxColorChips);
        UI_MANAGED_SUBJECT_INT(color_chip_count_subject_, 0, "ams_edit_color_chip_count",
                               subjects_);
        UI_MANAGED_SUBJECT_INT(color_chip_selected_subject_, -1, "ams_edit_color_chip_selected",
                               subjects_);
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
        UI_MANAGED_SUBJECT_STRING(draft_note_subject_, draft_note_buf_, "", "ams_edit_draft_note",
                                  subjects_);
        UI_MANAGED_SUBJECT_INT(not_loaded_subject_, 0, "ams_edit_not_loaded", subjects_);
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
        UI_MANAGED_SUBJECT_INT(runout_card_switch_subject_, 0, "ams_edit_runout_card_switch",
                               subjects_);
        UI_MANAGED_SUBJECT_INT(lane_tap_subject_, 0, "ams_edit_lane_tap", subjects_);
        UI_MANAGED_SUBJECT_INT(pa_row_visible_subject_, 0, "ams_edit_pa_row_visible", subjects_);
        UI_MANAGED_SUBJECT_INT(pa_set_subject_, 0, "ams_edit_pa_set", subjects_);
        UI_MANAGED_SUBJECT_STRING(pa_value_subject_, pa_value_buf_, "", "ams_edit_pa_value",
                                  subjects_);
        UI_MANAGED_SUBJECT_STRING(pa_note_subject_, pa_note_buf_, "", "ams_edit_pa_note",
                                  subjects_);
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
        s_brand_favorite.reclaim();
        s_product_star.reclaim();
        s_lane_colors.reclaim();
        s_lane_labels.reclaim();
        s_lane_filled.reclaim();
        s_brand_labels.reclaim();
        s_product_labels.reclaim();
        s_product_details.reclaim();
        s_filter_labels.reclaim();
        s_color_chip_labels.reclaim();
        s_color_chip_colors.reclaim();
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
                  material_payload(form_.sel.family, form_.sel.variant));
    fill_dropdown("dropdown_brand", brand_options_, form_.sel.brand);
    fill_dropdown("dropdown_product", product_options_, form_.sel.product_id);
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
    const std::string selected = material_payload(form_.sel.family, form_.sel.variant);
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
        material.insert(material.begin(),
                        {form_.sel.family.empty()
                             ? std::string(lv_tr("Not set"))
                             : filament::compose_family_type(form_.sel.family, form_.sel.variant),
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
    bool brand_known = helix::text_io::equals_ignore_case(form_.sel.brand, "Generic");
    for (const auto& brand : ordered) {
        if (helix::text_io::equals_ignore_case(brand, "Generic")) {
            continue; // already leads the list
        }
        brands.push_back({brand, brand, false});
        if (helix::text_io::equals_ignore_case(brand, form_.sel.brand)) {
            brand_known = true;
        }
    }
    if (!brand_known) {
        brands.insert(brands.begin() + 1, {form_.sel.brand, form_.sel.brand, false});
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
    if (!helix::text_io::equals_ignore_case(form_.sel.brand, "Generic")) {
        for (const auto* ef : catalog_->products_for_brand(form_.sel.brand)) {
            if (printer::type_allowed(allowed, ef->type)) {
                products.push_back({ef->name, ef->id, false});
            }
        }
        // Firmware that names the product without a catalog id (the CFS fork's
        // NAME) opens on the line of that name, or on the name itself when the
        // catalog has none. Only the slot's own product: once the user moves
        // the selection, the name describes what was there before.
        const bool named_without_id = !form_.selection_moved && form_.sel.product_id.empty() &&
                                      !form_.working.product_name.empty();
        bool name_listed = false;
        if (named_without_id) {
            for (const auto& option : products) {
                if (helix::text_io::equals_ignore_case(option.label, form_.working.product_name)) {
                    form_.sel.product_id = option.payload;
                    name_listed = true;
                    break;
                }
            }
            if (!name_listed) {
                products.insert(products.begin(), {form_.working.product_name, {}, false});
            }
        }
        // An unresolved saved product still shows (selected) so an untouched
        // open+save keeps it.
        bool product_known = form_.sel.product_id.empty();
        for (const auto& option : products) {
            if (option.payload == form_.sel.product_id) {
                product_known = true;
                break;
            }
        }
        if (!product_known) {
            const std::string label = form_.working.product_name.empty()
                                          ? form_.sel.product_id
                                          : form_.working.product_name;
            products.insert(products.begin(), {label, form_.sel.product_id, false});
        }
    }
    if (!products.empty()) {
        products.push_back({lv_tr("Other…"), {}, false});
    }
    product_options_ = std::move(products);
    lv_subject_set_int(&product_hidden_subject_,
                       helix::text_io::equals_ignore_case(form_.sel.brand, "Generic") ? 1 : 0);
    // Material shows where no product says it; Type where it has variants.
    lv_subject_set_int(&no_product_subject_,
                       form_.sel.product_id.empty() || form_.sel.family.empty() ? 1 : 0);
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
            catalog_sheet_ = std::make_unique<FilamentCatalogPickerOverlay>();
        }
        catalog_sheet_->set_seed_vendor(
            option.favorites
                ? std::optional<std::string>(FilamentCatalogSelector::favorites_vendor())
                : std::nullopt);
        catalog_sheet_->open(lv_screen_active(), form_.sel.family, firmware_materials(),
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
        // A precise type: its family and variant at once.
        if (helix::text_io::equals_ignore_case(
                option.payload, material_payload(form_.sel.family, form_.sel.variant))) {
            return;
        }
        const auto [family, variant] = split_material_payload(option.payload);
        if (!helix::text_io::equals_ignore_case(family, form_.sel.family)) {
            form_.sel = SpoolForm::apply_family_change(form_.sel, family, *catalog_);
        }
        form_.sel.variant = variant;
        form_.sel.product_id.clear(); // the product described the old material
        break;
    }
    case 2:
        if (helix::text_io::equals_ignore_case(option.payload, form_.sel.brand)) {
            return;
        }
        form_.sel.brand = option.payload;
        form_.sel.product_id.clear(); // lines are per-brand
        break;
    case 3:
        if (option.payload == form_.sel.product_id) {
            return;
        }
        form_.sel.product_id = option.payload;
        // A product carries its material and type.
        if (const auto* ef =
                option.payload.empty() ? nullptr : catalog_->resolve_id(option.payload)) {
            form_.sel.family = filament::display_family(ef->type);
            form_.sel.variant = filament::variant_label(ef->type, form_.sel.family);
        }
        break;
    default:
        return;
    }
    selection_changed();
}

void AmsEditOverlay::selection_changed() {
    form_.selection_moved = true;
    rebuild_option_lists();
    update_summary();
    update_temp_display();
    render();
}

// The editor's state on screen

void AmsEditOverlay::dispatch(const EditorEvent& event) {
    if (event.kind == EditorEvent::Kind::Dismiss) {
        pending_open_ = nullptr;
    }
    const std::vector<EditorEffect> effects = step(editor_, event);
    if (editor_.state.question != EditorQuestion::DifferentFilament) {
        // Answered, or the draft it asked about is gone: the change waits only for a Submit.
        close_identity_dialog();
        if (std::none_of(effects.begin(), effects.end(), [](const EditorEffect& effect) {
                return effect.kind == EditorEffect::Kind::Submit;
            })) {
            pending_change_.reset();
        }
    }
    for (const EditorEffect& effect : effects) {
        switch (effect.kind) {
        case EditorEffect::Kind::LoadList:
            populate_picker();
            break;
        case EditorEffect::Kind::FetchRecord:
            if (!linked_fetch_pending_) {
                fetch_linked_spool();
            }
            break;
        case EditorEffect::Kind::Ask:
            if (effect.question == EditorQuestion::Discard) {
                ask_discard();
            } else if (effect.question == EditorQuestion::DifferentFilament) {
                ask_identity();
            } else if (effect.question == EditorQuestion::Remove) {
                show_clear_modal();
            }
            break;
        case EditorEffect::Kind::Close:
            if (event.kind == EditorEvent::Kind::Saved) {
                // The queue's toast over the next screen says how it went. By its root: another
                // panel may cover it by now.
                closed_ = true;
                close();
            } else {
                spdlog::debug("[AmsEditOverlay] Back on editor - closing");
                form_.working = form_.original;
                close_editor();
            }
            return;
        case EditorEffect::Kind::Submit:
            submit_pending(effect);
            break;
        case EditorEffect::Kind::SwitchHolder:
            if (auto reopen = std::exchange(pending_open_, nullptr)) {
                reopen();
            } else {
                move_to_lane(effect.slot);
            }
            return;
        case EditorEffect::Kind::Toast:
            show_toast(effect);
            break;
        }
    }
    render();
}

void AmsEditOverlay::show_toast(const EditorEffect& effect) {
    const std::string place = editor_lane_label(slot_index_);
    std::string text;
    switch (effect.toast) {
    case EditorEffect::ToastKind::StillSaving:
        text = lv_tr("Still saving this spool…");
        break;
    case EditorEffect::ToastKind::NotSaved:
        text = place.empty() ? std::string(lv_tr("Changes not saved"))
                             : fmt::format(fmt::runtime(lv_tr("{}: changes not saved")), place);
        break;
    case EditorEffect::ToastKind::DraftDropped:
        text = fmt::format(
            fmt::runtime(lv_tr("{} now holds {}; your changes to {} were not saved.")), place,
            product_line_of(form_.lane_baseline), product_line_of(effect.dropped));
        break;
    }
    ToastManager::instance().show(ToastSeverity::WARNING, text.c_str(), 4000);
}

void AmsEditOverlay::open_sub(SubScreen sub) {
    if (editor_.state.sub == sub) {
        render();
        return;
    }
    if (editor_.state.sub != SubScreen::None) {
        close_sub();
    }
    if (sub == SubScreen::None) {
        return;
    }
    EditorEvent open;
    open.kind = sub == SubScreen::List ? EditorEvent::Kind::OpenList : EditorEvent::Kind::OpenPage;
    open.page = sub;
    dispatch(open);
}

void AmsEditOverlay::close_sub() {
    if (editor_.state.sub == SubScreen::None) {
        return;
    }
    EditorEvent back;
    back.kind = EditorEvent::Kind::Back;
    dispatch(back);
}

void AmsEditOverlay::render() {
    if (!subjects_initialized_) {
        return;
    }
    const EditorState& state = editor_.state;
    const EditorScreen shown = screen(editor_);
    int page = shown == EditorScreen::Empty ? kPageEmpty : kPageSummary;
    switch (state.sub) {
    case SubScreen::List:
        page = kPageList;
        break;
    case SubScreen::Filament:
        page = kPageFilament;
        break;
    case SubScreen::Lane:
        page = kPageLane;
        break;
    case SubScreen::Details:
        page = kPageDetails;
        break;
    case SubScreen::None:
        break;
    }
    const bool adding = state.is_new;
    lv_subject_set_int(&adding_subject_, adding ? 1 : 0);
    const bool dirty = !adding && form_.is_dirty();
    lv_subject_set_int(&dirty_subject_, dirty ? 1 : 0);
    // Save stays disabled until the draft says what the filament is, and the note says why.
    const SaveBlock block = save_block(editor_);
    lv_subject_set_int(&save_ready_subject_, block == SaveBlock::None ? 1 : 0);
    const char* note =
        block == SaveBlock::Filament   ? lv_tr("Choose a filament to save this.")
        : block == SaveBlock::Color    ? lv_tr("Choose a color to save this.")
        : block == SaveBlock::Material ? lv_tr("Choose a material to save this.")
        : block == SaveBlock::LeftLane
            ? lv_tr("This spool is no longer here. Discard, put it back, then edit it.")
        : adding ? lv_tr("Not saved until you tap Save")
        : dirty  ? lv_tr("Changes not saved")
                 : lv_tr("Not loaded");
    // A spool assigned to a lane whose sensor reads it out: the summary still shows it.
    const bool not_loaded = shown == EditorScreen::Showing && slot_index_ >= 0 &&
                            form_.lane_baseline.status == SlotStatus::EMPTY;
    lv_subject_set_int(&not_loaded_subject_, not_loaded ? 1 : 0);
    if (std::strcmp(draft_note_buf_, note) != 0) {
        lv_subject_set_string(&draft_note_subject_, note);
    }
    render_save_line(shown);
    // A new spool is new whole: no field of it reads as changed.
    const SpoolForm::ChangedFields changed =
        dirty ? form_.changed_fields() : SpoolForm::ChangedFields{};
    lv_subject_set_int(&changed_filament_subject_, changed.filament ? 1 : 0);
    lv_subject_set_int(&changed_color_subject_, changed.color ? 1 : 0);
    lv_subject_set_int(&changed_remaining_subject_, changed.remaining ? 1 : 0);
    if (!dirty && !adding) {
        // The checkbox is per Save: it never carries over to the next change.
        lv_subject_set_int(&print_label_subject_, 0);
    }
    const bool page_changed = lv_subject_get_int(&page_subject_) != page;
    if (page_changed) {
        lv_subject_set_int(&page_subject_, page);
    }
    update_page_title();
    if (page_changed && (page == kPageFilament || page == kPageSummary)) {
        // The color row is measured at the width it shows at.
        size_color_row();
    }
}

void AmsEditOverlay::update_page_title() {
    const int page = lv_subject_get_int(&page_subject_);
    std::string title;
    switch (page) {
    case kPageList:
        // Named as the button that opens it: the user's spools, whichever goes in.
        title = lv_tr("My Spools");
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
        // The place the spool is in, or the new spool going in.
        title =
            editor_.state.is_new ? std::string(lv_tr("New Spool")) : editor_lane_label(slot_index_);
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
    const bool continues = backup_row && form_.lane_working.backup >= 0 &&
                           (kind == printer::EndlessSpoolStatusKind::On ||
                            kind == printer::EndlessSpoolStatusKind::OnWithoutBackup);
    const std::string backup_lane = form_.lane_working.backup >= 0
                                        ? lane_label(noun, form_.lane_working.backup)
                                        : std::string();

    // The summary's row: "Lane Settings" over "Assigned T0 · Pauses on runout".
    // The XML shows it only where a lane setting can change or a runout is stated.
    // The tool number is the lane's mapping, which G-code T0 loads; on a rig of
    // several heads it names no head.
    std::string line;
    if (tool_row) {
        line = form_.lane_working.tool >= 0 ? fmt::format(fmt::runtime(lv_tr("Assigned {}")),
                                                          tool_label(form_.lane_working.tool))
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
    // The lane's own pressure advance lives on the lane page, so a lane that keeps a K opens
    // it; the unit's Endless Spool switch is then one tap further, on that page's runout card.
    const bool lane_page_edits =
        tool_editable || backup_editable || lv_subject_get_int(&pa_row_visible_subject_) == 1;
    const spool_assign::LaneTap tap = spool_assign::lane_tap(lane_page_edits, refill_switchable);
    lv_subject_set_int(&lane_tap_subject_, static_cast<int>(tap));
    lv_subject_set_int(&runout_card_switch_subject_,
                       tap == spool_assign::LaneTap::LanePage && refill_switchable ? 1 : 0);
    // A row that opens the unit's Endless Spool switch is named for it; every other
    // row, whether it opens the lane's page or nothing, is the lane's settings.
    const std::string title =
        tap == spool_assign::LaneTap::RefillToggle
            ? std::string(lv_tr("Endless Spool"))
            : fmt::format(fmt::runtime(lv_tr("{} Settings")), noun_text(noun));
    snprintf(lane_title_buf_, sizeof(lane_title_buf_), "%s", title.c_str());
    lv_subject_set_string(&lane_title_subject_, lane_title_buf_);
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
        open_sub(SubScreen::Lane);
        break;
    case spool_assign::LaneTap::RefillToggle:
        // The unit's own switch for the feature.
        get_ams_device_operations_overlay().show(lv_screen_active());
        break;
    case spool_assign::LaneTap::None:
        break;
    }
}

void AmsEditOverlay::handle_runout_card() {
    if (lv_subject_get_int(&runout_card_switch_subject_) == 1) {
        get_ams_device_operations_overlay().show(lv_screen_active());
    }
}

void AmsEditOverlay::update_empty_page() {
    if (!subjects_initialized_) {
        return;
    }
    const std::string lane = editor_lane_label(slot_index_);
    // The lane's own sensor decides: a lane that reads filament is not empty, it is undescribed.
    const bool holds_filament = slot_status_reports_filament(form_.original.status).value_or(false);
    const std::string title = fmt::format(
        fmt::runtime(holds_filament ? lv_tr("{} has no filament type set") : lv_tr("{} is empty")),
        lane);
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
        slot_has_colour(last) ? helix::ams::slot_color_name(last.color_rgb, last.translucent)
                              : std::string());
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
    if (!subjects_initialized_ || save_running()) {
        return;
    }
    // The list leaves the draft alone: Back from it returns to the state it was opened over.
    open_sub(SubScreen::List);
}

void AmsEditOverlay::start_new(const SlotInfo* from) {
    if (!subjects_initialized_ || save_running()) {
        return;
    }
    // A spool going in, full and 1 kg until the form says otherwise. Back from it asks before
    // dropping it.
    EditorEvent start;
    start.kind = from ? EditorEvent::Kind::SameAsLast : EditorEvent::Kind::New;
    if (from) {
        start.last = *from;
    }
    dispatch(start);
    if (!editor_.state.is_new) {
        return;
    }
    added_spool_ = {};
    lv_subject_set_int(&add_to_spoolman_subject_, 0);
    lv_subject_set_int(&print_label_subject_, 0);
    rebuild_option_lists();
    update_ui();
}

void AmsEditOverlay::handle_start_new_spool() {
    start_new(nullptr);
}

void AmsEditOverlay::handle_same_filament() {
    // The form as a new, full spool of the filament the lane last held.
    start_new(&last_held_);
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
    EditorEvent remove;
    remove.kind = EditorEvent::Kind::Remove;
    dispatch(remove);
}

void AmsEditOverlay::show_clear_modal() {
    const std::string title =
        fmt::format(fmt::runtime(lv_tr("Clear {}?")), editor_lane_label(slot_index_));
    snprintf(clear_title_buf_, sizeof(clear_title_buf_), "%s", title.c_str());
    lv_subject_set_string(&clear_title_subject_, clear_title_buf_);
    // Pre-checked only when the spool's own weight says it is all but gone: a
    // lane that reads empty may hold a full spool that was never loaded.
    // The change is built now, from the lane the question describes: another spool going in
    // behind the question is never the one cleared or archived.
    pending_clear_ = clear_from_form();
    const int archive_home = lane_spool_archive_home();
    const bool can_archive = archive_home != 0;
    lv_subject_set_int(&clear_can_archive_subject_, archive_home);
    const bool nearly_empty = can_archive && form_.original.remaining_weight_g >= 0 &&
                              form_.original.remaining_weight_g < spool_assign::kArchiveBelowGrams;
    lv_subject_set_int(&clear_archive_subject_, nearly_empty ? 1 : 0);
    if (!Modal::show_owned(
            std::make_unique<ClearLaneModal>([] { get_ams_edit_overlay().drop_clear_question(); }),
            lv_screen_active())) {
        spdlog::error("[AmsEditOverlay] Failed to show ams_clear_lane_modal");
    }
}

void AmsEditOverlay::handle_clear_cancel() {
    // The button that called this sits in the topmost modal: the confirmation.
    Modal::hide(Modal::get_top(), ModalCloseReason::ButtonPress);
    drop_clear_question();
}

void AmsEditOverlay::drop_clear_question() {
    if (pending_clear_ && pending_clear_->slot_index == slot_index_ && !closed_) {
        EditorEvent dismiss;
        dismiss.kind = EditorEvent::Kind::Dismiss;
        dispatch(dismiss);
    }
    pending_clear_.reset();
}

void AmsEditOverlay::handle_clear_confirm() {
    Modal::hide(Modal::get_top(), ModalCloseReason::ButtonPress);
    // A confirmation left open while the editor closed or moved to another
    // lane answers nothing.
    std::optional<SpoolChange> change = std::exchange(pending_clear_, std::nullopt);
    if (!change || closed_ || change->slot_index != slot_index_ ||
        editor_.state.question != EditorQuestion::Remove) {
        spdlog::info("[AmsEditOverlay] Clear confirmation outlived its session; ignored");
        return;
    }
    EditorEvent answer;
    // A target is no lane: its owner clears it, never the backend.
    answer.kind =
        slot_index_ == kSpoolTargetSlot ? EditorEvent::Kind::Dismiss : EditorEvent::Kind::Confirm;
    if (lv_subject_get_int(&clear_archive_subject_) == 1) {
        change->archive = spool_link_of(change->base);
    }
    spdlog::info("[AmsEditOverlay] Clear spool for slot {}", change->slot_index);
    pending_change_ = std::move(*change);
    dispatch(answer);
}

void AmsEditOverlay::populate_picker() {
    if (!overlay_root_) {
        return;
    }
    picker_search_debounce_.cancel();
    picker_dropped_ = false;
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

void AmsEditOverlay::refresh_spool_list() {
    if (!overlay_root_ || editor_.state.sub != SubScreen::List ||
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
        spools_from_tracker_ ? spool_assign::spool_key(spool_link_of(form_.original)) : 0;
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
        const int held_by = spool_key != 0 && in_use.count(spool_key) > 0
                                ? spool_change::lane_holding_spool(spool.link(), slot_index_)
                                : -1;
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

        helix::ui::set_row_label_text(item, "row_name", spool.list_name().c_str());
        std::string detail;
        if (spool.id > 0) {
            detail = "#" + std::to_string(spool.id);
        }
        // An unused spool reads "Full"; a used one, what is left; one whose weight
        // nobody knows, nothing.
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
                canvas, total > 0 && spool.remaining_known()
                            ? static_cast<float>(spool.remaining_weight_g / total)
                            : 1.0f);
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

void AmsEditOverlay::handle_row_use(size_t row) {
    if (save_running() || row >= listed_.size()) {
        return;
    }
    const size_t index = listed_[row].index;
    const SpoolPick chosen{cached_spools_[index], index < history_entries_.size()
                                                      ? history_entries_[index].catalog_id
                                                      : std::string()};
    spdlog::info("[AmsEditOverlay] Use spool {} ('{}') for slot {}", chosen.spool.id,
                 chosen.spool.display_name(), slot_index_);
    // The form keeps what it showed until the spool is in: a refused pick leaves it as it was.
    SpoolChange change = pick_change(change_here(), form_, chosen, catalog_ ? &*catalog_ : nullptr);
    EditorEvent pick;
    pick.kind = EditorEvent::Kind::ListPick;
    pick.tracked = chosen.spool.id > 0;
    confirm_change(pick, std::move(change));
}

void AmsEditOverlay::apply_catalog_pick(const helix::printer::EffectiveFilament& ef) {
    const std::string family = filament::display_family(ef.type);
    const std::string variant = filament::variant_label(ef.type, family);
    // Re-picking what is already selected is a no-op, like the dropdowns.
    if (family == form_.sel.family && variant == form_.sel.variant && ef.brand == form_.sel.brand &&
        ef.id == form_.sel.product_id) {
        return;
    }
    form_.sel.family = family;
    form_.sel.variant = variant;
    form_.sel.brand = ef.brand;
    form_.sel.product_id = ef.id;
    selection_changed();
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
    const bool starrable = catalog_ && !form_.sel.product_id.empty() &&
                           !helix::text_io::equals_ignore_case(form_.sel.brand, "Generic") &&
                           catalog_->resolve_id(form_.sel.product_id) != nullptr;
    const int state = !starrable                                                     ? 0
                      : helix::filament_favorites::is_favorite(form_.sel.product_id) ? 2
                                                                                     : 1;
    lv_subject_set_int(&star_state_subject_, state);
}

void AmsEditOverlay::handle_star_toggle() {
    if (lv_subject_get_int(&star_state_subject_) == 0) {
        return;
    }
    helix::filament_favorites::toggle_favorite(form_.sel.product_id);
    // The Brand list's Favorites entry and the spool tiles follow the change.
    rebuild_option_lists();
}

void AmsEditOverlay::handle_spool_tile(size_t slot) {
    if (save_running() || slot >= spool_tiles_.size()) {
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
    if (save_running() || index >= common.size() || !catalog_) {
        return;
    }
    const auto& pick = common[index];
    SpoolEditSelection picked = SpoolForm::apply_family_change(form_.sel, pick.material, *catalog_);
    picked.brand = "Generic";
    form_.sel = picked;
    set_draft_colors({pick.rgb});
    selection_changed();
}

void AmsEditOverlay::stage_assign_form() {
    // Assign Spool's form describes the spool going in, the values it rests
    // on included.
    form_.stage_shown_selection(loaded_catalog());
    form_.stage_pending_color();
}

void AmsEditOverlay::handle_assign_local() {
    if (save_running()) {
        return;
    }
    stage_assign_form();
    // The lane leaves whatever tracked spool it held: it now holds one no
    // tracker knows.
    if (has_tracked_spool(form_.working)) {
        form_.working.clear_spoolman_link();
    }
    save_change(saved_change(SpoolOp::Untracked));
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
                rebuild_option_lists();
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
    SlotInfo shown = form_.working;
    if (form_.selection_moved && catalog_) {
        shown.material = SpoolForm::selected_type(form_.sel, *catalog_);
        shown.brand = form_.sel.brand;
        const auto* ef =
            form_.sel.product_id.empty() ? nullptr : catalog_->resolve_id(form_.sel.product_id);
        shown.product_name = ef ? ef->name : std::string();
    }
    if (form_.details_color_set) {
        shown.color_rgb = form_.details_color;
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
    form_.reseed_details();
}

void AmsEditOverlay::enter_editor() {
    catalog_ = printer::FilamentCatalog::load_full();
    editor_entered_ = true;

    populate_editor_view();
    refresh_tag_state();
    if (!recents_loaded_ && !recents_pending_) {
        fetch_recents();
    }
    // Linked slots: one fetch refreshes the identity and the More fields.
    if (!linked_fetch_pending_ && form_.details_spool_id != form_.working.spoolman_id) {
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

void AmsEditOverlay::fit_color_name() {
    // DECLARATIVE_OK: measured layout. With its name the Color tile may grow
    // as wide as the Remaining field is beside the nameless tile; a name that
    // needs more is dropped whole, never cut.
    if (!subjects_initialized_ || !overlay_root_) {
        return;
    }
    lv_obj_t* row = find_widget("edit_row");
    lv_obj_t* filament = find_widget("filament_field");
    lv_obj_t* remaining = find_widget("remaining_field");
    lv_obj_t* tile = find_widget("color_tile");
    lv_obj_t* label = find_widget("color_tile_name");
    lv_obj_t* swatch = find_widget("color_tile_swatch");
    lv_obj_t* chevron = find_widget("color_tile_chevron");
    if (!row || !filament || !remaining || !tile || !label || !swatch || !chevron) {
        return;
    }
    const int32_t row_width = lv_obj_get_content_width(row);
    // A hidden page measures 0 wide; the last decision stands until it shows.
    if (row_width <= 0) {
        return;
    }
    const int32_t tile_gap = lv_obj_get_style_pad_column(tile, LV_PART_MAIN);
    const int32_t nameless =
        std::max(lv_obj_get_style_min_width(tile, LV_PART_MAIN),
                 lv_obj_get_style_pad_left(tile, LV_PART_MAIN) +
                     lv_obj_get_style_pad_right(tile, LV_PART_MAIN) +
                     2 * lv_obj_get_style_border_width(tile, LV_PART_MAIN) +
                     lv_obj_get_width(swatch) + tile_gap + lv_obj_get_width(chevron));
    const int32_t shared =
        row_width - 2 * lv_obj_get_style_pad_column(row, LV_PART_MAIN) - nameless;
    const int32_t grow_filament = lv_obj_get_style_flex_grow(filament, LV_PART_MAIN);
    const int32_t grow_remaining = lv_obj_get_style_flex_grow(remaining, LV_PART_MAIN);
    if (shared <= 0 || grow_filament + grow_remaining <= 0) {
        return;
    }
    const int32_t remaining_width = shared * grow_remaining / (grow_filament + grow_remaining);
    lv_point_t size{};
    lv_text_get_size(&size, lv_subject_get_string(&color_name_subject_),
                     lv_obj_get_style_text_font(label, LV_PART_MAIN),
                     lv_obj_get_style_text_letter_space(label, LV_PART_MAIN), 0, LV_COORD_MAX,
                     LV_TEXT_FLAG_NONE);
    const int fits = nameless + tile_gap + size.x <= remaining_width ? 1 : 0;
    if (lv_subject_get_int(&color_name_fits_subject_) != fits) {
        lv_subject_set_int(&color_name_fits_subject_, fits);
    }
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
    // The page subject is C++-owned, so it keeps its value across the rebuild and the fresh
    // widgets bind to the right page on their own. What does not survive is the content each
    // page populates on entry.
    populate_editor_view();
    refresh_tag_state();
    refresh_spool_list();
    spdlog::debug("[AmsEditOverlay] Repopulated");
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
        // A new spool is what the form's selection says once one is picked.
        if (shown.material.empty() && editor_.state.is_new && form_.selection_moved && catalog_) {
            shown.material = SpoolForm::selected_type(form_.sel, *catalog_);
            shown.brand = form_.sel.brand;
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
        SlotInfo drawn = form_.working;
        const std::vector<uint32_t> colors = form_.draft_colors();
        drawn.color_rgb = colors.front();
        drawn.multi_color_hexes =
            colors.size() >= 2 ? SpoolForm::join_color_list(colors) : std::string();
        drawn.color_mode = colors.size() >= 2 ? form_.draft_mode() : std::string();
        drawn.translucent = form_.draft_translucent();
        spool_canvas_set_filament(spool, drawn);
        ui_spool_canvas_set_fill_level(spool, static_cast<float>(pct) / 100.0f);
    }

    refresh_lane_strip();
    update_header_and_panel();
    update_tag_badges();
    update_tag_reset();
    refresh_spool_list();
    render();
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
        open_sub(SubScreen::Filament);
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
    const bool lane_described = !form_.working.material.empty() || !form_.working.brand.empty();
    if (lane_described) {
        note(form_.sel.brand);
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
    panel_brand_order_.clear();
    const std::vector<std::string> all = catalog_->all_brands();
    for (const std::string& brand : first) {
        for (const std::string& known : all) {
            if (helix::text_io::equals_ignore_case(known, brand)) {
                panel_brand_order_.push_back(known);
                break;
            }
        }
    }
    for (const std::string& known : all) {
        bool listed = false;
        for (const std::string& have : panel_brand_order_) {
            listed = listed || helix::text_io::equals_ignore_case(have, known);
        }
        if (!listed) {
            panel_brand_order_.push_back(known);
        }
    }
    brand_panel_confirmed_ = false;
    clear_save_problem();
    pick_search_debounce_.cancel();
    panel_query_.clear();
    panel_material_.clear();
    lv_subject_set_int(&pick_filter_subject_, -1);
    panel_brand_ = -1;
    panel_product_ = -1;
    panel_products_.clear();
    panel_other_shown_ = false;
    stop_material_question();
    lv_subject_set_int(&product_selected_subject_, -1);
    lv_subject_set_int(&brand_selected_subject_, -1);
    rebuild_panel_brands();
    lv_subject_set_int(&product_count_subject_, 0);
    // An unset lane starts on the favorites, else on nothing; a described one shows its
    // brand and product marked.
    if (!lane_described && !panel_brands_.empty() && panel_brands_.front().empty()) {
        handle_brand_chip(0);
    }
    if (lane_described) {
        const std::string type = SpoolForm::selected_type(form_.sel, *catalog_);
        const std::string name = !form_.working.spool_name.empty() ? form_.working.spool_name
                                                                   : form_.working.product_name;
        for (size_t i = 0; i < panel_brands_.size(); ++i) {
            if (panel_brands_[i].empty() ||
                !helix::text_io::equals_ignore_case(panel_brands_[i], form_.sel.brand)) {
                continue;
            }
            handle_brand_chip(static_cast<int>(i));
            int found = -1;
            for (size_t p = 0; p < panel_products_.size() && found < 0; ++p) {
                const auto& ef = *panel_products_[p];
                if (!form_.sel.product_id.empty()
                        ? ef.id == form_.sel.product_id
                        : (!name.empty() && helix::text_io::equals_ignore_case(ef.name, name))) {
                    found = static_cast<int>(p);
                }
            }
            if (found < 0 && form_.sel.product_id.empty() && name.empty()) {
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
            }
            break;
        }
    }
    brand_panel_open_ = true;
    helix::ui::get_ams_edit_filament_panel().open(lv_obj_get_parent(overlay_root_));
    build_material_chips();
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
    pick_search_debounce_.cancel();
    if (!brand_panel_confirmed_) {
        drop_brand_panel_pick();
    }
    brand_panel_confirmed_ = false;
}

void AmsEditOverlay::rebuild_panel_brands() {
    panel_brands_.clear();
    if (catalog_) {
        const auto allowed = firmware_materials();
        if (!favorite_products().empty()) {
            panel_brands_.emplace_back();
        }
        for (const std::string& brand : panel_brand_order_) {
            bool visible =
                filament_picker::row_visible(panel_query_, panel_material_, brand, "", "");
            if (!visible) {
                for (const auto* ef : catalog_->products_for_brand(brand)) {
                    if (printer::type_allowed(allowed, ef->type) &&
                        filament_picker::row_visible(panel_query_, panel_material_, brand, ef->name,
                                                     ef->type)) {
                        visible = true;
                        break;
                    }
                }
            }
            if (visible) {
                panel_brands_.push_back(brand);
            }
        }
    }
    s_brand_labels.ensure_size(panel_brands_.size());
    s_brand_favorite.ensure_size(panel_brands_.size());
    for (size_t i = 0; i < panel_brands_.size(); ++i) {
        const bool favorites = panel_brands_[i].empty();
        s_brand_labels.set_string(i,
                                  favorites ? std::string(lv_tr("Favorites")) : panel_brands_[i]);
        s_brand_favorite.set_int(i, favorites ? 1 : 0);
    }
    lv_subject_set_int(&brand_count_subject_, static_cast<int>(panel_brands_.size()));
}

void AmsEditOverlay::apply_panel_filter() {
    std::optional<std::string> kept;
    if (panel_brand_ >= 0 && panel_brand_ < static_cast<int>(panel_brands_.size())) {
        kept = panel_brands_[static_cast<size_t>(panel_brand_)];
    }
    rebuild_panel_brands();
    int index = -1;
    for (size_t i = 0; i < panel_brands_.size() && kept; ++i) {
        if (panel_brands_[i] == *kept) {
            index = static_cast<int>(i);
        }
    }
    // A search or filter that leaves brands opens the first one's products.
    if (index < 0 && (!panel_query_.empty() || !panel_material_.empty()) &&
        !panel_brands_.empty()) {
        index = 0;
    }
    if (index >= 0) {
        handle_brand_chip(index);
        return;
    }
    panel_brand_ = -1;
    panel_product_ = -1;
    panel_products_.clear();
    panel_other_shown_ = false;
    stop_material_question();
    lv_subject_set_int(&product_count_subject_, 0);
    lv_subject_set_int(&brand_selected_subject_, -1);
    lv_subject_set_int(&product_selected_subject_, -1);
}

void AmsEditOverlay::handle_pick_search(const std::string& query) {
    if (!brand_panel_open_) {
        return;
    }
    panel_query_ = query;
    apply_panel_filter();
}

void AmsEditOverlay::build_material_chips() {
    const auto allowed = firmware_materials();
    std::vector<std::string> families =
        allowed ? catalog_->families_allowing(*allowed) : catalog_->all_families();
    panel_materials_ = quick_materials_first(std::move(families));
    s_filter_labels.ensure_size(panel_materials_.size());
    lv_obj_t* screen = overlay_root_ ? lv_obj_get_screen(overlay_root_) : nullptr;
    lv_obj_t* row = screen ? lv_obj_find_by_name(screen, "material_row") : nullptr;
    if (!row) {
        return;
    }
    lv_obj_clean(row);
    for (size_t i = 0; i < panel_materials_.size(); ++i) {
        s_filter_labels.set_string(i, panel_materials_[i]);
        const std::string index = std::to_string(i);
        const std::string label_subject = "ams_edit_pick_filter_label_" + index;
        const char* attrs[] = {"index",
                               index.c_str(),
                               "label_subject",
                               label_subject.c_str(),
                               "selected_subject",
                               "ams_edit_pick_filter",
                               "selected_value",
                               index.c_str(),
                               "callback",
                               "ams_edit_pick_filter_cb",
                               nullptr};
        lv_xml_create(row, "choice_chip", attrs);
    }
}

void AmsEditOverlay::handle_pick_filter(int chip) {
    if (!brand_panel_open_ || !catalog_ || chip < 0 ||
        chip >= static_cast<int>(panel_materials_.size())) {
        return;
    }
    const bool lit = lv_subject_get_int(&pick_filter_subject_) == chip;
    panel_material_ = lit ? std::string() : panel_materials_[static_cast<size_t>(chip)];
    lv_subject_set_int(&pick_filter_subject_, lit ? -1 : chip);
    apply_panel_filter();
}

void AmsEditOverlay::handle_brand_chip(int index) {
    if (index < 0 || index >= static_cast<int>(panel_brands_.size()) || !catalog_) {
        return;
    }
    panel_brand_ = index;
    panel_product_ = -1;
    stop_material_question();
    const std::string& brand = panel_brands_[static_cast<size_t>(index)];
    const bool favorites = brand.empty();
    panel_products_.clear();
    if (favorites) {
        panel_products_ = favorite_products();
    } else {
        // Only the products the firmware accepts, as the Filament form lists them.
        const auto allowed = firmware_materials();
        for (const auto* ef : catalog_->products_for_brand(brand)) {
            if (printer::type_allowed(allowed, ef->type) &&
                filament_picker::row_visible(panel_query_, panel_material_, brand, ef->name,
                                             ef->type)) {
                panel_products_.push_back(ef);
            }
        }
    }
    // The "Other" row after the products is the brand without a catalog product.
    panel_other_shown_ =
        !favorites && filament_picker::row_visible(panel_query_, panel_material_, brand, "", "");
    const size_t rows = panel_products_.size() + (panel_other_shown_ ? 1 : 0);
    s_product_labels.ensure_size(rows);
    s_product_details.ensure_size(rows);
    s_product_star.ensure_size(rows);
    for (size_t i = 0; i < panel_products_.size(); ++i) {
        const auto& ef = *panel_products_[i];
        s_product_labels.set_string(i, favorites
                                           ? ef.brand + " " + product_label_under(ef.name, ef.brand)
                                           : product_label_under(ef.name, brand));
        s_product_details.set_string(i, ef.type);
        s_product_star.set_int(i, helix::filament_favorites::is_favorite(ef.id) ? 2 : 1);
    }
    if (panel_other_shown_) {
        s_product_labels.set_string(panel_products_.size(), lv_tr("Other"));
        s_product_details.set_string(panel_products_.size(), "");
        s_product_star.set_int(panel_products_.size(), 0);
    }
    lv_subject_set_int(&product_count_subject_, static_cast<int>(rows));
    lv_subject_set_int(&brand_selected_subject_, index);
    lv_subject_set_int(&product_selected_subject_, -1);
    spdlog::info("[AmsEditOverlay] Slot {}: brand list pick '{}' ({} products)", slot_index_, brand,
                 panel_products_.size());
}

void AmsEditOverlay::handle_product_chip(int index) {
    if (!brand_panel_open_ || brand_panel_confirmed_) {
        return; // a second tap while the panel slides out would pop the editor too
    }
    if (asking_material()) {
        if (index < 0 || index >= static_cast<int>(panel_material_picks_.size()) ||
            panel_brand_ < 0) {
            return;
        }
        clear_save_problem();
        const auto& [family, variant] = panel_material_picks_[static_cast<size_t>(index)];
        form_.sel.brand = panel_brands_[static_cast<size_t>(panel_brand_)];
        form_.sel.family = family;
        form_.sel.variant = variant;
        form_.sel.product_id.clear();
        spdlog::info("[AmsEditOverlay] Slot {}: picked brand='{}' product='Other' material='{}'",
                     slot_index_, form_.sel.brand, filament::compose_family_type(family, variant));
        selection_changed();
        brand_panel_confirmed_ = true;
        helix::nav::go_back();
        return;
    }
    const int rows = static_cast<int>(panel_products_.size()) + (panel_other_shown_ ? 1 : 0);
    if (index < 0 || index >= rows || panel_brand_ < 0) {
        return;
    }
    if (index == static_cast<int>(panel_products_.size()) &&
        !helix::text_io::equals_ignore_case(panel_brands_[static_cast<size_t>(panel_brand_)],
                                            "Generic")) {
        // Deferred: the question replaces the row whose click this is.
        lifetime_.defer("AmsEditOverlay::ask_other_material", [this]() { ask_other_material(); });
        return;
    }
    panel_product_ = index;
    lv_subject_set_int(&product_selected_subject_, index);
    confirm_brand_panel();
}

bool AmsEditOverlay::asking_material() const {
    return lv_subject_get_int(pick_asking_subject_.get()) != 0;
}

void AmsEditOverlay::stop_material_question() {
    panel_material_picks_.clear();
    lv_subject_set_int(&pick_asking_subject_, 0);
}

void AmsEditOverlay::ask_other_material() {
    if (!brand_panel_open_ || brand_panel_confirmed_ || asking_material() || panel_brand_ < 0 ||
        !panel_other_shown_) {
        return;
    }
    // One row per precise material the Generic brand lists and the printer accepts.
    const auto allowed = firmware_materials();
    std::vector<std::string> names;
    std::map<std::string, std::pair<std::string, std::string>> picks;
    for (const auto* ef : catalog_->products_for_brand("Generic")) {
        if (!printer::type_allowed(allowed, ef->type)) {
            continue;
        }
        const std::string family = filament::display_family(ef->type);
        const std::string variant = filament::variant_label(ef->type, family);
        std::string name = filament::compose_family_type(family, variant);
        if (picks.emplace(name, std::make_pair(family, variant)).second) {
            names.push_back(std::move(name));
        }
    }
    names = quick_materials_first(std::move(names));
    s_product_labels.ensure_size(names.size());
    s_product_details.ensure_size(names.size());
    s_product_star.ensure_size(names.size());
    for (size_t i = 0; i < names.size(); ++i) {
        s_product_labels.set_string(i, names[i]);
        s_product_details.set_string(i, "");
        s_product_star.set_int(i, 0);
        panel_material_picks_.push_back(picks[names[i]]);
    }
    const std::string prompt = fmt::format(fmt::runtime(lv_tr("Other {}: which material?")),
                                           panel_brands_[static_cast<size_t>(panel_brand_)]);
    lv_subject_set_string(&pick_prompt_subject_, prompt.c_str());
    lv_subject_set_int(&product_selected_subject_, -1);
    lv_subject_set_int(&pick_asking_subject_, 1);
    lv_subject_set_int(&product_count_subject_, static_cast<int>(names.size()));
    lv_obj_t* screen = overlay_root_ ? lv_obj_get_screen(overlay_root_) : nullptr;
    if (lv_obj_t* column = screen ? lv_obj_find_by_name(screen, "product_column") : nullptr) {
        lv_obj_scroll_to_y(column, 0, LV_ANIM_OFF);
    }
}

bool AmsEditOverlay::leave_material_question() {
    if (!brand_panel_open_ || brand_panel_confirmed_ || !asking_material()) {
        return false;
    }
    handle_brand_chip(panel_brand_);
    return true;
}

std::vector<const printer::EffectiveFilament*> AmsEditOverlay::favorite_products() {
    std::vector<const printer::EffectiveFilament*> products;
    if (!catalog_) {
        return products;
    }
    const auto allowed = firmware_materials();
    for (const std::string& id : helix::filament_favorites::load_favorite_ids()) {
        const auto* ef = catalog_->resolve_id(id);
        if (ef && printer::type_allowed(allowed, ef->type) &&
            filament_picker::row_visible(panel_query_, panel_material_, ef->brand, ef->name,
                                         ef->type)) {
            products.push_back(ef);
        }
    }
    return products;
}

void AmsEditOverlay::handle_pick_star(int index) {
    if (!brand_panel_open_ || brand_panel_confirmed_ || asking_material() || index < 0 ||
        index >= static_cast<int>(panel_products_.size())) {
        return;
    }
    const bool starred =
        helix::filament_favorites::toggle_favorite(panel_products_[static_cast<size_t>(index)]->id);
    s_product_star.set_int(static_cast<size_t>(index), starred ? 2 : 1);
    // The old Filament page's Favorites entry and the spool tiles follow.
    rebuild_option_lists();
    // Deferred: unstarring under Favorites removes the row whose click this is.
    lifetime_.defer("AmsEditOverlay::refresh_after_star", [this]() {
        if (!brand_panel_open_ || brand_panel_confirmed_ || asking_material()) {
            return;
        }
        const std::string lit =
            panel_product_ >= 0 && panel_product_ < static_cast<int>(panel_products_.size())
                ? panel_products_[static_cast<size_t>(panel_product_)]->id
                : std::string();
        apply_panel_filter();
        for (size_t i = 0; i < panel_products_.size() && !lit.empty(); ++i) {
            if (panel_products_[i]->id == lit) {
                panel_product_ = static_cast<int>(i);
                lv_subject_set_int(&product_selected_subject_, panel_product_);
            }
        }
    });
}

void AmsEditOverlay::confirm_brand_panel() {
    if (!brand_panel_open_ || brand_panel_confirmed_ || panel_brand_ < 0 || panel_product_ < 0) {
        return;
    }
    clear_save_problem();
    const std::string brand = panel_brands_[static_cast<size_t>(panel_brand_)];
    if (panel_product_ < static_cast<int>(panel_products_.size())) {
        const auto ef = *panel_products_[static_cast<size_t>(panel_product_)];
        spdlog::info("[AmsEditOverlay] Slot {}: picked brand='{}' product='{}' material='{}'",
                     slot_index_, ef.brand, ef.name, ef.type);
        apply_catalog_pick(ef);
    } else {
        spdlog::info("[AmsEditOverlay] Slot {}: picked brand='{}' product='Other'", slot_index_,
                     brand);
        form_.sel.brand = brand;
        form_.sel.product_id.clear();
        selection_changed();
    }
    brand_panel_confirmed_ = true;
    helix::nav::go_back();
}

void AmsEditOverlay::drop_brand_panel_pick() {
    clear_save_problem();
}

void AmsEditOverlay::switch_lane(int index) {
    const AmsBackend* backend = AmsState::instance().get_backend();
    if (!subjects_initialized_ || !backend || index < 0 || index == slot_index_ ||
        index >= backend->get_system_info().total_slots) {
        return;
    }
    pending_open_ = nullptr; // the strip's choice is the holder a Discard goes to
    EditorEvent strip;
    strip.kind = EditorEvent::Kind::LaneStrip;
    strip.slot = index;
    strip.busy = SpoolSaveQueue::instance().busy(index);
    dispatch(strip);
}

void AmsEditOverlay::move_to_lane(int index) {
    const AmsBackend* backend = AmsState::instance().get_backend();
    if (!backend) {
        return;
    }
    if (SpoolSaveQueue::instance().busy(index)) {
        ToastManager::instance().show(ToastSeverity::INFO, lv_tr("Still saving this spool…"), 2500);
        return;
    }
    const SlotInfo info = backend->get_slot_info(index);
    spdlog::info("[AmsEditOverlay] Switching from slot {} to slot {}", slot_index_, index);
    slot_index_ = index;
    place_ = index == kExternalSpoolSlot ? external_place() : lane_place(index);
    start_lane_session(info);
    load_lane_settings();
#if HELIX_HAS_AMS_DEVICE_EXTRAS
    update_measured_row(info);
#endif
    open_lane_page(info, EditorEvent::Entry::Holder);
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
    int nozzle_min = form_.working.nozzle_temp_min;
    int nozzle_max = form_.working.nozzle_temp_max;
    int bed_temp = form_.working.bed_temp;
    // A new spool nobody has described yet has no filament, whatever its
    // selection starts on, as its Filament row says.
    const bool undescribed =
        editor_.state.is_new && !form_.selection_moved && form_.working.material.empty();
    const std::string type = undescribed ? std::string()
                             : catalog_  ? SpoolForm::selected_type(form_.sel, *catalog_)
                                         : form_.working.material;
    bool from_catalog = false;
    if (catalog_ && !undescribed && !form_.sel.product_id.empty()) {
        if (const auto* ef = catalog_->resolve_id(form_.sel.product_id)) {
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
    if (!from_catalog && type.empty()) {
        nozzle_min = nozzle_max = bed_temp = 0;
    }
    if (!from_catalog && !type.empty() &&
        (form_.selection_moved || form_.working.material.empty() ||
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
    const bool managed = has_spoolman && form_.working.spoolman_id > 0;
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
        AmsContextMenu::should_show_clear_spool(form_.original) && !clear_refused ? 1 : 0);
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
        snprintf(spoolman_id_buf_, sizeof(spoolman_id_buf_), "#%d", form_.working.spoolman_id);
    } else {
        spoolman_id_buf_[0] = '\0';
    }
    lv_subject_set_string(&spoolman_id_subject_, spoolman_id_buf_);

    update_summary();
    update_temp_display();
}

// Lane settings: Assigned Tool and Endless Spool backup

void AmsEditOverlay::load_lane_settings() {
    form_.lane_original = {};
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
            form_.lane_original.tool = lane_settings::assigned_tool(*backend, slot_index_);
            tool_refusal =
                lane_settings::tool_row_refusal(*backend, slot_index_, form_.lane_original.tool);
        }
        const auto caps = backend->get_endless_spool_capabilities();
        backup_row =
            lane_settings::show_backup_row(caps, backend->get_endless_spool_config(), slot_index_);
        if (backup_row) {
            form_.lane_original.backup = lane_settings::backup_of(*backend, slot_index_);
            backup_editable = caps.editable();
        }
    }
    form_.lane_working = form_.lane_original;
    lv_subject_set_int(&lane_visible_subject_, backend ? 1 : 0);
    lv_subject_set_int(&tool_row_visible_subject_, tool_row ? 1 : 0);
    lv_subject_set_int(&tool_editable_subject_, tool_refusal.empty() ? 1 : 0);
    lv_subject_set_string(&tool_refusal_subject_, tool_refusal.c_str());
    lv_subject_set_int(&backup_row_visible_subject_, backup_row ? 1 : 0);
    lv_subject_set_int(&backup_editable_subject_, backup_editable ? 1 : 0);
    // A lane keeps a K only where its record is kept (the printer's database is reachable),
    // and a spool in no lane has none.
    lv_subject_set_int(&pa_row_visible_subject_,
                       api_ && backend && slot_index_ >= 0 && backend->lane_records_ready() ? 1
                                                                                            : 0);
    update_pa_row();
    update_lane_line();
}

std::optional<std::string> AmsEditOverlay::lane_extruder() const {
    return helix::lane_pa::lane_extruder_now(slot_index_, form_.lane_original.tool);
}

void AmsEditOverlay::update_pa_row() {
    if (!subjects_initialized_) {
        return;
    }
    const auto& k = form_.working.pressure_advance;
    const std::string value = k ? helix::lane_pa::format_k(*k) : std::string(lv_tr("Not set"));
    const std::optional<float> filament_k =
        form_.working.spoolman_id > 0 ? form_.detail_original.pressure_advance : std::nullopt;
    const std::string note =
        helix::lane_pa::lane_k_note(k, form_.working.pressure_advance_source,
                                    form_.working.pressure_advance_nozzle_mm, filament_k);
    lv_subject_set_int(&pa_set_subject_, k ? 1 : 0);
    snprintf(pa_value_buf_, sizeof(pa_value_buf_), "%s", value.c_str());
    lv_subject_set_string(&pa_value_subject_, pa_value_buf_);
    snprintf(pa_note_buf_, sizeof(pa_note_buf_), "%s", note.c_str());
    lv_subject_set_string(&pa_note_subject_, pa_note_buf_);
}

std::string AmsEditOverlay::stage_pressure_advance(std::optional<float> k) {
    if (k && !helix::lane_pa::valid_k(*k)) {
        return fmt::format(fmt::runtime(lv_tr("Enter a value from 0 to {}")),
                           helix::lane_pa::kMaxK);
    }
    if (k) {
        form_.working.pressure_advance = *k;
        const std::optional<std::string> extruder = lane_extruder();
        form_.working.pressure_advance_nozzle_mm =
            extruder ? helix::nozzle_size::nozzle_on_extruder(get_printer_state(), *extruder)
                     : std::nullopt;
        form_.working.pressure_advance_source = "user";
    } else {
        form_.working.clear_pressure_advance();
    }
    update_pa_row();
    render();
    return {};
}

void AmsEditOverlay::handle_pa_row() {
    ui_keypad_config_t config = {
        .initial_value = form_.working.pressure_advance.value_or(0.0f),
        .min_value = 0,
        .max_value = helix::lane_pa::kMaxK,
        .title_label = lv_tr("Pressure advance"),
        .unit_label = "",
        .allow_decimal = true,
        .allow_negative = false,
        .callback =
            [](float value, void* user_data) {
                static_cast<AmsEditOverlay*>(user_data)->stage_pressure_advance(value);
            },
        .user_data = this};
    config.max_fraction_digits = helix::lane_pa::kKDecimals;
    config.show_initial = form_.working.pressure_advance.has_value();
    config.validate = [](float value) {
        return helix::lane_pa::valid_k(value)
                   ? std::string()
                   : fmt::format(fmt::runtime(lv_tr("Enter a value from 0 to {}")),
                                 helix::lane_pa::kMaxK);
    };
    // The keypad's reset key types 0; a spool with no K is cleared by Clear below it.
    ui_keypad_show(&config);
}

void AmsEditOverlay::populate_lane_dropdowns() {
    if (lv_obj_t* dd = find_widget("tool_dropdown")) {
        // No backend write unmaps a lane, so None is offered only to a lane
        // that has no tool already.
        tool_none_offered_ = form_.lane_original.tool < 0;
        lv_dropdown_set_options(
            dd, lane_settings::tool_options(lane_tool_count_, tool_none_offered_).c_str());
        // [None,] T0, T1...
        lv_dropdown_set_selected(
            dd, static_cast<uint32_t>(
                    std::max(0, form_.lane_working.tool + (tool_none_offered_ ? 1 : 0))));
    }
    if (lv_obj_t* dd = find_widget("backup_dropdown")) {
        AmsBackend* backend = AmsState::instance().get_backend();
        lv_dropdown_set_options(
            dd, lane_settings::backup_options(backend ? backend->lane_noun() : active_lane_noun(),
                                              backup_candidates_, slot_index_,
                                              lane_settings::eligibility_of(backend))
                    .c_str());
        // None=0, then each candidate in order.
        const auto it = std::find(backup_candidates_.begin(), backup_candidates_.end(),
                                  form_.lane_working.backup);
        const int selected = it == backup_candidates_.end()
                                 ? 0
                                 : 1 + static_cast<int>(it - backup_candidates_.begin());
        lv_dropdown_set_selected(dd, static_cast<uint32_t>(selected));
    }
}

void AmsEditOverlay::handle_tool_selected(int index) {
    form_.lane_working.tool = index - (tool_none_offered_ ? 1 : 0);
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
    form_.lane_working.backup = backup;
    stage_lane_settings();
}

void AmsEditOverlay::stage_lane_settings() {
    update_lane_line();
    render();
}

bool AmsEditOverlay::commit_lane_settings_for_save() {
    if (commit_lane_settings()) {
        return true;
    }
    refuse_lane_settings();
    return false;
}

void AmsEditOverlay::refuse_lane_settings() {
    // The refusal has toasted why. The refused field goes back to what the
    // lane holds; the spool's own edits stay staged for the next Save.
    form_.lane_working = form_.lane_original;
    populate_lane_dropdowns();
    update_lane_line();
    show_save_problem(form_.is_dirty() ? lv_tr("The lane settings weren't changed, and the spool "
                                               "wasn't saved. Change the spool again to save it.")
                                       : lv_tr("The lane settings weren't changed."));
}

bool AmsEditOverlay::commit_lane_settings() {
    if (!form_.lane_settings_dirty()) {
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
    if (form_.lane_working.tool >= 0 && form_.lane_working.tool != form_.lane_original.tool) {
        if (lane_settings::commit_assigned_tool(*backend, slot_index_, form_.lane_working.tool)) {
            form_.lane_original.tool = form_.lane_working.tool;
        } else {
            all_written = false;
        }
    }
    if (form_.lane_working.backup != form_.lane_original.backup) {
        if (lane_settings::commit_backup(*backend, slot_index_, form_.lane_working.backup)) {
            form_.lane_original.backup = form_.lane_working.backup;
        } else {
            all_written = false;
        }
    }
    return all_written;
}

// Colour staging (shared by the grid, the HSV view and Reset to tag)

bool AmsEditOverlay::multi_color_capable() const {
    // The external spool's record is whole wherever it lives (its holder's store or
    // AmsState's lane_data), so colors, mode and translucency persist for every spool on it.
    if (slot_index_ == kExternalSpoolSlot) {
        return true;
    }
    if (const AmsBackend* backend = AmsState::instance().get_backend();
        backend && backend->stores_multi_color()) {
        return true;
    }
    auto* spoolman = lv_xml_get_subject(nullptr, "printer_has_spoolman");
    return form_.working.spoolman_id > 0 && spoolman && lv_subject_get_int(spoolman) == 1;
}

void AmsEditOverlay::reset_color_draft() {
    form_.reset_color_draft();
    selected_seg_ = 0;
}

void AmsEditOverlay::handle_translucent(bool on) {
    // The tag states the filament's translucency; an edit would never be sent.
    if (lv_subject_get_int(&translucent_locked_subject_) != 0) {
        return;
    }
    form_.translucent_set = true;
    form_.translucent_value = on;
    form_.chosen_filament_id = 0;
    if (color_page_open_) {
        helix::ui::get_color_picker_page().view().set_translucent(on);
    }
    update_summary();
}

void AmsEditOverlay::set_draft_colors(const std::vector<uint32_t>& picked) {
    if (picked.empty()) {
        return;
    }
    form_.set_draft_colors(picked);
    selected_seg_ = std::clamp(selected_seg_, 0, shown_colors() - 1);
    update_summary();
}

void AmsEditOverlay::show_color_choices(std::vector<spoolman::ColorChoice> choices) {
    if (choices.size() > kMaxColorChips) {
        choices.resize(kMaxColorChips);
    }
    color_choices_ = std::move(choices);
    for (size_t i = 0; i < color_choices_.size(); ++i) {
        s_color_chip_labels.set_string(i, color_choices_[i].name);
        s_color_chip_colors.set_color(i, color_choices_[i].colors.front());
    }
    int lit = -1;
    for (size_t i = 0; i < color_choices_.size(); ++i) {
        if (color_choices_[i].filament_id == form_.live_chosen_filament_id()) {
            lit = static_cast<int>(i);
        }
    }
    lv_subject_set_int(&color_chip_selected_subject_, lit);
    lv_subject_set_int(&color_chip_count_subject_, static_cast<int>(color_choices_.size()));
}

void AmsEditOverlay::load_color_choices() {
    ++color_choices_request_;
    show_color_choices({});
    if (!spoolman_set_up()) {
        return;
    }
    // The product the form shows, picked but not yet saved or not.
    SpoolForm shown = form_;
    shown.stage_shown_selection(loaded_catalog());
    const SlotInfo& s = shown.working;
    if (s.brand.empty() || s.material.empty()) {
        return;
    }
    if (filament_cache_) {
        show_color_choices(
            spoolman::color_choices(*filament_cache_, s.brand, s.product_name, s.material));
        return;
    }
    // The color page covers the editor, which deactivates it: the answer outlives that. A reply
    // for an earlier request (another product, lane or page opening) is dropped.
    const uint64_t request = ++color_choices_request_;
    auto token = object_lifetime_.token();
    api_->spoolman().get_spoolman_filaments(
        [this, token, request, brand = s.brand, product = s.product_name,
         material = s.material](const std::vector<FilamentInfo>& filaments) {
            token.defer([this, request, filaments, brand, product, material]() mutable {
                if (!overlay_root_ || !subjects_initialized_ || request != color_choices_request_) {
                    return;
                }
                filament_cache_ = std::move(filaments);
                if (color_page_open_) {
                    show_color_choices(
                        spoolman::color_choices(*filament_cache_, brand, product, material));
                }
            });
        },
        [](const MoonrakerError& err) {
            spdlog::debug("[AmsEditOverlay] Spoolman filaments for the color page: {}",
                          err.message);
        });
}

void AmsEditOverlay::handle_color_chip(int index) {
    if (index < 0 || index >= static_cast<int>(color_choices_.size())) {
        return;
    }
    form_.pick_color_choice(color_choices_[static_cast<size_t>(index)], multi_color_capable(),
                            /*take_translucent=*/lv_subject_get_int(&translucent_locked_subject_) ==
                                0);
    selected_seg_ = 0;
    lv_subject_set_int(&color_chip_selected_subject_, index);
    update_color_row();
    update_summary();
    if (color_page_open_) {
        auto& view = helix::ui::get_color_picker_page().view();
        view.set_translucent(form_.draft_translucent());
        view.set_color(form_.draft_colors().front());
    }
}

void AmsEditOverlay::restore_color_draft() {
    if (!color_snapshot_) {
        return;
    }
    const ColorDraftSnapshot& snap = *color_snapshot_;
    form_.details_color = snap.details_color;
    form_.details_color_set = snap.details_color_set;
    form_.multi_set = snap.multi_set;
    form_.multi_colors = snap.multi;
    form_.multi_mode = snap.mode;
    selected_seg_ = snap.selected_seg;
    form_.translucent_set = snap.translucent_set;
    form_.translucent_value = snap.draft_translucent;
    form_.chosen_filament_id = snap.chosen_filament_id;
    lv_subject_set_int(&translucent_subject_, snap.translucent);
    lv_subject_set_int(&color_mode_subject_, snap.color_mode);
    update_color_row();
    update_summary();
}

void AmsEditOverlay::apply_color(uint32_t rgb) {
    std::vector<uint32_t> colors = form_.draft_colors();
    // Confirm reports the color the page already shows; a chip's pick stays the record's.
    if (form_.live_chosen_filament_id() > 0 &&
        colors[static_cast<size_t>(
            std::clamp(selected_seg_, 0, static_cast<int>(colors.size()) - 1))] ==
            helix::ams::picked_color(rgb)) {
        return;
    }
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
    form_.details_color = helix::ams::picked_color(rgb);
    form_.details_color_set = true;
    form_.chosen_filament_id = 0;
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
    std::vector<uint32_t> colors = form_.draft_colors();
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
    std::vector<uint32_t> colors = form_.draft_colors();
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
    const std::vector<uint32_t> colors = form_.draft_colors();
    const auto i = static_cast<size_t>(std::clamp(selected_seg_, 0, shown_colors() - 1));
    if (i < colors.size()) {
        helix::ui::get_color_picker_page().view().set_color(colors[i]);
    }
}

void AmsEditOverlay::handle_color_mode(int mode_index) {
    std::vector<uint32_t> colors = form_.draft_colors();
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
        colors = form_.draft_colors();
        if (colors.size() < 2) {
            update_color_row();
            return;
        }
    }
    form_.multi_mode = std::string(mode_index == kColorModeCoaxial ? helix::color_mode::kCoaxial
                                                                   : helix::color_mode::kGradient);
    form_.multi_set = true;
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
    const std::vector<uint32_t> colors = form_.draft_colors();
    const uint32_t editing = colors[static_cast<size_t>(
        std::clamp(selected_seg_, 0, (multi_color_editable() ? shown_colors() : 1) - 1))];
    // One draft: the page edits the editor's pending color (the selected one
    // of several) live, Back keeps it, and only Save commits it. A lane that
    // can store several colors gets the color options row on the page.
    form_.drop_stale_chosen_filament();
    color_snapshot_ = ColorDraftSnapshot{form_.details_color,
                                         form_.details_color_set,
                                         form_.multi_set,
                                         form_.multi_colors,
                                         form_.multi_mode,
                                         selected_seg_,
                                         form_.translucent_set,
                                         form_.translucent_value,
                                         lv_subject_get_int(&translucent_subject_),
                                         lv_subject_get_int(&color_mode_subject_),
                                         form_.chosen_filament_id};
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
                editor.update_summary();
            } else {
                editor.restore_color_draft();
            }
            editor.color_snapshot_.reset();
            editor.color_page_confirmed_ = false;
        },
        multi_color_capable() || spoolman_set_up() ? "ams_edit_color_host" : "",
        [](uint32_t rgb) {
            get_ams_edit_overlay().apply_color(rgb);
            get_ams_edit_overlay().color_page_confirmed_ = true;
        });
    // The readout shows the draft as every swatch does, its translucency included.
    helix::ui::get_color_picker_page().view().set_translucent(form_.draft_translucent());
    load_color_choices();
}

void AmsEditOverlay::update_color_row() {
    if (!subjects_initialized_) {
        return;
    }
    const std::vector<uint32_t> colors = form_.draft_colors();
    const bool capable = multi_color_capable();
    // A list the lane cannot store shows read-only (the spool drawing's split)
    // behind one dot, like a single color, and a pick replaces it.
    const bool multi = colors.size() >= 2;
    const bool editable = multi && capable;
    const int dots = editable ? shown_colors() : 1;
    selected_seg_ = std::clamp(selected_seg_, 0, dots - 1);
    const uint32_t current = colors[static_cast<size_t>(selected_seg_)];
    const std::string list = multi ? SpoolForm::join_color_list(colors) : std::string();
    lv_subject_set_string(&color_current_multi_subject_, list.c_str());
    const bool color_set = form_.details_color_set || slot_has_colour(form_.working);
    const std::string name =
        !color_set ? std::string()
        : form_.details_color_set
            ? helix::get_color_name_from_hex(form_.details_color, form_.draft_translucent())
            : helix::ams::slot_color_name(form_.working.color_rgb, form_.draft_translucent());
    lv_subject_set_string(&color_name_subject_, name.c_str());
    fit_color_name();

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
                                 : form_.draft_mode() == helix::color_mode::kCoaxial
                                     ? kColorModeCoaxial
                                     : kColorModeGradient);
    set_int(translucent_subject_, form_.draft_translucent() ? 1 : 0);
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
    form_.working = ams::reset_to_tag(form_.working, *tag_);
    identity_reset_ = true;
    rest_selection();
    form_.selection_moved = false;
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
    ShownWeight w;
    w.total_g = form_.working.total_weight_g;
    if (w.total_g <= 0) {
        w.total_g = spool_assign::kDefaultSpoolGrams;
    }
    w.remaining_g = form_.working.remaining_weight_g;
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
                                         static_cast<AmsEditOverlay*>(user_data)->stage_weight(
                                             value);
                                     },
                                 .user_data = this};
    // A spool's usual remaining weights: one tap sets one.
    config.presets = {250.0f, 500.0f, 750.0f, 1000.0f};
    // Opens on the weight the summary shows, so Set alone keeps it.
    config.show_initial = true;
    ui_keypad_show(&config);
}

void AmsEditOverlay::stage_weight(float grams) {
    // What is left of a spool of the size the summary shows, never less than
    // what is left.
    const float total = std::max(grams, shown_spool_weight().total_g);
    form_.working.remaining_weight_g = grams;
    if (form_.working.total_weight_g <= 0) {
        form_.working.total_weight_g = total;
    }
    update_summary();
}

void AmsEditOverlay::populate_detail_fields() {
    // Negative values are the "unknown" sentinel — render blank rather than a
    // literal "-1" (and a blank field can't trip the negative-value Save
    // validation on an untouched, weight-unknown untracked slot).
    const std::string price = format_spool_price(form_.detail_working.price);
    const struct {
        const char* widget;
        std::string value;
    } fields[] = {
        {"detail_field_price", price},
        {"detail_field_location", form_.detail_working.location},
        {"detail_field_lot_nr", form_.detail_working.lot_nr},
        {"detail_field_comment", form_.detail_working.comment},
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
    if (s == format_spool_price(form_.detail_original.price)) {
        form_.detail_working.price = form_.detail_original.price;
    } else {
        form_.detail_working.price = s.empty() ? 0 : std::atof(s.c_str());
    }
    form_.detail_working.location = text_of("detail_field_location");
    form_.detail_working.lot_nr = text_of("detail_field_lot_nr");
    form_.detail_working.comment = text_of("detail_field_comment");
}

// Scan QR / label printing

void AmsEditOverlay::handle_scan_qr() {
#if !defined(HELIX_PLATFORM_ESP32)
    if (save_running()) {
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
            // process. The scan is the confirm: the editor shows the spool and
            // saves it to the lane.
            helix::ui::queue_update("AmsEditOverlay::handle_scan_qr", [spool]() {
                auto& editor = get_ams_edit_overlay();
                if (!editor.get_root() || editor.closed_) {
                    return;
                }
                const EditorScreen shown = screen(editor.editor_);
                if (shown == EditorScreen::Editing || shown == EditorScreen::Saving) {
                    ToastManager::instance().show(
                        ToastSeverity::INFO,
                        shown == EditorScreen::Saving
                            ? lv_tr("Still saving this spool…")
                            : lv_tr("Save or discard your changes before scanning a spool"),
                        3000);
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
    const SpoolInfo* known = listed_spool(form_.working.spoolman_id);
    print_spool_label(known ? *known : label_spool(form_.working));
}

#endif

// Save Orchestration

void AmsEditOverlay::close_editor() {
    // A second close (prompt double-tap, a close racing the Save path) must not pop whatever
    // screen opened after us.
    if (closed_) {
        return;
    }
    closed_ = true;
    filament_cache_.reset();
    helix::nav::go_back();
}

// Event Handlers

SpoolChange AmsEditOverlay::clear_from_form() const {
    SpoolChange change = change_from_form(SpoolOp::Clear);
    change.picked_colors.clear();
    return change;
}

int AmsEditOverlay::lane_spool_archive_home() const {
    // The spool the lane holds now, and the tracker to archive it in.
    if (form_.original.spoolman_id > 0 && spoolman_set_up()) {
        return 1;
    }
#if !defined(HELIX_PLATFORM_ESP32) // the K-Touch image has no spool registry
    if (spool_link_of(form_.original).local_spool_id > 0 && registry_picker_source() != nullptr) {
        return 2;
    }
#endif
    return 0;
}

void AmsEditOverlay::handle_reapply_linked_spool() {
    if (screen(editor_) != EditorScreen::Showing || !lane_contradicts_linked_spool()) {
        return;
    }
    if (!details_can_save()) {
        return;
    }
    const SpoolInfo& spool = form_.detail_original;
    spdlog::info("[AmsEditOverlay] Re-applying spool {} to slot {}", spool.id, slot_index_);
    // A fix has no draft: the form keeps what it shows until the fix is in.
    const SpoolForm shown = form_;
    // The lane's catalog product and its temperatures survive only a fix that keeps
    // both the material and the vendor, such as a colour-only one.
    const bool material_differs =
        !spool.material.empty() &&
        !helix::text_io::equals_ignore_case(spool.material, form_.working.material);
    const bool vendor_differs = !spool.vendor.empty() && !helix::text_io::equals_ignore_case(
                                                             spool.vendor, form_.working.brand);
    if (material_differs) {
        form_.working.material = spool.material;
    }
    if (!spool.vendor.empty()) {
        form_.working.brand = spool.vendor;
    }
    if (material_differs || vendor_differs) {
        form_.apply_material_defaults(form_.working.material);
    }
    form_.working.spool_name = spool.filament_name;
    uint32_t rgb = 0;
    if (!spool.color_hex.empty() && helix::parse_hex_color(spool.color_hex.c_str(), rgb)) {
        form_.working.color_rgb = rgb;
        form_.working.color_name.clear();
        form_.working.multi_color_hexes.clear();
        form_.working.color_mode.clear();
    }
    rest_selection();
    form_.selection_moved = false;
    reset_color_draft();
    if (save_block(editor_) != SaveBlock::None) {
        render(); // the record names no material either: the draft waits for one
        return;
    }
    SpoolChange change = change_from_form(SpoolOp::Edit);
    form_ = shown;
    EditorEvent fix;
    fix.kind = EditorEvent::Kind::Fix;
    fix.op = SpoolOp::Edit;
    confirm_change(fix, std::move(change));
}

void AmsEditOverlay::handle_unlink_disagreeing_spool() {
    if (screen(editor_) != EditorScreen::Showing || !lane_contradicts_linked_spool() ||
        !details_can_save()) {
        return;
    }
    spdlog::info("[AmsEditOverlay] Unlinking disagreeing spool {} from slot {}",
                 form_.working.spoolman_id, slot_index_);
    // Only the link goes: the lane keeps the filament it holds, described or not. The form keeps
    // what it shows until the fix is in.
    const SpoolForm shown = form_;
    form_.detail_working = form_.detail_original;
    form_.working = form_.original;
    form_.working.unlink_as_different_filament(form_.original);
    SpoolChange change = change_from_form(SpoolOp::Unlink);
    form_ = shown;
    EditorEvent fix;
    fix.kind = EditorEvent::Kind::Fix;
    fix.op = SpoolOp::Unlink;
    confirm_change(fix, std::move(change));
}

void AmsEditOverlay::handle_back() {
    if (editor_.state.sub != SubScreen::None) {
        // A page's edits stay on the draft; Save writes them.
        close_sub();
        return;
    }
    // While saving, Back closes and the queue reports the outcome.
    EditorEvent back;
    back.kind = EditorEvent::Kind::Back;
    dispatch(back);
}

bool AmsEditOverlay::hold_user_back() {
    // Escape and the system Back are the header's Back: a page closes, a draft asks first.
    if (closed_ ||
        (editor_.state.sub == SubScreen::None && screen(editor_) != EditorScreen::Editing)) {
        return false;
    }
    handle_back();
    return true;
}

void AmsEditOverlay::ask_discard() {
    const auto answer = [session = session_](EditorEvent::Kind kind) {
        auto& editor = get_ams_edit_overlay();
        // A dialog left open while the editor moved on discards nothing.
        if (editor.session_ == session && !editor.closed_) {
            EditorEvent event;
            event.kind = kind;
            editor.dispatch(event);
        }
    };
    ConfirmOptions opts;
    opts.on_dismiss = [answer] { answer(EditorEvent::Kind::Dismiss); };
    opts.on_cancel = [answer] { answer(EditorEvent::Kind::Dismiss); };
    opts.owner_token = object_lifetime_.token();
    const std::string place = editor_lane_label(slot_index_);
    const std::string message =
        place.empty()
            ? std::string(lv_tr("Your changes won't be saved."))
            : fmt::format(fmt::runtime(lv_tr("Your changes to {} won't be saved.")), place);
    modal_confirm(
        lv_tr("Discard changes?"), message.c_str(), ModalSeverity::Info, lv_tr("Discard"),
        [answer] { answer(EditorEvent::Kind::Confirm); }, opts);
}

void AmsEditOverlay::ask_identity() {
    if (!pending_change_) {
        return;
    }
    // A dialog left open while the editor moved on, closed or dropped the draft answers nothing.
    const auto answer = [session = session_](EditorEvent::Kind kind) {
        auto& editor = get_ams_edit_overlay();
        if (editor.session_ != session) {
            return;
        }
        editor.identity_dialog_.reset();
        if (!editor.closed_ && editor.editor_.state.question == EditorQuestion::DifferentFilament) {
            EditorEvent event;
            event.kind = kind;
            editor.dispatch(event);
        }
    };
    const bool registry = spool_link_of(pending_change_->wanted).local_spool_id > 0;
    identity_dialog_ = ask_different_filament(
        registry, [answer] { answer(EditorEvent::Kind::Update); },
        [answer] { answer(EditorEvent::Kind::Unlink); },
        [answer] { answer(EditorEvent::Kind::Dismiss); }, object_lifetime_.token());
    if (!identity_dialog_) {
        spdlog::warn("[AmsEditOverlay] The identity question did not show; nothing saved");
        EditorEvent dismiss;
        dismiss.kind = EditorEvent::Kind::Dismiss;
        dispatch(dismiss);
        show_save_problem(lv_tr("Failed to save spool"));
    }
}

void AmsEditOverlay::close_identity_dialog() {
    if (lv_obj_t* dialog = identity_dialog_.get()) {
        identity_dialog_.reset();
        Modal::hide(dialog);
    }
}

SpoolChange AmsEditOverlay::as_unlink(SpoolChange change) {
    // Keep the slot's edited values lane-local; nothing reaches the tracker.
    change.op = SpoolOp::Unlink;
    change.details_patch = {};
    change.details_held_back = false;
    change.contradicting_record.reset();
    change.wanted.unlink_as_different_filament(change.base);
    return change;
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
    if (form_.working.spoolman_id <= 0 || form_.working.spoolman_id != form_.original.spoolman_id ||
        form_.details_spool_id != form_.working.spoolman_id) {
        return false;
    }
    const AmsBackend* backend = AmsState::instance().get_backend();
    return backend && backend->firmware_owns_lane_identity() &&
           contradiction_with_spool(form_.original, form_.detail_original).any();
}

void AmsEditOverlay::update_spool_disagreement() {
    if (!subjects_initialized_) {
        return;
    }
    const bool disagrees = lane_contradicts_linked_spool();
    if (disagrees) {
        const SpoolContradiction differs =
            contradiction_with_spool(form_.original, form_.detail_original);
        std::string stated;
        if (differs.material) {
            stated = form_.detail_original.material;
        }
        uint32_t rgb = 0;
        if (differs.color && helix::parse_hex_color(form_.detail_original.color_hex.c_str(), rgb)) {
            const std::string color =
                helix::get_color_name_from_hex(rgb, form_.detail_original.is_translucent());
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

void AmsEditOverlay::handle_add_to_spoolman() {
    // Add to Spoolman & Assign: create a Spoolman spool from what the form
    // describes and link the lane to it. Stages the selection first so the
    // created spool carries the dropdowns' identity, not the pre-edit one.
    if (save_running()) {
        return;
    }
    stage_assign_form();
    const helix::MissingFilamentFields missing =
        helix::SpoolmanSlotSaver::missing_filament_fields(form_.working);
    if (missing.any()) {
        show_save_problem(spool_change::missing_filament_message(missing));
        return;
    }
    add_spool(SpoolOp::CreateSpoolman);
}

#if !defined(HELIX_PLATFORM_ESP32)
void AmsEditOverlay::handle_add_to_registry() {
    // Add & Assign without Spoolman: make a spool in the printer's registry from what the form
    // describes and link the lane to it. The form's selection is staged first so the spool
    // carries the dropdowns' identity, not the pre-edit one.
    if (save_running()) {
        return;
    }
    stage_assign_form();
    if (form_.working.material.empty()) {
        show_save_problem(lv_tr("A spool needs a material."));
        return;
    }
    if (!helix::ams::is_declarable_color(form_.working.color_rgb)) {
        show_save_problem(lv_tr("A spool needs a color."));
        return;
    }
    add_spool(SpoolOp::CreateRegistry);
}
#endif

void AmsEditOverlay::add_spool(SpoolOp create) {
    save_change(saved_change(link_added_spool() ? SpoolOp::Take : create));
}

bool AmsEditOverlay::link_added_spool() {
    if (!added_spool_.any()) {
        return false;
    }
    set_spool_link(form_.working, added_spool_);
    return true;
}

bool AmsEditOverlay::save_running() const {
    return editor_.state.saving;
}

bool AmsEditOverlay::details_can_save() {
    read_detail_fields();
    if (form_.detail_working.price < 0) {
        show_save_problem(lv_tr("Values must not be negative"));
        return false;
    }
    if (form_.working.spoolman_id > 0 && form_.details_spool_id != form_.working.spoolman_id &&
        form_.details_changed() && spoolman_set_up()) {
        // The record those fields edit has not arrived, so there is nothing to
        // diff them against. Keep them, ask for the record again, and say so.
        show_save_problem(
            lv_tr("This spool's details haven't loaded from Spoolman yet. Try again."));
        if (!linked_fetch_pending_) {
            fetch_linked_spool();
        }
        return false;
    }
    return true;
}

void AmsEditOverlay::handle_save() {
    if (save_running()) {
        return;
    }
    spdlog::info("[AmsEditOverlay] Saving edits for slot {}", slot_index_);
    // A new spool is filed in Spoolman when the Add to Spoolman box is ticked, else assigned
    // to the lane alone.
    if (editor_.state.is_new) {
        save_new_spool(spoolman_set_up() && lv_subject_get_int(&add_to_spoolman_subject_) == 1);
        return;
    }
    if (!details_can_save()) {
        return;
    }
    if (form_.lane_settings_dirty() && !form_.spool_dirty()) {
        // Only the lane's settings changed: writing them is the whole save.
        if (commit_lane_settings_for_save()) {
            close_editor();
        }
        return;
    }
    form_.stage_selection(loaded_catalog());
    form_.stage_pending_color();
    save_change(saved_change(save_op(editor_)));
}

const SpoolInfo* AmsEditOverlay::listed_spool(int spoolman_id) const {
    const auto it =
        std::find_if(cached_spools_.begin(), cached_spools_.end(),
                     [spoolman_id](const SpoolInfo& spool) { return spool.id == spoolman_id; });
    return spoolman_id > 0 && it != cached_spools_.end() ? &*it : nullptr;
}

SpoolChange AmsEditOverlay::change_here() const {
    SpoolChange change = change_for_place(place_, api_, editor_.state.generation);
    change.slot_index = slot_index_;
    change.lane_label = editor_lane_label(slot_index_);
    return change;
}

SpoolChange AmsEditOverlay::change_from_form(SpoolOp op) const {
    SpoolChange change = change_here();
    if (const SpoolInfo* listed = listed_spool(form_.working.spoolman_id)) {
        change.listed = *listed;
    }
    form_.describe_change(change, op, lane_contradicts_linked_spool(), spoolman_set_up());
    return change;
}

SpoolChange AmsEditOverlay::saved_change(SpoolOp op) const {
    SpoolChange change = change_from_form(op);
    change.print_label = lv_subject_get_int(&print_label_subject_) == 1;
    return change;
}

void AmsEditOverlay::save_change(SpoolChange change) {
    EditorEvent save;
    save.kind = EditorEvent::Kind::Save;
    save.op = change.op;
    save.asks_identity = spool_change::must_ask_identity(change, spoolman_set_up());
    confirm_change(save, std::move(change));
}

void AmsEditOverlay::confirm_change(const EditorEvent& event, SpoolChange change) {
    // Kept only while "Different filament?" is open: its answer sends it.
    pending_change_ = std::move(change);
    dispatch(event);
}

void AmsEditOverlay::submit_pending(const EditorEffect& effect) {
    std::optional<SpoolChange> change = std::exchange(pending_change_, std::nullopt);
    if (!change) {
        spdlog::warn("[AmsEditOverlay] Slot {}: a submit with no change; nothing sent",
                     slot_index_);
        return;
    }
    // The lane's settings go to the backend with the save that carries them, and only once it is
    // decided: a refused one sends nothing, and the draft stays.
    if (!commit_lane_settings()) {
        EditorEvent refused;
        refused.kind = EditorEvent::Kind::Failed;
        refused.read = form_.lane_baseline;
        dispatch(refused);
        refuse_lane_settings();
        return;
    }
    if (effect.op == SpoolOp::Unlink && change->op == SpoolOp::Edit) {
        *change = as_unlink(std::move(*change));
    }
    change->update_record = change->update_record || effect.update_record;
    // A spool put in shows its Undo toast; a target that holds nothing (the panel's Add) has no
    // place to name, and the spool shows in its list.
    const SaveKind kind = editor_.state.saving_kind;
    change->announce =
        (kind == SaveKind::Save || kind == SaveKind::Pick) && static_cast<bool>(place_.commit);
    std::optional<SpoolInfo> details_before;
    if (!change->details_patch.empty()) {
        details_before = form_.detail_original;
        form_.detail_original = form_.detail_working;
    }
    change->on_settled = [this, token = object_lifetime_.token(), session = session_,
                          details_before](const SpoolSaveReport& report) {
        return token && session == session_ && !closed_ && settle_change(report, details_before);
    };
    SpoolSaveQueue::instance().submit(std::move(*change));
}

bool AmsEditOverlay::settle_change(const SpoolSaveReport& report,
                                   const std::optional<SpoolInfo>& details_before) {
    if (details_before && !report.details_saved && form_.detail_original.id == details_before->id) {
        form_.detail_original = *details_before;
    }
    if (report.dropped || !save_running()) {
        return false; // nothing on screen waits for it: the queue says how it went
    }
    if (report.saved) {
        added_spool_ = {}; // it is in the lane: the next add is another spool
    } else if (report.created.any()) {
        added_spool_ = report.created;
    }
    if (report.created.spoolman_id > 0) {
        // The new spool's label went out with it; another Save does not print a second.
        lv_subject_set_int(&print_label_subject_, 0);
    }
    const SaveKind kind = editor_.state.saving_kind;
    if (report.saved && kind == SaveKind::Remove) {
        last_held_ = report.base; // the empty screen remembers the spool that came out
    }
    EditorEvent outcome;
    outcome.kind = report.saved ? EditorEvent::Kind::Saved : EditorEvent::Kind::Failed;
    outcome.read = report.lane;
    outcome.other_spool = report.other_spool;
    if (!report.saved && !(report.declined && !report.details_saved)) {
        outcome.reason = report.message;
    }
    dispatch(outcome);
    if (closed_) {
        return false; // closed: the queue's toast over the next screen says how it went
    }
    show_draft();
    update_empty_page();
    if (!report.saved) {
        toast_if_covered(outcome.reason);
        return true;
    }
    if (report.created.spoolman_id > 0) {
        ToastManager::instance().show(
            ToastSeverity::SUCCESS,
            fmt::format(fmt::runtime(lv_tr("Added to Spoolman as #{}")), report.created.spoolman_id)
                .c_str(),
            2500);
    }
    if (report.details_held_back) {
        show_save_problem(lv_tr("Saved on this printer only. Spoolman is offline, so price, "
                                "location, lot and notes stay here unsaved."));
    } else if (!report.message.empty()) {
        ToastManager::instance().show(ToastSeverity::WARNING, report.message.c_str(), 4000);
    }
    return true;
}

void AmsEditOverlay::show_draft() {
    if (!editor_entered_) {
        return;
    }
    rest_selection();
    rebuild_option_lists();
    update_ui();
    populate_detail_fields();
}

void AmsEditOverlay::render_save_line(EditorScreen shown) {
    const std::string& error = editor_.state.error;
    if (error != save_error_buf_) {
        lv_subject_set_string(&save_error_subject_, error.c_str());
    }
    const int save_state = shown == EditorScreen::Saving ? kSaveWaiting
                           : error.empty()               ? kSaveIdle
                                                         : kSaveFailed;
    if (save_state == kSaveWaiting) {
        if (!save_wait_action_observer_) {
            update_save_wait_text();
            save_wait_action_observer_ = helix::ui::observe<int>(
                AmsState::instance().get_ams_action_subject(), this,
                [](AmsEditOverlay* self, int) { self->update_save_wait_text(); },
                AmsState::instance().get_subjects_lifetime());
        }
    } else {
        save_wait_action_observer_.reset();
    }
    if (lv_subject_get_int(&save_state_subject_) != save_state) {
        lv_subject_set_int(&save_state_subject_, save_state);
    }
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

void AmsEditOverlay::show_save_problem(const std::string& message) {
    EditorEvent problem;
    problem.kind = EditorEvent::Kind::Problem;
    problem.reason = message;
    dispatch(problem);
    toast_if_covered(message);
}

void AmsEditOverlay::clear_save_problem() {
    if (!editor_.state.error.empty()) {
        show_save_problem({});
    }
}

void AmsEditOverlay::toast_if_covered(const std::string& message) {
    if (message.empty() || !subjects_initialized_) {
        return;
    }
    // Only the summary has the line. Another page, the color page or the keypad hides it: say
    // it there too.
    lv_obj_t* top = helix::nav::top_overlay();
    if ((top != nullptr && top != overlay_root_) ||
        lv_subject_get_int(&page_subject_) != kPageSummary) {
        ToastManager::instance().show(ToastSeverity::WARNING, message.c_str(), 4000);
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
             // Use and the row around it both land here; the row carries its position.
             lv_obj_t* target = lv_event_get_current_target_obj(e);
             lv_obj_t* use = lv_obj_find_by_name(target, "row_use");
             lv_obj_t* row = use ? target : lv_obj_get_parent(target);
             // A tap on the row follows its Use: disabled (a pinned spool) or absent (the
             // lane's own) leaves the row inert.
             if (use && (lv_obj_has_state(use, LV_STATE_DISABLED) || lv_obj_is_hidden(use))) {
                 return;
             }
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
        {"ams_edit_save_cb", [](lv_event_t*) { get_ams_edit_overlay().handle_save(); }},
        {"ams_edit_start_new_cb",
         [](lv_event_t*) { get_ams_edit_overlay().handle_start_new_spool(); }},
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
        {"ams_edit_pick_star_cb",
         [](lv_event_t* e) {
             if (const auto i = helix::ui::event_user_int(e)) {
                 get_ams_edit_overlay().handle_pick_star(*i);
             }
         }},
        {"ams_edit_color_chip_cb",
         [](lv_event_t* e) {
             if (const auto i = helix::ui::event_user_int(e)) {
                 get_ams_edit_overlay().handle_color_chip(*i);
             }
         }},
        {"ams_edit_pick_filter_cb",
         [](lv_event_t* e) {
             if (const auto i = helix::ui::event_user_int(e)) {
                 get_ams_edit_overlay().handle_pick_filter(*i);
             }
         }},
        {"ams_edit_pick_search_cb",
         [](lv_event_t* e) {
             const char* text = lv_textarea_get_text(lv_event_get_target_obj(e));
             get_ams_edit_overlay().pick_search_debounce_.schedule(text ? text : "");
         }},
        {"ams_edit_open_lane_cb", [](lv_event_t*) { get_ams_edit_overlay().handle_lane_row(); }},
        {"ams_edit_runout_card_cb",
         [](lv_event_t*) { get_ams_edit_overlay().handle_runout_card(); }},
        {"ams_edit_open_details_cb",
         [](lv_event_t*) { get_ams_edit_overlay().open_sub(SubScreen::Details); }},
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
             editor.render();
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
        {"ams_edit_pa_row_cb", [](lv_event_t*) { get_ams_edit_overlay().handle_pa_row(); }},
        {"ams_edit_pa_clear_cb",
         [](lv_event_t*) { get_ams_edit_overlay().stage_pressure_advance(std::nullopt); }},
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
