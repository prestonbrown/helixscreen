// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include "lvgl/lvgl.h"

/**
 * @file ui_ams_lane_spool.h
 * @brief Custom LVGL XML widget: one lane's spool visual
 *
 * The spool rendering counterpart of ams_lane_bar: a round spool graphic
 * (pseudo-3D canvas or flat concentric rings, per /ams/spool_style) plus the
 * empty-lane placeholder and the error glow or dot. All of it is driven by AmsState's
 * per-slot subjects:
 *
 * - ams_slot_N_lane_state  -> Present (full strength) / Ghosted (kGhostOpa,
 *   "assigned, not present") / Empty (spool hidden, dashed placeholder)
 * - ams_slot_N_color       -> filament color
 * - ams_slot_N_fill        -> fill level (display_fill_pct encoding, -1 = no
 *   data, current render untouched)
 * - ams_slot_N_has_error / _error_severity -> a glow around the spool in the
 *   severity color, pulsing while animations are on; an Empty lane, with no
 *   spool to glow around, shows a dot instead
 *
 * XML usage:
 * @code{.xml}
 * <ams_lane_spool slot_index="0"/>
 * <ams_lane_spool slot_index="1" spool_size="48"/>
 * @endcode
 *
 * slot_index is normally parsed by xml_apply; a container that embeds the
 * widget before knowing its index (ams_slot_view) sets it afterwards via
 * helix::ui::ams_lane_spool_set_index().
 */

/**
 * @brief Register the ams_lane_spool widget with LVGL's XML system
 *
 * Must be called AFTER AmsState::init_subjects() and BEFORE any XML using
 * <ams_lane_spool> is registered or created.
 */
void ui_ams_lane_spool_register(void);

#ifdef __cplusplus
}
#endif

#ifdef __cplusplus

#include "ams_lane_state.h"
#include "spool_spin.h"

#include <string>
#include <vector>

namespace helix::ui {

/// Slack the widget's root adds around the spool graphic so the lane badge,
/// aligned to its corner, is not clipped. A caller laying out a fixed-width
/// cell around the widget subtracts this to know what is left beside it.
inline constexpr int32_t kAmsLaneSpoolBadgeMarginPx = 8;

/**
 * @brief Edge of a lane's spool graphic in px at the current breakpoint
 *
 * The ams_slot_spool_size token, or four space_lg when a theme leaves it out.
 * Every spool drawn on a filament path asks this, so the bypass spool and the
 * lanes beside it stay one size.
 */
[[nodiscard]] int32_t ams_slot_spool_size();

/// True when /ams/spool_style asks for the pseudo-3D spools (the default),
/// false for flat concentric rings. Every AMS surface that draws differently
/// per style asks this, so the setting is read in one place.
bool ams_spool_style_3d();

/**
 * @brief Point an ams_lane_spool widget at a slot
 *
 * Rebinds all per-slot observers when the index changes. No-op on a
 * non-ams_lane_spool object.
 */
void ams_lane_spool_set_index(lv_obj_t* spool, int slot_index);

/**
 * @brief Last fill level the widget applied (0.0-1.0), 1.0 when unbound
 *
 * Mirrors what is actually rendered: the subject value (or an imperative
 * ams_lane_spool_set_fill_level()), not a backend re-read.
 */
float ams_lane_spool_get_fill_level(lv_obj_t* spool);

/**
 * @brief Imperatively set the fill level (0.0-1.0)
 *
 * For XML consumers that pass a creation-time fill_level (the test panel).
 * A later per-slot fill subject value overrides it.
 */
void ams_lane_spool_set_fill_level(lv_obj_t* spool, float fill_level);

/// Current-lane mark: a glow around the spool's silhouette (both styles).
/// Pulse animates the glow's opacity during a load/unload.
enum class SpoolHighlight { None, Steady, Pulse };

/**
 * @brief Set the lane's glow. Survives a size or style rebuild; hidden while
 *        the lane is Empty. A lane in error glows in its severity colour
 *        whatever its highlight. The glow overhangs the widget, which passes the
 *        overhang up as ext draw size (pass_child_overhang).
 */
void ams_lane_spool_set_highlight(lv_obj_t* spool, SpoolHighlight highlight);

/// Turn the lane's spool as @p spin says. Survives a size or style rebuild.
void ams_lane_spool_set_spin(lv_obj_t* spool, const SpoolSpin& spin);

/// Hand the lane's spin to @p sink, with @p user, instead of turning its own spool: for a view
/// that draws the lane itself. The sink hears the current spin at once and every one after;
/// nullptr turns the lane's own spool again.
void ams_lane_spool_set_spin_sink(lv_obj_t* spool, void (*sink)(void*, const SpoolSpin&),
                                  void* user);

/**
 * @brief Resize the spool graphic (px; <= 0 is refused)
 *
 * Rebuilds the visual layers at the new size and repaints them with the
 * cached presentation, so the widget keeps rendering from its subjects. Also
 * rebuilds when /ams/spool_style has flipped since the last build. No-op when
 * size and style already match.
 */
void ams_lane_spool_set_size(lv_obj_t* spool, int32_t spool_size);

/// Whether the lane's spool glows (current lane or error), and in what color.
bool ams_lane_spool_glow(lv_obj_t* spool, lv_color_t& color);

/// Whether the lane shows as empty.
bool ams_lane_spool_empty(lv_obj_t* spool);

/// Whether the lane shows a ghost: no filament confirmed, but an identity or weight kept.
bool ams_lane_spool_ghosted(lv_obj_t* spool);

/// Whether the lane shows its error as a dot (an empty lane in error), and how severe.
bool ams_lane_spool_error_dot(lv_obj_t* spool, helix::SlotError::Severity& severity);

/// Call @p listener with @p user whenever what the lane shows changes; nullptr stops it.
void ams_lane_spool_set_listener(lv_obj_t* spool, void (*listener)(void*), void* user);

/// Calls @p spool's listener for a change the lane shows outside the spool: its label's text.
void ams_lane_spool_notify(lv_obj_t* spool);

/**
 * @brief The spool family's material-label rule
 *
 * One implementation of what a lane's material label reads, shared by the
 * ams_slot label and the mini-status strip's spool cells so the two surfaces
 * cannot reach different conclusions about one lane:
 *
 *   Empty    -> lv_tr("Empty") (UI copy, not a material name)
 *   Ghosted / Present with no material -> "--"
 *   otherwise -> the material name (not translated)
 *
 * Callers own their own truncation, ellipsizing and ghost opacity; a slot label
 * reads "?" for the unset case (lane_material_kind()).
 */
const char* lane_material_text(helix::ui::LaneState state, const char* material);

/// What a lane's material label stands for: an empty bay, a spool with no material set, or a
/// named material. lane_material_text() maps it to the short form.
enum class LaneMaterialKind : uint8_t { Empty, Unset, Named };
LaneMaterialKind lane_material_kind(helix::ui::LaneState state, const char* material);

/// What the spool family's labels say about one lane: its classification, its
/// material and what is left on it.
struct LaneSummary {
    helix::ui::LaneState state = helix::ui::LaneState::Empty;
    std::string material;        ///< "" when none is set
    int remaining_pct = -1;      ///< rounded percent left; -1 = unknown
    float remaining_g = -1;      ///< grams left; < 0 = unknown
    bool active = false;         ///< the lane that is loaded and feeding
    int mapped_tool = -1;        ///< the tool this lane feeds; -1 = none
    std::vector<int> lane_tools; ///< every tool the lane carries when several, else empty
    bool tool_override = false;
};

/// @p slot of the current backend as its spool label shows it. The state and the
/// active flag come from the per-slot subjects the spool drawing renders from, so
/// the label and the drawing cannot disagree about one lane; a lane with no
/// subject reads Empty and inactive.
LaneSummary lane_summary(int slot);

/// A lane's remaining label: the grams when they are known and @p grams_fit, else
/// the percent; nothing for an empty lane, whose material label already says so.
std::string lane_remaining_text(const LaneSummary& lane, bool grams_fit);

} // namespace helix::ui

#endif
