// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_slot.h"

#include "ui_ams_detail_labels.h"
#include "ui_ams_lane_spool.h"
#include "ui_ams_slot_internal.h"
#include "ui_ams_slot_layout.h"
#include "ui_fonts.h"
#include "ui_humidity_drop.h"
#include "ui_text.h"
#include "ui_toolhead_badge.h"
#include "ui_utils.h"

#include "ams_lane_state.h"
#include "ams_shared_spool_lanes.h"
#include "ams_state.h"
#include "ams_types.h"
#include "core/data_root_resolver.h"
#include "core/observer_factory.h"
#include "core/observer_guard.h"
#include "core/static_subject_registry.h"
#include "core/temp_unit_subject.h"
#include "core/temperature_units.h"
#include "display_numbering.h"
#include "display_settings_manager.h"
#include "filament_display_name.h"
#include "filament_variants.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_parser.h"
#include "helix-xml/src/xml/lv_xml_widget.h"
#include "helix-xml/src/xml/parsers/lv_xml_obj_parser.h"
#include "helix/ui/text_metrics.h"
#include "lvgl/lvgl.h"
#include "lvgl/src/core/lv_obj_event_private.h" // lv_hit_test_info_t: LVGL exposes no accessor
#include "observe_language.h"
#include "panel_widget_size.h"
#include "theme_manager.h"
#include "ui/ams_drawing_utils.h"
#include "ui/ui_widget_helpers.h"
#include "widget_data_registry.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <memory>

using namespace helix;

// Per-widget user data (managed via static registry for safe shutdown)

/**
 * @brief User data stored on each ams_slot widget
 *
 * Contains the slot index and observer handles. Managed via static registry
 * rather than lv_obj user_data to ensure safe cleanup during lv_deinit().
 */
// Static registry mapping lv_obj_t* -> AmsSlotData*
// Used for safe cleanup during lv_deinit() when user_data may be unreliable
static helix::WidgetDataRegistry<AmsSlotData> s_slot_registry;

/// How many slots have been made (helix::ams_slots_made()).
static int s_slots_made = 0;

int helix::ams_slots_made() {
    return s_slots_made;
}

/**
 * @brief Get AmsSlotData for an object from the registry
 */
AmsSlotData* helix::get_slot_data(lv_obj_t* obj) {
    return s_slot_registry.get(obj);
}

/**
 * @brief Register slot data in the registry
 */
static void register_slot_data(lv_obj_t* obj, AmsSlotData* data) {
    s_slot_registry.set(obj, data);
}

/**
 * @brief Unregister and cleanup slot data
 */
static void unregister_slot_data(lv_obj_t* obj) {
    if (AmsSlotData* registered = s_slot_registry.get(obj)) {
        std::unique_ptr<AmsSlotData> data(registered);
        if (data) {
            // Use reset() to properly unsubscribe from subjects (which are alive
            // during normal widget deletion). This frees the LambdaObserverContext,
            // expiring weak_alive tokens so deferred callbacks in the UpdateQueue
            // are safely skipped. Using release() here caused use-after-free:
            // zombie observers would fire on subject changes, queue callbacks with
            // stale widget pointers, and crash in apply_status_badge (#579).
            //
            // Reset the dynamic-subject lifetime BEFORE its observer so the
            // observer's weak_ptr is already expired (secondary-backend subjects
            // are dynamic; wrong order = remove on a freed subject, #705).
            data->status_lifetime.reset();
            data->lane_state_lifetime.reset();
            data->material_lifetime.reset();
            data->name_lifetime.reset();
            data->status_observer.reset();
            data->lane_state_observer.reset();
            data->material_observer.reset();
            data->name_observer.reset();
            data->remaining_observer.reset();
            data->current_slot_observer.reset();
            data->filament_loaded_observer.reset();
            data->active_loaded_observer.reset();
            data->action_observer.reset();
            data->target_slot_observer.reset();
            data->temp_unit_observer.reset();
            data->language_observer.reset();
            data->print_state_observer.reset();
            data->extruder_velocity_observer.reset();
            data->animations_enabled_observer.reset();
            data->lane_motion_observer.reset();
            data->hidden_operation_observer.reset();
        }
        s_slot_registry.take(obj);
    }
}

/**
 * @brief Teardown cleanup: drop all slot data while widgets are still alive.
 *
 * Runs from StaticSubjectRegistry at every printer switch and before lv_deinit().
 * reset(), not release(): every guard carries its subject owner's lifetime token,
 * so it removes its observer from a live subject and skips one AmsState has
 * already freed, and either way frees the observer's context. After this, the
 * DELETE events fired later find nothing in the registry and are no-ops.
 */
static void cleanup_all_slot_data() {
    s_slot_registry.for_each([](lv_obj_t* /*obj*/, AmsSlotData* data) {
        if (!data)
            return;

        // Reset the dynamic-subject lifetime first (same #705 ordering as above).
        data->status_lifetime.reset();
        data->lane_state_lifetime.reset();
        data->material_lifetime.reset();
        data->name_lifetime.reset();
        data->status_observer.reset();
        data->lane_state_observer.reset();
        data->material_observer.reset();
        data->name_observer.reset();
        data->remaining_observer.reset();
        data->current_slot_observer.reset();
        data->filament_loaded_observer.reset();
        data->active_loaded_observer.reset();
        data->action_observer.reset();
        data->target_slot_observer.reset();
        data->temp_unit_observer.reset();
        data->language_observer.reset();
        data->print_state_observer.reset();
        data->extruder_velocity_observer.reset();
        data->animations_enabled_observer.reset();
        data->lane_motion_observer.reset();
        data->hidden_operation_observer.reset();

        delete data;
    });
    s_slot_registry.clear();
    spdlog::debug("[AmsSlot] Pre-deinit cleanup: all slot data released");
}

// Name and Material Labels

namespace helix::ui {
namespace {
/// What a slot's label reads, and whether its material line asks for a material.
struct SlotLabelLines : helix::SlotCardLines {
    bool asks = false;
};
} // namespace
} // namespace helix::ui
using helix::ui::SlotLabelLines;

/**
 * @brief Paint the name and material lines from the per-slot subjects.
 *
 * The widget owns its own label rendering so every ams_slot consumer -
 * AmsPanel, AmsOverviewPanel, AmsDetail - repaints on a name-only or
 * material-only change without any container re-reading it imperatively
 * (#1065). The material text comes from the spool family's shared rule,
 * helix::ui::lane_material_text(), keyed on the same lane_state subject that
 * drives the embedded spool widget so the label and the graphic cannot reach
 * opposite conclusions about one lane. helix::slot_card_lines() decides what
 * the two lines read; this only puts that on screen.
 *
 * Reads both subjects rather than taking an observer's value, because either
 * one changing changes what both lines read.
 */
static bool text_fits(const AmsSlotData* data, lv_obj_t* label, const std::string& text);
static SlotLabelLines slot_lines(const AmsSlotData* data, bool short_form) {
    AmsState& state = AmsState::instance();
    lv_subject_t* material_subject = state.get_slot_material_subject(data->slot_index);
    lv_subject_t* name_subject = state.get_slot_name_subject(data->slot_index);
    const char* material = material_subject ? lv_subject_get_string(material_subject) : "";
    const char* name = name_subject ? lv_subject_get_string(name_subject) : "";

    // A label standing above a drawn unit has its own share of the width, so it reads
    // like an uncrowded card's material line, alone. A spool with no material reads "?" at
    // any width: tap it to set one.
    const int shown = data->label_spread ? 1 : data->total_count;
    const bool asks = helix::ui::lane_material_kind(data->last_lane_state, material) ==
                      helix::ui::LaneMaterialKind::Unset;
    const char* material_text =
        asks ? "?" : helix::ui::lane_material_text(data->last_lane_state, material);
    SlotLabelLines lines;
    static_cast<helix::SlotCardLines&>(lines) = helix::slot_card_lines(
        name, material, material_text, shown, data->last_lane_state == helix::ui::LaneState::Empty);
    lines.asks = asks && lines.lower_is_material;
    if (data->label_spread) {
        lines.name.clear();
        // Too tight for whole names, a spread label reads its short form, which its unit keeps
        // apart from its neighbours' (filament::short_labels()); the lane card keeps the whole
        // name.
        if (short_form && material[0] && lines.lower == material)
            lines.lower = data->short_for == material
                              ? data->short_material
                              : ::filament::short_labels({std::string(material)}).front();
    }
    return lines;
}

/// Whether @p text fits the slot's width on one line in @p label's font. A slot not laid out
/// yet counts as fitting: its first SIZE_CHANGED repaints the label.
static bool text_fits(const AmsSlotData* data, lv_obj_t* label, const std::string& text) {
    if (text.empty() || !label || !data->container) {
        return true;
    }
    const int32_t room = lv_obj_get_content_width(data->container);
    if (room <= 0) {
        return true;
    }
    const lv_font_t* font = lv_obj_get_style_text_font(label, LV_PART_MAIN);
    const int32_t letter_space = lv_obj_get_style_text_letter_space(label, LV_PART_MAIN);
    return helix::ui::text_width(text.c_str(), font, letter_space) <= room;
}

static bool card_name_fits(const AmsSlotData* data, const std::string& name) {
    return text_fits(data, data->name_label, name);
}

/// What the card reads: slot_lines(), with a name too wide for the slot
/// dropped rather than cut to its first letters.
static SlotLabelLines card_lines(const AmsSlotData* data, bool short_form) {
    SlotLabelLines lines = slot_lines(data, short_form);
    if (!card_name_fits(data, lines.name)) {
        lines.name.clear();
    }
    return lines;
}

/**
 * The name line takes its row's space in every slot of the row or in none. The
 * spools stand below the label lines, so one slot laid out with the line and
 * its neighbours without it puts that slot's spool a line lower than theirs.
 */
static void apply_row_name_lines(lv_obj_t* row) {
    if (!row)
        return;
    bool any_name = false;
    const uint32_t count = lv_obj_get_child_count(row);
    for (uint32_t i = 0; i < count && !any_name; ++i) {
        const AmsSlotData* d = get_slot_data(lv_obj_get_child(row, (int32_t)i));
        any_name =
            d && d->slot_index >= 0 && d->name_label && !card_lines(d, d->label_short).name.empty();
    }
    for (uint32_t i = 0; i < count; ++i) {
        const AmsSlotData* d = get_slot_data(lv_obj_get_child(row, (int32_t)i));
        if (!d || !d->name_label)
            continue;
        // DECLARATIVE_OK: a row-wide decision over per-slot subjects
        if (any_name)
            lv_obj_set_hidden(d->name_label, false);
        else
            lv_obj_set_hidden(d->name_label, true);
    }
}

static void apply_slot_label(AmsSlotData* data) {
    if (!data || data->slot_index < 0)
        return;
    const SlotLabelLines lines = card_lines(data, data->label_short);

    if (data->material_label) {
        lv_label_set_text(data->material_label, lines.lower.c_str());
        // Asking for a material, it reads dimmer than a material (the label's user_2 style).
        // DECLARATIVE_OK: the dim look is the label's user_2 style; the state follows a rule
        // over two per-slot subjects
        lv_obj_set_state(data->material_label, LV_STATE_USER_2, lines.asks);
    }
    if (data->name_label) {
        // DECLARATIVE_OK: per-slot subjects whose index arrives after view creation
        lv_label_set_text(data->name_label, lines.name.c_str());
        apply_row_name_lines(data->container ? lv_obj_get_parent(data->container) : nullptr);
    }
}

/// A label spread over a drawn unit stands in room laid out for its text: a new name tells the
/// lane's listener (the unit view), which lays the labels out again where the width changed.
static void notify_label_spread(AmsSlotData* data) {
    if (data && data->label_spread && data->lane_spool)
        helix::ui::ams_lane_spool_notify(data->lane_spool);
}

/// What is left on the spool ("212m" or "412 g"), "" while the lane has neither. Whether the line
/// shows at all is the row's layout's to say (ams_slot_show_remaining()).
static void apply_lane_remaining(AmsSlotData* data, const char* text) {
    if (!data || !data->lane_remaining)
        return;
    // DECLARATIVE_OK: per-slot subject whose index arrives after view creation
    lv_label_set_text(data->lane_remaining, text ? text : "");
}

/// The lane's own climate: humidity, or "--" while its sensor has none, and
/// the temperature beside it when the lane reports one. Read from the system
/// info, which is where backends publish per-lane climate.
static void apply_lane_humidity(AmsSlotData* data, AmsBackend* backend) {
    if (!data->show_lane_humidity || !data->lane_humidity_text || !backend)
        return;
    char text[16] = "--";
    const auto info = AmsState::instance().system_info();
    const SlotInfo* slot = info ? info->get_slot_global(data->slot_index) : nullptr;
    const EnvironmentData* env = (slot && slot->environment) ? &*slot->environment : nullptr;
    if (env && env->has_humidity)
        snprintf(text, sizeof(text), "%d%%", (int)std::lround(env->humidity_pct));
    // DECLARATIVE_OK: per-slot reading with no per-slot humidity subject
    lv_label_set_text(data->lane_humidity_text, text);
    helix::ui::humidity_drop_set_value(
        data->lane_humidity_drop,
        (env && env->has_humidity) ? static_cast<int>(std::lround(env->humidity_pct * 10.0f)) : -1);

    if (!data->lane_temp_row || !data->lane_temp_text)
        return;
    const bool has_temp = env && env->has_temperature();
    char temp[16] = "";
    if (has_temp)
        snprintf(temp, sizeof(temp), "%s",
                 helix::units::format_display_temp(env->temperature_c).c_str());
    // DECLARATIVE_OK: per-slot reading with no per-slot temperature subject
    lv_label_set_text(data->lane_temp_text, temp);
    if (has_temp)
        lv_obj_set_hidden(data->lane_temp_row, false);
    else
        lv_obj_set_hidden(data->lane_temp_row, true);
}

/// Bind the drying badge to @p subject (nullptr unbinds it and leaves it hidden). The
/// slot index, and so the subject, arrives after the view is built, so the binding is
/// made here rather than in XML.
static void bind_drying_badge(AmsSlotData* data, lv_subject_t* subject) {
    if (!data || !data->drying_badge || data->drying_subject == subject)
        return;
    if (data->drying_subject) {
        lv_obj_remove_from_subject(data->drying_badge, data->drying_subject);
        for (lv_obj_t* icon : data->drying_icons) {
            if (icon)
                lv_obj_remove_from_subject(icon, data->drying_subject);
        }
    }
    data->drying_subject = subject;
    if (!subject) {
        lv_obj_set_hidden(data->drying_badge, true); // DECLARATIVE_OK: unbound
        return;
    }
    using helix::printer::ZoneDryingState;
    lv_obj_bind_flag_if_eq(data->drying_badge, subject, LV_OBJ_FLAG_HIDDEN,
                           static_cast<int>(ZoneDryingState::Idle));
    constexpr ZoneDryingState kIconState[4] = {ZoneDryingState::Queued, ZoneDryingState::Active,
                                               ZoneDryingState::Complete,
                                               ZoneDryingState::Cancelled};
    for (int i = 0; i < 4; ++i) {
        if (data->drying_icons[i])
            lv_obj_bind_flag_if_not_eq(data->drying_icons[i], subject, LV_OBJ_FLAG_HIDDEN,
                                       static_cast<int>(kIconState[i]));
    }
}

// Observer Callbacks

// Helper functions for observer logic (called by lambdas and initial triggers)

/**
 * @brief Set the badge's number text: the lane's spool number, not its index.
 *
 * A lane sharing another lane's spool (a fed toolhead lane) wears the storage
 * lane's number, so the two count one spool. Lanes that hold their own spool
 * keep the 1-based global order. Re-read on status changes: routing changes
 * arrive with them and the alias follows the routing.
 */
/// Shifts the badge's number so its drawn glyphs, not its line box, stand in the badge's middle.
static void center_badge_number(AmsSlotData* data) {
    if (!data || !data->slot_badge)
        return;
    const lv_point_t shift = helix::ui::text_ink_center_shift(
        lv_label_get_text(data->slot_badge),
        lv_obj_get_style_text_font(data->slot_badge, LV_PART_MAIN),
        lv_obj_get_style_text_letter_space(data->slot_badge, LV_PART_MAIN));
    // DECLARATIVE_OK: measured layout; the glyph box differs per digit and face
    lv_obj_set_style_translate_x(data->slot_badge, shift.x, LV_PART_MAIN);
    lv_obj_set_style_translate_y(data->slot_badge, shift.y, LV_PART_MAIN);
}

static void apply_badge_number(AmsSlotData* data) {
    if (!data || !data->slot_badge)
        return;
    AmsBackend* backend = AmsState::instance().get_backend();
    const int number = backend ? helix::spool_display_number(*backend, data->slot_index)
                               : helix::ui::lane_number(data->slot_index);
    lv_label_set_text(data->slot_badge, ams_draw::lane_badge_text(number).c_str());
    center_badge_number(data);
}

/**
 * @brief Color the status badge from the per-slot status subject.
 *
 * The badge itself always shows (every physical gate stays numbered/visible);
 * only its color tracks the status. Spool visibility/ghosting is NOT handled
 * here - the embedded ams_lane_spool renders that from the lane_state subject.
 */
static void apply_status_badge(AmsSlotData* data, int status_int) {
    if (!data)
        return;
    auto status = static_cast<SlotStatus>(status_int);
    data->last_status = status_int;
    if (!data->status_badge_bg)
        return;

    lv_color_t badge_bg = theme_manager_get_color("ams_badge_bg");
    switch (status) {
    case SlotStatus::AVAILABLE:
    case SlotStatus::LOADED:
    case SlotStatus::FROM_BUFFER:
        badge_bg = theme_manager_get_color("success");
        break;
    case SlotStatus::BLOCKED:
        badge_bg = theme_manager_get_color("danger");
        break;
    case SlotStatus::EMPTY:
        // Gray for empty, but the badge stays so all physical gates are visible
        badge_bg = theme_manager_get_color("ams_badge_bg");
        break;
    case SlotStatus::UNKNOWN:
    default:
        badge_bg = theme_manager_get_color("ams_badge_bg");
        break;
    }
    lv_obj_set_hidden(data->status_badge_bg, false);
    lv_obj_set_style_bg_color(data->status_badge_bg, badge_bg, LV_PART_MAIN);
    apply_badge_number(data);

    // Status fills are accents, so the label starts from the palette text colour and
    // shifts toward its pole as 4:1 needs
    if (data->slot_badge) {
        lv_color_t text_color =
            theme_manager_get_contrast_adjusted_text(theme_manager_get_color("text"), badge_bg);
        lv_obj_set_style_text_color(data->slot_badge, text_color, LV_PART_MAIN);
    }
    spdlog::trace("[AmsSlot] Slot {} status={} badge color applied", data->slot_index,
                  slot_status_to_string(status));
}

/**
 * @brief Apply the lane classification: label text + label ghost strength.
 *
 * The spool graphic's own presentation (hidden vs ghosted vs full) lives in
 * the embedded ams_lane_spool, driven by the same lane_state subject. What the
 * label needs on top of that: an Empty lane reads "Empty" at full strength, a
 * Ghosted lane dims its retained material in lockstep with the spool (#1065/
 * #1071 - the dimming says "assigned, not present").
 */
static void apply_lane_state(AmsSlotData* data, int state_int) {
    if (!data)
        return;
    data->last_lane_state = static_cast<helix::ui::LaneState>(state_int);
    const lv_opa_t text_opa =
        data->last_lane_state == helix::ui::LaneState::Ghosted ? ams_draw::kGhostOpa : LV_OPA_COVER;
    for (lv_obj_t* label : {data->name_label, data->material_label}) {
        if (label)
            lv_obj_set_style_text_opa(label, text_opa, LV_PART_MAIN);
    }
    // The labels' TEXT depends on the classification just recorded, so
    // re-derive it from the one rule now that last_lane_state is current.
    apply_slot_label(data);
}

// The current lane is marked by the spool's own glow, never a box on the slot.
static void set_spool_glow(AmsSlotData* data, helix::ui::SpoolHighlight highlight) {
    helix::ui::ams_lane_spool_set_highlight(data->lane_spool, highlight);
}

/**
 * @brief Apply current slot highlight logic
 *
 * The active slot's spool glows around its own silhouette.
 * Used by both current_slot and filament_loaded observers.
 */
static void apply_current_slot_highlight(AmsSlotData* data, int current_slot) {
    if (!data || !data->container) {
        return;
    }

    // Skip highlight updates while pulsing - animation takes precedence
    if (data->is_pulsing) {
        spdlog::trace("[AmsSlot] Slot {} skipping highlight update (pulsing)", data->slot_index);
        return;
    }

    // SINGLE SOURCE OF TRUTH for the active-lane highlight: the per-slot
    // active-loaded subject (AmsBackend::slot_is_actively_loaded(i), updated live
    // on every status sync). current_slot plus the aggregate
    // filament_loaded subject diverge on unload (the badge stays lit after an idle
    // unload while the top-right clears); the per-slot subject keeps both in
    // lockstep.
    lv_subject_t* active_loaded_subject =
        AmsState::instance().get_slot_active_loaded_subject(data->slot_index);
    bool is_active =
        active_loaded_subject ? (lv_subject_get_int(active_loaded_subject) != 0) : false;
    (void)current_slot; // retained for the pulse/observer signature only

    set_spool_glow(data,
                   is_active ? helix::ui::SpoolHighlight::Steady : helix::ui::SpoolHighlight::None);

    spdlog::debug("[AmsSlot] Slot {} highlight active={} (from slot_active_loaded subject)",
                  data->slot_index, is_active);
}

// Forward declaration (defined below in Animation section)
void ui_ams_slot_set_pulsing(lv_obj_t* obj, bool pulsing);

/**
 * @brief Evaluate whether this slot should be pulsing based on ams_action and current_slot.
 *
 * Called by both the action and current_slot observers. Automatically starts/stops
 * the pulse animation so any panel using ams_slot widgets gets consistent feedback
 * during filament operations.
 */
static void evaluate_pulse_state(AmsSlotData* data) {
    if (!data || !data->container) {
        return;
    }

    lv_subject_t* action_subject = AmsState::instance().get_ams_action_subject();
    lv_subject_t* slot_subject = AmsState::instance().get_current_slot_subject();
    lv_subject_t* target_subject = AmsState::instance().get_pending_target_slot_subject();
    if (!action_subject || !slot_subject) {
        return;
    }

    auto action = static_cast<AmsAction>(lv_subject_get_int(action_subject));
    int current_slot = lv_subject_get_int(slot_subject);
    int target_slot = target_subject ? lv_subject_get_int(target_subject) : -1;

    // The "is anything happening" question, defined once in ams_types.h. Broader
    // than what the step bar follows (IStepOperation::action_tracks_step_operation)
    // and deliberately backend-independent: a pulse on a slot that turns out not
    // to move is harmless.
    const bool is_active_operation = ams_action_is_busy(action);

    // Pulse the current slot during operations, AND the target slot during swaps
    // (so the user can see which slot filament is being loaded into)
    bool is_current = (current_slot == data->slot_index);
    bool is_target = (target_slot >= 0 && target_slot == data->slot_index);
    bool should_pulse = is_active_operation && (is_current || is_target);

    if (should_pulse && !data->is_pulsing) {
        if (!DisplaySettingsManager::instance().get_animations_enabled()) {
            return; // Static highlight will handle it
        }
        ui_ams_slot_set_pulsing(data->container, true);
    } else if (!should_pulse && data->is_pulsing) {
        ui_ams_slot_set_pulsing(data->container, false);
    }
}

bool helix::ui::slot_tool_badges_informative() {
    // Tool changers: the badge repeats the toolhead label.
    auto* backend = AmsState::instance().get_backend();
    if (backend && backend->should_hide_slot_tool_badge())
        return false;
    // A tool feeding the lane of its own number only repeats the lane badge.
    if (const auto info = AmsState::instance().system_info())
        return helix::ui::tool_badges_add_information(info->tool_to_slot_map, info->total_slots);
    return true;
}

/**
 * @brief Update tool badge based on slot's mapped_tool value
 *
 * Shows "T0", "T1", etc. when a tool is mapped to this slot.
 * Hidden when mapped_tool == -1 (no tool assigned), and when every tool feeds
 * the lane of its own number (tool_badges_add_information()). The hide policy is the
 * slot's own backend's: a mixed rig can pair a tool changer with a lane-based
 * system, and only the changer's slots get the redundant badge.
 */
static void apply_tool_badge(AmsSlotData* data, int mapped_tool,
                             const std::vector<int>& lane_tools) {
    if (!data || !data->tool_badge_bg) {
        return;
    }

    // A lane carrying several tools always has something to say, even where every tool
    // feeds the lane of its own number.
    if (lane_tools.size() < 2 && !helix::ui::slot_tool_badges_informative()) {
        lv_obj_set_hidden(data->tool_badge_bg, true);
        return;
    }

    if (mapped_tool >= 0) {
        data->badge_tool = mapped_tool;
        data->badge_lane_tools = lane_tools;
        helix::ui::paint_tool_badge(data->tool_badge_bg, mapped_tool, lane_tools,
                                    data->badge_compact);
        lv_obj_set_hidden(data->tool_badge_bg, false);
        spdlog::trace("[AmsSlot] Slot {} tool badge: T{}", data->slot_index, mapped_tool);
    } else {
        // No tool mapped - hide badge
        data->badge_tool = -1;
        data->badge_lane_tools.clear();
        lv_obj_set_hidden(data->tool_badge_bg, true);
        spdlog::trace("[AmsSlot] Slot {} tool badge: hidden", data->slot_index);
    }
}
// Widget Event Handler (for cleanup)

/**
 * @brief Event handler for widget lifecycle (DELETE event for cleanup)
 */
static void ams_slot_event_cb(lv_event_t* e) {
    lv_event_code_t code = lv_event_get_code(e);

    if (code == LV_EVENT_DELETE) {
        lv_obj_t* obj = lv_event_get_target_obj(e);
        if (!obj) {
            return;
        }

        // Use the registry for cleanup - more reliable than user_data during lv_deinit()
        unregister_slot_data(obj);
    } else if (code == LV_EVENT_SIZE_CHANGED) {
        // Whether the brand fits depends on the width the row gave the slot.
        lv_obj_t* obj = lv_event_get_target_obj(e);
        apply_slot_label(obj ? get_slot_data(obj) : nullptr);
    } else if (code == LV_EVENT_HIT_TEST) {
        lv_obj_t* obj = lv_event_get_target_obj(e);
        auto* info = static_cast<lv_hit_test_info_t*>(lv_event_get_param(e));
        const auto* data = obj ? get_slot_data(obj) : nullptr;
        if (!info || !data) {
            return;
        }
        lv_area_t area;
        lv_obj_get_coords(obj, &area);
        info->res =
            info->res && helix::ui::ams_slot_takes_tap(data->hit_band, area.x1, area.y1, area.x2,
                                                       area.y2, info->point->x, info->point->y);
    }
}

// Widget Creation (Internal)
/**
 * @brief Setup observers for a given slot index
 * Uses observer factory pattern for type-safe lambda observers
 */
static void setup_slot_observers(AmsSlotData* data) {
    if (data->slot_index < 0) {
        spdlog::warn("[AmsSlot] Invalid slot index {}, skipping observers", data->slot_index);
        return;
    }
    if (data->slot_index >= AmsState::kMaxSlots) {
        // AmsState warns once for the whole overflow; this slot stays unbound.
        spdlog::debug("[AmsSlot] Slot {} is past the subject ceiling, left unbound",
                      data->slot_index);
        return;
    }

    using helix::ui::observe;
    AmsState& state = AmsState::instance();

    // Get per-slot subjects through the token'd overloads; the paired
    // SubjectLifetime members keep the observers from firing on a subject
    // deinit_subjects() freed. Reset each lifetime BEFORE rebinding (the
    // accessor overwrites it).
    data->status_lifetime.reset();
    lv_subject_t* status_subject =
        state.get_slot_status_subject(data->slot_index, data->status_lifetime);
    lv_subject_t* lane_state_subject =
        state.get_slot_lane_state_subject(data->slot_index, data->lane_state_lifetime);
    lv_subject_t* current_slot_subject = state.get_current_slot_subject();
    lv_subject_t* filament_loaded_subject = state.get_filament_loaded_subject();

    // Capture container (lv_obj_t*) instead of data pointer to prevent
    // use-after-free when deferred callback executes after widget deletion.
    // The registry lookup acts as a validity check. (fixes #83)
    lv_obj_t* obj = data->container;
    if (status_subject) {
        data->status_observer = observe<int>(
            status_subject, obj,
            [](lv_obj_t* o, int status_int) {
                auto* d = get_slot_data(o);
                if (d)
                    apply_status_badge(d, status_int);
            },
            data->status_lifetime);
    }
    if (lane_state_subject) {
        data->lane_state_observer = observe<int>(
            lane_state_subject, obj,
            [](lv_obj_t* o, int state_int) {
                auto* d = get_slot_data(o);
                if (d)
                    apply_lane_state(d, state_int);
            },
            data->lane_state_lifetime);
    }
    // Per-slot material observer: the STRUCTURAL fix for material, mirroring
    // fill. The ams_slot widget owns its material label, so a material-only
    // change (type edited while color is unchanged) repaints on EVERY consumer
    // — AmsPanel, AmsOverviewPanel, AmsDetail — with no container re-reading it
    // imperatively (#1065, native ZMOD AD5X "material stuck, color updates").
    lv_subject_t* material_subject =
        state.get_slot_material_subject(data->slot_index, data->material_lifetime);
    if (material_subject) {
        data->material_observer = helix::ui::observe<const char*>(
            material_subject, obj,
            [](lv_obj_t* o, const char* /*mat*/) {
                auto* d = get_slot_data(o);
                if (!d)
                    return;
                apply_slot_label(d);
                notify_label_spread(d);
                // No spool re-derive on an identity-only change: AmsState
                // recomputes the lane classification on the same update, so the
                // lane_state subject fires and the embedded ams_lane_spool
                // ghosts (or un-ghosts) itself.
            },
            data->material_lifetime);
    }
    // Per-slot spool name: a different spool of the same material, or a
    // Spoolman identity arriving after first paint, changes only this.
    lv_subject_t* name_subject = state.get_slot_name_subject(data->slot_index, data->name_lifetime);
    if (name_subject) {
        data->name_observer = helix::ui::observe<const char*>(
            name_subject, obj,
            [](lv_obj_t* o, const char* /*name*/) {
                auto* d = get_slot_data(o);
                apply_slot_label(d);
                notify_label_spread(d);
            },
            data->name_lifetime);
    }

    lv_subject_t* remaining_subject = state.get_slot_remaining_subject(data->slot_index);
    if (remaining_subject) {
        data->remaining_observer = helix::ui::observe<const char*>(
            remaining_subject, obj,
            [](lv_obj_t* o, const char* text) { apply_lane_remaining(get_slot_data(o), text); },
            state.get_subjects_lifetime());
    } else {
        data->remaining_observer.reset();
    }

    bind_drying_badge(data, state.get_slot_drying_subject(data->slot_index));

    if (current_slot_subject) {
        data->current_slot_observer = observe<int>(
            current_slot_subject, obj,
            [](lv_obj_t* o, int current_slot) {
                auto* d = get_slot_data(o);
                if (d) {
                    evaluate_pulse_state(d);
                    apply_current_slot_highlight(d, current_slot);
                    apply_spool_spin(d);
                }
            },
            state.get_subjects_lifetime());
    }
    if (filament_loaded_subject) {
        // When filament_loaded changes, re-evaluate highlight using current_slot value
        data->filament_loaded_observer = observe<int>(
            filament_loaded_subject, obj,
            [](lv_obj_t* o, int /*loaded*/) {
                auto* d = get_slot_data(o);
                if (!d)
                    return;
                lv_subject_t* slot_subject = AmsState::instance().get_current_slot_subject();
                if (slot_subject) {
                    apply_current_slot_highlight(d, lv_subject_get_int(slot_subject));
                }
            },
            state.get_subjects_lifetime());
    }

    // Per-slot active-loaded observer: the SINGLE source driving the active-lane
    // highlight. Fires the instant slot_is_actively_loaded(i) flips on a status
    // sync (e.g. an idle unload clears it), so the badge tracks live load state.
    lv_subject_t* active_loaded_subject = state.get_slot_active_loaded_subject(data->slot_index);
    if (active_loaded_subject) {
        data->active_loaded_observer = observe<int>(
            active_loaded_subject, obj,
            [](lv_obj_t* o, int /*active*/) {
                auto* d = get_slot_data(o);
                if (d) {
                    evaluate_pulse_state(d);
                    apply_spool_spin(d);
                    apply_current_slot_highlight(d, d->slot_index);
                }
            },
            state.get_subjects_lifetime());
    }

    // Action observer: auto-pulse this slot during active filament operations
    lv_subject_t* action_subject = state.get_ams_action_subject();
    if (action_subject) {
        data->action_observer = observe<int>(
            action_subject, obj,
            [](lv_obj_t* o, int /*action*/) {
                auto* d = get_slot_data(o);
                if (d) {
                    evaluate_pulse_state(d);
                    apply_spool_spin(d);
                }
            },
            state.get_subjects_lifetime());
    }

    // Target slot observer: re-evaluate pulse when swap target changes
    lv_subject_t* target_subject = state.get_pending_target_slot_subject();
    if (target_subject) {
        data->target_slot_observer = observe<int>(
            target_subject, obj,
            [](lv_obj_t* o, int /*target*/) {
                auto* d = get_slot_data(o);
                if (d) {
                    evaluate_pulse_state(d);
                    apply_spool_spin(d);
                }
            },
            state.get_subjects_lifetime());
    }

    // The lane temperature reads in the display unit.
    data->temp_unit_observer = helix::ui::observe_temp_unit_change(obj, [](lv_obj_t* o) {
        if (auto* d = get_slot_data(o)) {
            apply_lane_humidity(d, AmsState::instance().get_backend());
        }
    });

    // The material line reads translated UI copy for an empty lane.
    data->language_observer = helix::ui::observe_language_change(obj, [](lv_obj_t* o) {
        if (auto* d = get_slot_data(o)) {
            apply_slot_label(d);
        }
    });

    observe_slot_spin(data);

    // Slots version observer: the badge number follows the whole spool table,
    // not only this lane's own status. A routing change re-numbers lanes that
    // had no status change of their own (a lane stops or starts sharing a
    // spool, and every lane after it shifts), and every such sync bumps this
    // subject.
    if (lv_subject_t* version_subject = state.get_slots_version_subject()) {
        data->slots_version_observer = observe<int>(
            version_subject, obj,
            [](lv_obj_t* o, int /*version*/) {
                auto* d = get_slot_data(o);
                if (!d)
                    return;
                apply_badge_number(d);
                // The lane's tools follow the same sync.
                if (AmsBackend* b = AmsState::instance().get_backend()) {
                    const SlotInfo s = b->get_slot_info(d->slot_index);
                    apply_tool_badge(d, s.mapped_tool, s.lane_tools);
                }
            },
            state.get_subjects_lifetime());
    }

    // Update slot badge with its spool's display number
    apply_badge_number(data);

    // Trigger initial updates from current subject values. lane_state applies
    // BEFORE material so the label rule reads a current classification on the
    // first paint.
    if (status_subject && data->status_observer) {
        apply_status_badge(data, lv_subject_get_int(status_subject));
    }
    if (lane_state_subject && data->lane_state_observer) {
        apply_lane_state(data, lv_subject_get_int(lane_state_subject));
    }
    if (current_slot_subject && data->current_slot_observer) {
        apply_current_slot_highlight(data, lv_subject_get_int(current_slot_subject));
    }
    if (material_subject && data->material_observer) {
        apply_slot_label(data);
    }
    apply_lane_remaining(data, remaining_subject && data->remaining_observer
                                   ? lv_subject_get_string(remaining_subject)
                                   : "");

    // Update tool badge from the backend. Material and the error glow are NOT read
    // here - material flows from the per-slot material subject via the observer
    // above, and the error glow is the embedded ams_lane_spool's, driven by the
    // has_error/severity subjects.
    AmsBackend* backend = state.get_backend();
    if (backend) {
        SlotInfo slot = backend->get_slot_info(data->slot_index);
        apply_tool_badge(data, slot.mapped_tool, slot.lane_tools);
    }

    spdlog::trace("[AmsSlot] Created observers for slot {}", data->slot_index);
}

// XML Handlers

/**
 * @brief XML create handler for ams_slot
 *
 * Creates the ams_slot widget by instantiating the ams_slot_view XML component
 * and then populating it with dynamic content (spool canvas, observers).
 */
static void* ams_slot_xml_create(lv_xml_parser_state_t* state, const char** attrs) {
    LV_UNUSED(attrs);

    void* parent = lv_xml_state_get_parent(state);

    // Create the XML-defined structure
    lv_obj_t* obj = static_cast<lv_obj_t*>(
        lv_xml_create(static_cast<lv_obj_t*>(parent), "ams_slot_view", nullptr));
    if (!obj) {
        spdlog::error(
            "[AmsSlot] Failed to create from XML - ams_slot_view component may not be registered");
        return nullptr;
    }

    ++s_slots_made;

    // Allocate user data
    auto data_ptr = std::make_unique<AmsSlotData>();
    data_ptr->slot_index = -1; // Will be set by xml_apply when slot_index attr is parsed
    AmsSlotData* data = data_ptr.get();
    data->container = obj;

    // Find XML-created children by name
    data->name_label = helix::ui::find_required(obj, "name_label", "AmsSlot");
    data->material_label = helix::ui::find_required(obj, "material_label", "AmsSlot");
    data->spool_container = helix::ui::find_required(obj, "spool_container", "AmsSlot");
    data->lane_spool = helix::ui::find_required(obj, "lane_spool", "AmsSlot");
    data->status_badge_bg = helix::ui::find_required(obj, "status_badge", "AmsSlot");
    data->slot_badge = helix::ui::find_required(obj, "slot_badge_label", "AmsSlot");
    data->tool_badge_bg = helix::ui::find_required(obj, "tool_badge", "AmsSlot");
    data->lane_humidity = lv_obj_find_by_name(obj, "lane_humidity");
    data->lane_humidity_text = lv_obj_find_by_name(obj, "lane_humidity_text");
    data->lane_humidity_drop = lv_obj_find_by_name(obj, "lane_humidity_icon");
    data->lane_temp_row = lv_obj_find_by_name(obj, "lane_temp_row");
    data->lane_temp_text = lv_obj_find_by_name(obj, "lane_temp_text");
    data->lane_remaining = lv_obj_find_by_name(obj, "lane_remaining");
    data->drying_badge = lv_obj_find_by_name(obj, "drying_badge");
    data->drying_icons[0] = lv_obj_find_by_name(obj, "drying_badge_queued");
    data->drying_icons[1] = lv_obj_find_by_name(obj, "drying_badge_active");
    data->drying_icons[2] = lv_obj_find_by_name(obj, "drying_badge_complete");
    data->drying_icons[3] = lv_obj_find_by_name(obj, "drying_badge_cancelled");

    // Validate required children were found
    if (!data->spool_container || !data->lane_spool) {
        return obj; // Return obj anyway so it gets cleaned up properly
    }

    // The current spool's glow spills past the spool container and the slot.
    helix::ui::pass_child_overhang(data->spool_container);
    helix::ui::pass_child_overhang(obj);

    // Set initial text on labels (direct imperative updates, no subject indirection)
    if (data->material_label) {
        lv_label_set_text(data->material_label, "--");
    }
    if (data->slot_badge) {
        lv_label_set_text(data->slot_badge, "?");
    }

    // Register for cleanup
    register_slot_data(obj, data_ptr.release());
    lv_obj_add_event_cb(obj, ams_slot_event_cb, LV_EVENT_DELETE, nullptr);
    lv_obj_add_event_cb(obj, ams_slot_event_cb, LV_EVENT_HIT_TEST, nullptr);
    lv_obj_add_event_cb(obj, ams_slot_event_cb, LV_EVENT_SIZE_CHANGED, nullptr);
    lv_obj_set_adv_hittest(obj, true);

    int32_t space_lg = theme_manager_get_spacing("space_lg");
    int32_t slot_width = (space_lg * 5) + 10; // ~90px - fits spool + padding
    lv_obj_set_width(obj, slot_width);

    spdlog::debug("[AmsSlot] Created widget from XML");

    return obj;
}

/**
 * @brief XML apply handler for ams_slot
 */
static void ams_slot_xml_apply(lv_xml_parser_state_t* state, const char** attrs) {
    void* item = lv_xml_state_get_item(state);
    lv_obj_t* obj = static_cast<lv_obj_t*>(item);

    if (!obj) {
        spdlog::error("[AmsSlot] NULL object in xml_apply");
        return;
    }

    // Apply standard lv_obj properties first
    lv_xml_obj_apply(state, attrs);

    auto* data = get_slot_data(obj);
    if (!data) {
        spdlog::error("[AmsSlot] No user data in xml_apply");
        return;
    }

    // Parse custom attributes
    for (int i = 0; attrs[i]; i += 2) {
        const char* name = attrs[i];
        const char* value = attrs[i + 1];

        if (strcmp(name, "slot_index") == 0) {
            int new_index = atoi(value);
            if (new_index != data->slot_index) {
                data->status_lifetime.reset();
                data->lane_state_lifetime.reset();
                data->material_lifetime.reset();
                data->name_lifetime.reset();
                data->status_observer.reset();
                data->lane_state_observer.reset();
                data->material_observer.reset();
                data->name_observer.reset();
                data->current_slot_observer.reset();
                data->filament_loaded_observer.reset();

                data->slot_index = new_index;

                // Point the embedded spool widget at the lane first - it owns
                // the color/fill/error observers for the graphic.
                helix::ui::ams_lane_spool_set_index(data->lane_spool, new_index);

                // Setup new observers
                setup_slot_observers(data);

                spdlog::debug("[AmsSlot] Set slot_index={}", data->slot_index);
            }
        } else if (strcmp(name, "fill_level") == 0) {
            // Creation-time fill (test panel); a later per-slot fill subject
            // value overrides it. Applied by the embedded spool widget, which
            // clamps.
            float fill = strtof(value, nullptr);
            helix::ui::ams_lane_spool_set_fill_level(data->lane_spool, fill);
            spdlog::trace("[AmsSlot] Set fill_level={:.2f}", fill);
        }
    }
}

// Public API

void ui_ams_slot_register(void) {
    // The view embeds <ams_lane_spool>; it must be registered before the view
    // is instantiated.
    ui_ams_lane_spool_register();

    // Register the XML component first (defines the structural template)
    lv_xml_register_component_from_file(
        helix::asset_component_uri("ui_xml/ams_slot_view.xml").c_str());

    // Register the custom widget (uses the XML template + adds dynamic behavior)
    lv_xml_register_widget("ams_slot", ams_slot_xml_create, ams_slot_xml_apply);

    // Self-register cleanup — ensures slot data is released before lv_deinit()
    // so that reset() can safely remove observers from live widgets
    // Registration is process-once; the slots observe printer subjects, so the cleanup
    // runs at every printer switch and stays registered for the next one.
    StaticSubjectRegistry::instance().register_deinit(
        "AmsSlotWidgets", cleanup_all_slot_data,
        StaticSubjectRegistry::Lifetime::ProcessRunOnSwitch);

    spdlog::debug("[AmsSlot] Registered ams_slot widget with XML system");
}

int ui_ams_slot_get_index(lv_obj_t* obj) {
    if (!obj) {
        return -1;
    }

    auto* data = get_slot_data(obj);
    if (!data) {
        return -1;
    }

    return data->slot_index;
}

void ui_ams_slot_set_index(lv_obj_t* obj, int slot_index) {
    if (!obj) {
        return;
    }

    auto* data = get_slot_data(obj);
    if (!data) {
        return;
    }

    if (slot_index == data->slot_index) {
        return; // No change
    }

    // Clear existing observers, dynamic-subject tokens first (#705)
    data->status_lifetime.reset();
    data->lane_state_lifetime.reset();
    data->material_lifetime.reset();
    data->name_lifetime.reset();
    data->status_observer.reset();
    data->lane_state_observer.reset();
    data->material_observer.reset();
    data->name_observer.reset();
    data->current_slot_observer.reset();
    data->filament_loaded_observer.reset();

    data->slot_index = slot_index;

    // Point the embedded spool widget at the lane first - it owns the
    // color/fill/error observers for the graphic.
    helix::ui::ams_lane_spool_set_index(data->lane_spool, slot_index);

    // Setup new observers
    setup_slot_observers(data);
}

void ui_ams_slot_refresh(lv_obj_t* obj) {
    if (!obj) {
        return;
    }

    auto* data = get_slot_data(obj);
    if (!data || data->slot_index < 0) {
        return;
    }

    // Only update non-observer properties here. Color, fill, status, lane
    // state, current-slot highlight, material and the error glow are all driven
    // by observers (this widget's or the embedded ams_lane_spool's).
    AmsBackend* backend = AmsState::instance().get_backend();
    if (backend) {
        SlotInfo slot = backend->get_slot_info(data->slot_index);
        apply_tool_badge(data, slot.mapped_tool, slot.lane_tools);
        apply_lane_humidity(data, backend);
    }

    spdlog::trace("[AmsSlot] Refreshed slot {}", data->slot_index);
}

// NAMESPACE_OK: the widget's C API, beside its siblings
void ui_ams_slot_set_lane_humidity_visible(lv_obj_t* obj, bool visible) {
    auto* data = get_slot_data(obj);
    if (!data || !data->lane_humidity)
        return;
    data->show_lane_humidity = visible;
    // DECLARATIVE_OK: shown per slot by the detail view's lid mode, which no subject carries
    if (visible)
        lv_obj_set_hidden(data->lane_humidity, false);
    else
        lv_obj_set_hidden(data->lane_humidity, true);
    AmsBackend* backend = AmsState::instance().get_backend();
    if (visible && data->slot_index >= 0)
        apply_lane_humidity(data, backend);
}

// NAMESPACE_OK: the widget's C API, beside its siblings
lv_obj_t* ui_ams_slot_get_lane_humidity(lv_obj_t* obj) {
    auto* data = get_slot_data(obj);
    return data ? data->lane_humidity : nullptr;
}

// NAMESPACE_OK: the widget's C API, beside its siblings
void ui_ams_slot_set_spool_size(lv_obj_t* obj, int32_t spool_size) {
    auto* data = get_slot_data(obj);
    if (!data || !data->lane_spool || !data->spool_container || spool_size <= 0)
        return;
    helix::ui::ams_lane_spool_set_size(data->lane_spool, spool_size);
    // DECLARATIVE_OK: measured layout; the drawn unit sizes its spools to the width
    lv_obj_set_size(data->spool_container, spool_size, spool_size);
}

// NAMESPACE_OK: the widget's C API, beside its siblings
void ui_ams_slot_set_badge_size(lv_obj_t* obj, int32_t d, const lv_font_t* font) {
    auto* data = get_slot_data(obj);
    if (!data || !data->status_badge_bg)
        return;
    if (d <= 0)
        d = theme_manager_get_spacing("ams_slot_status_badge_size");
    // DECLARATIVE_OK: measured layout; the badge grows with the unit's drawing
    lv_obj_set_height(data->status_badge_bg, d);
    lv_obj_set_style_min_width(data->status_badge_bg, d, LV_PART_MAIN);
    lv_obj_set_style_radius(data->status_badge_bg, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    if (data->slot_badge) {
        lv_obj_set_style_text_font(
            data->slot_badge, font ? font : theme_manager_get_font("font_small"), LV_PART_MAIN);
    }
    center_badge_number(data);
}

// NAMESPACE_OK: the widget's C API, beside its siblings
void ui_ams_slot_set_badge_marks(lv_obj_t* obj, bool plus, bool error,
                                 helix::SlotError::Severity severity, bool hollow) {
    auto* data = get_slot_data(obj);
    if (!data || !data->status_badge_bg)
        return;
    // DECLARATIVE_OK: per-lane state with no subject; an empty bay's badge is outlined: the
    // badges' dark fill, a ring in the text color round it, the number at full contrast.
    if (hollow)
        lv_obj_set_style_bg_color(data->status_badge_bg, theme_manager_get_color("ams_badge_bg"),
                                  LV_PART_MAIN);
    lv_obj_set_style_border_color(
        data->status_badge_bg, theme_manager_get_color(hollow ? "text" : "card_bg"), LV_PART_MAIN);
    lv_obj_set_style_border_width(data->status_badge_bg,
                                  hollow ? 2 : theme_manager_get_spacing("ams_slot_badge_border_w"),
                                  LV_PART_MAIN);
    if (!hollow && data->badge_hollow)
        apply_status_badge(data, data->last_status); // the status's own fill and number color
    data->badge_hollow = hollow;
    if (hollow && data->slot_badge)
        lv_obj_set_style_text_color(
            data->slot_badge,
            theme_manager_get_contrast_adjusted_text(theme_manager_get_color("text"),
                                                     theme_manager_get_color("ams_badge_bg")),
            LV_PART_MAIN);
    if (lv_obj_t* icon = lv_obj_find_by_name(data->status_badge_bg, "badge_plus"))
        lv_obj_set_hidden(icon, !plus); // DECLARATIVE_OK: per-lane state with no subject
    if (lv_obj_t* dot = lv_obj_find_by_name(data->status_badge_bg, "badge_error_dot"))
        ams_draw::update_error_badge(dot, error, severity,
                                     DisplaySettingsManager::instance().get_animations_enabled());
}

// NAMESPACE_OK: the widget's C API, beside its siblings
lv_obj_t* ui_ams_slot_get_material_label(lv_obj_t* obj) {
    auto* data = get_slot_data(obj);
    return data ? data->material_label : nullptr;
}

// NAMESPACE_OK: the widget's C API, beside its siblings
std::string ui_ams_slot_get_material_text(lv_obj_t* obj) {
    const auto* data = get_slot_data(obj);
    return data ? ui_ams_slot_get_material_text(obj, data->label_short) : std::string();
}

// NAMESPACE_OK: the widget's C API, beside its siblings
std::string ui_ams_slot_get_material_text(lv_obj_t* obj, bool short_form) {
    const auto* data = get_slot_data(obj);
    if (!data || !data->material_label)
        return {};
    if (data->slot_index < 0)
        return lv_label_get_text(data->material_label);
    return card_lines(data, short_form).lower;
}

// NAMESPACE_OK: the widget's C API, beside its siblings
bool ui_ams_slot_shows_multi_tool_badge(lv_obj_t* obj) {
    const auto* data = get_slot_data(obj);
    return data && data->badge_lane_tools.size() >= 2 && data->tool_badge_bg &&
           !lv_obj_is_hidden(data->tool_badge_bg);
}

// NAMESPACE_OK: the widget's C API, beside its siblings
bool ui_ams_slot_set_tool_compact(lv_obj_t* obj, bool compact) {
    auto* data = get_slot_data(obj);
    if (!data || data->badge_lane_tools.size() < 2 || !data->tool_badge_bg)
        return false;
    if (data->badge_compact != compact) {
        data->badge_compact = compact;
        helix::ui::paint_tool_badge(data->tool_badge_bg, data->badge_tool, data->badge_lane_tools,
                                    compact);
    }
    return true;
}

// NAMESPACE_OK: the widget's C API, beside its siblings
void ui_ams_slot_set_label_short(lv_obj_t* obj, bool short_form) {
    auto* data = get_slot_data(obj);
    if (!data || data->label_short == short_form)
        return;
    data->label_short = short_form;
    apply_slot_label(data);
}

// NAMESPACE_OK: the widget's C API, beside its siblings
void ui_ams_slot_set_short_material(lv_obj_t* obj, const std::string& material,
                                    const std::string& short_text) {
    auto* data = get_slot_data(obj);
    if (!data || (data->short_for == material && data->short_material == short_text))
        return;
    data->short_for = material;
    data->short_material = short_text;
    if (data->label_short)
        apply_slot_label(data);
}

// NAMESPACE_OK: the widget's C API, beside its siblings
void ui_ams_slot_hide_leader(lv_obj_t* obj) {
    auto* data = get_slot_data(obj);
    if (data && data->leader_line)
        lv_obj_set_hidden(data->leader_line, true); // DECLARATIVE_OK: the view draws leaders
}

// NAMESPACE_OK: the widget's C API, beside its siblings
lv_obj_t* ui_ams_slot_get_status_badge(lv_obj_t* obj) {
    auto* data = get_slot_data(obj);
    return data ? data->status_badge_bg : nullptr;
}

// NAMESPACE_OK: the widget's C API, beside its siblings
lv_obj_t* ui_ams_slot_get_tool_badge(lv_obj_t* obj) {
    auto* data = get_slot_data(obj);
    return data ? data->tool_badge_bg : nullptr;
}

// NAMESPACE_OK: the widget's C API, beside its siblings
void ui_ams_slot_move_tool_badge_to_layer(lv_obj_t* obj, lv_obj_t* labels_layer) {
    auto* data = get_slot_data(obj);
    if (!data || !labels_layer || !data->tool_badge_bg ||
        lv_obj_get_parent(data->tool_badge_bg) == labels_layer)
        return;
    lv_obj_set_parent(data->tool_badge_bg, labels_layer);
    lv_obj_set_align(data->tool_badge_bg, LV_ALIGN_DEFAULT);
}

// NAMESPACE_OK: the widget's C API, beside its siblings
lv_obj_t* ui_ams_slot_get_spool_container(lv_obj_t* obj) {
    auto* data = get_slot_data(obj);
    return data ? data->spool_container : nullptr;
}

float ui_ams_slot_get_fill_level(lv_obj_t* obj) {
    if (!obj) {
        return 1.0f; // Default to full
    }

    auto* data = get_slot_data(obj);
    if (!data) {
        return 1.0f;
    }

    // The embedded spool widget owns the fill render; report what it applied.
    return helix::ui::ams_lane_spool_get_fill_level(data->lane_spool);
}

void helix::ui::ams_slot_set_hit_band(lv_obj_t* obj, const AmsSlotHitBand& band) {
    auto* data = obj ? get_slot_data(obj) : nullptr;
    if (!data) {
        return;
    }
    data->hit_band = band;
    data->hit_band.left_inset = std::max<int32_t>(0, band.left_inset);
    data->hit_band.right_inset = std::max<int32_t>(0, band.right_inset);
    data->hit_band.tube_drop = std::max<int32_t>(0, band.tube_drop);
    // LVGL asks the slot only about points within its extended click area.
    lv_obj_set_ext_click_area(obj, data->hit_band.tube_drop);
}

int32_t helix::ui::ams_slot_remaining_width(lv_obj_t* obj, const char* text) {
    const auto* data = get_slot_data(obj);
    if (!data || !data->lane_remaining)
        return 0;
    return helix::ui::text_width(
        text, lv_obj_get_style_text_font(data->lane_remaining, LV_PART_MAIN),
        lv_obj_get_style_text_letter_space(data->lane_remaining, LV_PART_MAIN));
}

void helix::ui::ams_slot_show_remaining(lv_obj_t* obj, bool show) {
    const auto* data = get_slot_data(obj);
    if (!data || !data->material_label || !data->lane_remaining ||
        lv_obj_is_hidden(data->lane_remaining) == !show)
        return;
    lv_obj_set_hidden(data->lane_remaining, !show); // DECLARATIVE_OK: measured layout
    // DECLARATIVE_OK: measured layout; the line stands in the padding
    lv_obj_set_style_pad_bottom(data->material_label,
                                show ? lv_font_get_line_height(lv_obj_get_style_text_font(
                                           data->lane_remaining, LV_PART_MAIN))
                                     : 0,
                                LV_PART_MAIN);
}

// NAMESPACE_OK: the widget's C API, beside its siblings
void ui_ams_slot_set_layout_info(lv_obj_t* obj, int slot_index, int total_count, int label_rows,
                                 int spool_rows) {
    if (!obj) {
        return;
    }

    auto* data = get_slot_data(obj);
    if (!data) {
        return;
    }

    data->total_count = total_count;

    const UiBreakpoint bp = helix::widget_size::current_breakpoint();
    const helix::ui::AmsLabelRow placement =
        label_rows > 0   ? helix::ui::ams_alternate_row(slot_index, label_rows)
        : spool_rows > 1 ? helix::ui::AmsLabelRow{}
                         : helix::ui::ams_stagger_row(slot_index, total_count, bp);
    const int stagger_rows = placement.rows;
    const int row = placement.row;
    data->label_on_layer = label_rows > 0 || stagger_rows > 1;
    data->label_spread = label_rows > 0;

    // Staggered labels below the medium breakpoint take the extra-small font, so
    // their rows stay one short line apart. A label over a drawn unit keeps the face the
    // unit view gives it, which grows with the drawing.
    const char* font_name = lv_xml_get_const(
        NULL, stagger_rows > 1 && bp < UiBreakpoint::Medium ? "font_xs" : "font_small");
    const lv_font_t* label_font =
        data->label_spread && data->material_label
            ? lv_obj_get_style_text_font(data->material_label, LV_PART_MAIN)
        : font_name ? lv_xml_get_font(NULL, font_name)
                    : &noto_sans_16;
    // The remaining line stands in the label's own bottom padding.
    const int32_t remaining_height =
        data->material_label ? lv_obj_get_style_pad_bottom(data->material_label, LV_PART_MAIN) : 0;
    const int32_t line_height = lv_font_get_line_height(label_font) + remaining_height;
    const int32_t row_height =
        helix::ui::ams_stagger_row_height(line_height - remaining_height, bp) + remaining_height;
    if (data->material_label && (stagger_rows > 1 || spool_rows > 1) && !data->label_spread) {
        // DECLARATIVE_OK: computed font; the stagger rows are sized from it. The
        // label is held to one line, so its height follows the font. Over staggered spools
        // it takes its card's face again.
        lv_obj_set_style_text_font(data->material_label, label_font, LV_PART_MAIN);
    }

    // For staggered labels, we use absolute positioning
    // Remove label from flex flow and position it at the correct stagger row
    if (data->material_label && data->label_on_layer) {
        int32_t total_label_height = row_height * stagger_rows;

        // Remove label from flex layout - it will be positioned absolutely
        lv_obj_set_ignore_layout(data->material_label, true);

        // Add padding to container top to make room for staggered labels
        lv_obj_set_style_pad_top(obj, total_label_height, LV_PART_MAIN);

        // IMPORTANT: lv_obj_set_pos() positions relative to CONTENT area (after padding)
        // To place label in padding area (ABOVE spool), we need NEGATIVE Y values:
        //   - pad_top creates space above content
        //   - y=0 in content coords = at the spool (wrong!)
        //   - y=-pad_top = at top of container (in padding area)
        //
        // Row 0 (closest to spool): y = -row_height (just above content/spool)
        // Row 1 (middle):           y = -2 * row_height
        // Row 2 (top):              y = -3 * row_height (at top of padding area)
        int32_t label_y = -static_cast<int32_t>((row + 1) * row_height);

        // Center label horizontally, position at stagger row
        lv_obj_set_width(data->material_label, lv_pct(100));
        lv_obj_set_style_text_align(data->material_label, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
        lv_obj_set_pos(data->material_label, 0, label_y);

        if (!data->leader_line) {
            data->leader_line = lv_line_create(obj);
            lv_obj_set_ignore_layout(data->leader_line, true);
            lv_obj_set_clickable(data->leader_line, true);
            lv_obj_set_event_bubble(data->leader_line, true);

            // Style: dashed line using theme color
            lv_obj_set_style_line_color(data->leader_line, theme_manager_get_color("text_muted"),
                                        LV_PART_MAIN);
            lv_obj_set_style_line_width(data->leader_line, 1, LV_PART_MAIN);
            lv_obj_set_style_line_dash_width(data->leader_line, 4, LV_PART_MAIN);
            lv_obj_set_style_line_dash_gap(data->leader_line, 3, LV_PART_MAIN);
            lv_obj_set_style_line_opa(data->leader_line, LV_OPA_70, LV_PART_MAIN);
        }

        // Ensure container allows overflow for lines in padding area
        lv_obj_set_overflow_visible(obj, true);

        // Position line from label bottom (with small gap) to spool top
        // lv_obj_align() positions relative to CONTENT area (after padding)
        int32_t label_gap = 3; // Small gap between label and line
        int32_t line_start_y = label_y + line_height + label_gap; // Negative (in content coords)
        int32_t line_end_y = 0;                                   // Spool top
        // A row-0 label sits right on its spool when rows are tight: no leader.
        int32_t leader_length = std::max<int32_t>(0, line_end_y - line_start_y);

        // Set line points (relative to line object position)
        data->leader_points[0].x = 0;
        data->leader_points[0].y = 0;
        data->leader_points[1].x = 0;
        data->leader_points[1].y = leader_length;
        lv_line_set_points(data->leader_line, data->leader_points, 2);

        // Position line object at horizontal center, starting below label
        lv_obj_align(data->leader_line, LV_ALIGN_TOP_MID, 0, line_start_y);
        lv_obj_set_hidden(data->leader_line, false);

        spdlog::debug("[AmsSlot] Slot {} layout: row={}/{}, label_y={}, leader_len={}", slot_index,
                      row, stagger_rows, label_y, leader_length);
    } else if (data->material_label) {
        // No staggering - keep label in flex flow at default position
        lv_obj_set_ignore_layout(data->material_label, false);
        lv_obj_set_style_pad_top(obj, theme_manager_get_spacing("space_xxs"),
                                 LV_PART_MAIN); // Original padding

        // Hide leader line if it exists
        if (data->leader_line) {
            lv_obj_set_hidden(data->leader_line, true);
        }

        spdlog::debug("[AmsSlot] Slot {} layout: no stagger (count={})", slot_index, total_count);
    }

    // The slot count decides whether the card has room for a name line.
    apply_slot_label(data);
}

void ui_ams_slot_move_label_to_layer(lv_obj_t* obj, lv_obj_t* labels_layer, int32_t slot_center_x,
                                     int32_t max_width) {
    auto* data = get_slot_data(obj);
    if (!data || !labels_layer) {
        return;
    }

    // Only move if we have a label that's been set up for staggering
    if (!data->material_label) {
        return;
    }

    // Check if label is using staggered positioning (IGNORE_LAYOUT flag set by set_layout_info)
    if (!lv_obj_is_ignore_layout(data->material_label)) {
        // Not staggered - don't move
        return;
    }

    // The label was positioned with negative Y in the slot's CONTENT coordinate system.
    // Content coords start AFTER padding, so negative Y means "above content, in padding area".
    // To convert to labels_layer coords, we need:
    //   absolute_y = slot_y + slot_pad_top + label_relative_y
    // Where label_relative_y is negative.
    int32_t slot_pad_top = lv_obj_get_style_pad_top(obj, LV_PART_MAIN);
    int32_t label_relative_y = lv_obj_get_y(data->material_label); // Negative
    int32_t label_y = slot_pad_top + label_relative_y;             // e.g., 60 + (-30) = 30

    // Reparent label to labels_layer
    lv_obj_set_parent(data->material_label, labels_layer);
    // The layer handles no taps: the label passes them to the lane or drawing under it
    lv_obj_set_clickable(data->material_label, false);

    // A label sharing its row with near neighbours keeps to its span and ellipsizes.
    if (max_width > 0)
        lv_obj_set_width(data->material_label, max_width);

    // Get label width for centering
    lv_obj_update_layout(data->material_label);
    int32_t label_width = lv_obj_get_width(data->material_label);

    // Position at slot center X with converted Y
    int32_t label_x = slot_center_x - label_width / 2;
    lv_obj_set_pos(data->material_label, label_x, label_y);

    // Reparent and reposition leader line if it exists
    if (data->leader_line && !lv_obj_is_hidden(data->leader_line)) {
        lv_obj_set_parent(data->leader_line, labels_layer);
        lv_obj_set_clickable(data->leader_line, false);

        // CRITICAL: Clear any stored alignment from set_layout_info() which used LV_ALIGN_TOP_MID
        // After reparenting, the old alignment would reference labels_layer dimensions incorrectly
        lv_obj_set_align(data->leader_line, LV_ALIGN_DEFAULT);

        // Recalculate line position based on label position
        // Line goes from just below label to spool top (slot_pad_top in labels_layer coords)
        lv_obj_update_layout(data->material_label);
        int32_t label_height = lv_obj_get_height(data->material_label);
        int32_t label_gap = 3;
        int32_t line_start_y = label_y + label_height + label_gap;
        int32_t line_end_y = slot_pad_top; // Spool top in labels_layer coords

        // Update line points for new length
        int32_t leader_length = std::max<int32_t>(0, line_end_y - line_start_y);
        data->leader_points[0].x = 0;
        data->leader_points[0].y = 0;
        data->leader_points[1].x = 0;
        data->leader_points[1].y = leader_length;
        lv_line_set_points(data->leader_line, data->leader_points, 2);

        // Position line at slot center X using absolute positioning
        // lv_line draws from its object position, so line at x=slot_center_x draws there
        lv_obj_set_pos(data->leader_line, slot_center_x, line_start_y);

        // Restore normal line styling (dashed, subtle)
        lv_obj_set_style_line_color(data->leader_line, theme_manager_get_color("text_muted"),
                                    LV_PART_MAIN);
        lv_obj_set_style_line_width(data->leader_line, 1, LV_PART_MAIN);
        lv_obj_set_style_line_opa(data->leader_line, LV_OPA_70, LV_PART_MAIN);

        spdlog::debug("[AmsSlot] Slot {} leader: x={}, start_y={}, end_y={}, length={}",
                      data->slot_index, slot_center_x, line_start_y, line_end_y, leader_length);
    }

    spdlog::debug("[AmsSlot] Slot {} label moved to layer at x={}, y={} (pad_top={}, rel_y={})",
                  data->slot_index, label_x, label_y, slot_pad_top, label_relative_y);
}

void ui_ams_slot_detach_layers(lv_obj_t* obj) {
    auto* data = get_slot_data(obj);
    if (!data)
        return;

    // Null out pointers to widgets that were reparented to badge_layer / labels_layer.
    // These widgets will be deleted by lv_obj_clean() on those layers during rebuild,
    // BEFORE this slot's DELETE event fires and unregister_slot_data() runs.
    // Without nulling, deferred observer callbacks find non-null but dangling pointers
    // and crash in apply_status_badge() (#604).
    data->status_badge_bg = nullptr;
    data->slot_badge = nullptr;
    data->material_label = nullptr;
    data->lane_remaining = nullptr; // inside material_label
    // A leader on the labels layer outlives this slot, but its points live in this slot's
    // data: it must stop reading them before the slot is freed.
    if (data->leader_line && lv_obj_get_parent(data->leader_line) != obj)
        lv_line_set_points(data->leader_line, nullptr, 0);
    data->leader_line = nullptr;
    // The tool tag too, once it stands on the labels layer, outside the slot.
    bool tag_in_slot = false;
    for (lv_obj_t* o = data->tool_badge_bg; o && !tag_in_slot; o = lv_obj_get_parent(o))
        tag_in_slot = o == obj;
    if (!tag_in_slot) {
        data->tool_badge_bg = nullptr;
    }
}

void ui_ams_slot_move_badge_to_layer(lv_obj_t* obj, lv_obj_t* badge_layer, int32_t slot_center_x) {
    auto* data = get_slot_data(obj);
    if (!data || !badge_layer || !data->status_badge_bg || !data->spool_container) {
        return;
    }

    // The badge sits on the corner of the spool as drawn. The fixed-size
    // spool_container is no anchor: the graphic scales with the breakpoint, so
    // it is smaller than the container on small screens and larger on big ones.
    lv_obj_t* spool =
        data->lane_spool ? lv_obj_find_by_name(data->lane_spool, "spool_graphic") : nullptr;
    if (!spool)
        spool = data->spool_container;

    lv_obj_update_layout(obj);
    int32_t badge_w = lv_obj_get_width(data->status_badge_bg);
    int32_t badge_h = lv_obj_get_height(data->status_badge_bg);

    // Measured against the slot, not summed from the labels: a staggered label
    // stands outside the flow, in rows the slot's top padding already holds. A staggered front
    // row's slot stands its top margin below the row's top.
    lv_area_t slot_area;
    lv_area_t spool_area;
    lv_obj_get_coords(obj, &slot_area);
    lv_obj_get_coords(spool, &spool_area);
    const int32_t slot_left_center = (slot_area.x2 - slot_area.x1 + 1) / 2;
    const int32_t spool_right = spool_area.x2 + 1 - slot_area.x1 - slot_left_center;
    const int32_t spool_bottom =
        spool_area.y2 + 1 - slot_area.y1 + lv_obj_get_style_margin_top(obj, LV_PART_MAIN);
    // The badge's own translate_x/y still applies on the layer, as it does in the slot.
    int32_t badge_x = slot_center_x + spool_right - badge_w;
    int32_t badge_y = spool_bottom - badge_h;
    // The spool container is wider than a narrow slot, so an end lane's corner
    // can stand past the row; the layer clips there, so the badge stays inside.
    // A layer not laid out yet has no width to hold it in.
    const int32_t layer_w = lv_obj_get_content_width(badge_layer);
    if (layer_w > badge_w)
        badge_x = LV_CLAMP(0, badge_x, layer_w - badge_w);

    // Reparent to badge_layer
    lv_obj_set_parent(data->status_badge_bg, badge_layer);
    lv_obj_set_align(data->status_badge_bg, LV_ALIGN_DEFAULT);
    lv_obj_set_pos(data->status_badge_bg, badge_x, badge_y);

    spdlog::debug("[AmsSlot] Slot {} badge moved to layer at x={}, y={}", data->slot_index, badge_x,
                  badge_y);
}

// Pulse Animation for Loading Operations

void ui_ams_slot_set_pulsing(lv_obj_t* obj, bool pulsing) {
    if (!obj) {
        return;
    }

    auto* data = get_slot_data(obj);
    if (!data || !data->spool_container) {
        return;
    }

    // Update pulsing flag BEFORE applying the highlight
    data->is_pulsing = pulsing;

    if (!pulsing) {
        // Restore to current static state (active highlight or no highlight)
        lv_subject_t* current_slot_subject = AmsState::instance().get_current_slot_subject();
        if (current_slot_subject) {
            apply_current_slot_highlight(data, lv_subject_get_int(current_slot_subject));
        }
        spdlog::debug("[AmsSlot] Slot {} pulse stopped", data->slot_index);
        return;
    }

    set_spool_glow(data, helix::ui::SpoolHighlight::Pulse);
    spdlog::debug("[AmsSlot] Slot {} pulse started on the spool glow", data->slot_index);
}
