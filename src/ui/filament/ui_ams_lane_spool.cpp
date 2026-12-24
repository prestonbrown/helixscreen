// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_lane_spool.h"

#include "ui_fonts.h"
#include "ui_icon_codepoints.h"
#include "ui_spool_canvas.h"
#include "ui_swatch.h"
#include "ui_utils.h"

#include "ams_backend.h"
#include "ams_lane_state.h"
#include "ams_state.h"
#include "config.h"
#include "core/observer_factory.h"
#include "core/observer_guard.h"
#include "core/static_subject_registry.h"
#include "display_settings_manager.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_parser.h"
#include "helix-xml/src/xml/lv_xml_widget.h"
#include "helix-xml/src/xml/parsers/lv_xml_obj_parser.h"
#include "lvgl/lvgl.h"
#include "spool_remaining_format.h"
#include "theme_manager.h"
#include "ui/ams_drawing_utils.h"
#include "widget_data_registry.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>

using namespace helix;

// Spool visual construction (file-local)
//
// The layered spool graphic the widget renders: a spool canvas seen from the
// side or face-on per /ams/spool_style, plus the glow behind it, the "+" over an
// empty lane's bare reel and the error dot. Lives here rather than ams_draw because the
// ams_lane_spool widget is its only consumer; kGhostOpa and the error/lane
// badges it composes with stay shared in ams_drawing_utils.

/// Widget handles produced by create_spool_visual()
struct SpoolVisual {
    lv_obj_t* container = nullptr;
    bool use_3d = true;
    int32_t spool_size = 0;
    lv_obj_t* glow = nullptr;              ///< current-lane / error glow, behind the spool (hidden)
    lv_obj_t* canvas = nullptr;            ///< spool canvas: side view (3D) or face-on (flat)
    lv_obj_t* empty_placeholder = nullptr; ///< the "+" over an empty lane's bare reel (hidden)
    lv_obj_t* error_indicator = nullptr;   ///< empty lane's error dot, top-right (hidden)
};

bool helix::ui::ams_spool_style_3d() {
    helix::Config* cfg = helix::Config::get_instance();
    return cfg->get<std::string>("/ams/spool_style", "3d") == "3d";
}

/**
 * @brief Build a spool visual into @p container, honoring /ams/spool_style.
 * @param container Parent to populate (its size is set to
 *        spool_size + kAmsLaneSpoolBadgeMarginPx, square).
 * @param spool_size Spool graphic size in px; <= 0 uses the "ams_slot_spool_size" token.
 */
static SpoolVisual create_spool_visual(lv_obj_t* container, int32_t spool_size) {
    SpoolVisual sv;
    if (!container)
        return sv;
    sv.container = container;
    sv.use_3d = helix::ui::ams_spool_style_3d();

    if (spool_size <= 0)
        spool_size = helix::ui::ams_slot_spool_size();
    sv.spool_size = spool_size;

    int32_t container_size =
        spool_size + helix::ui_px(helix::ui::kAmsLaneSpoolBadgeMarginPx); // badge slack
    lv_obj_set_size(container, container_size, container_size);

    // Created first so it draws behind every spool layer.
    sv.glow = helix::ui::spool_glow_create(container);
    if (sv.glow) {
        lv_obj_set_size(sv.glow, spool_size, spool_size);
        lv_obj_align(sv.glow, LV_ALIGN_CENTER, 0, 0);
        lv_obj_set_hidden(sv.glow, true);
        lv_obj_set_name(sv.glow, "spool_glow");
    }

    lv_obj_t* canvas = ui_spool_canvas_create(container, spool_size);
    if (canvas) {
        lv_obj_align(canvas, LV_ALIGN_CENTER, 0, 0);
        // Prevent flex layout from resizing the canvas
        lv_obj_set_style_min_width(canvas, spool_size, LV_PART_MAIN);
        lv_obj_set_style_min_height(canvas, spool_size, LV_PART_MAIN);
        lv_obj_set_style_max_width(canvas, spool_size, LV_PART_MAIN);
        lv_obj_set_style_max_height(canvas, spool_size, LV_PART_MAIN);
        if (!sv.use_3d)
            helix::ui::spool_canvas_set_view(canvas, helix::ui::SpoolView::Front);
        ui_spool_canvas_set_color(canvas, lv_color_hex(helix::kAmsDefaultSlotColor));
        ui_spool_canvas_set_fill_level(canvas, 1.0f);
        lv_obj_set_event_bubble(canvas, true);
        sv.canvas = canvas;
        lv_obj_set_name(canvas, "spool_graphic");
    }

    // The "+" over an empty lane's bare reel (initially hidden)
    {
        lv_obj_t* ph = lv_obj_create(container);
        lv_obj_set_size(ph, spool_size - 4, spool_size - 4);
        lv_obj_align(ph, LV_ALIGN_CENTER, 0, 0);
        lv_obj_set_style_bg_opa(ph, LV_OPA_TRANSP, LV_PART_MAIN);
        lv_obj_set_style_border_width(ph, 0, LV_PART_MAIN);
        // A clickable child would outrank its slot's hit band in an overlapping row.
        lv_obj_set_scrollable(ph, false);
        lv_obj_set_clickable(ph, false);
        lv_obj_set_event_bubble(ph, true);
        lv_obj_set_hidden(ph, true);

        // Plus icon centered in circle to communicate "empty, add filament"
        const char* plus_glyph = helix::ui::icon::lookup_codepoint("plus");
        if (plus_glyph) {
            lv_obj_t* plus = lv_label_create(ph);
            lv_label_set_text(plus, plus_glyph);
            lv_obj_set_style_text_font(
                plus, helix::theme_scaled_face("mdi_icons_24", &mdi_icons_24), LV_PART_MAIN);
            lv_obj_set_style_text_color(plus, theme_manager_get_color("text_muted"), LV_PART_MAIN);
            lv_obj_set_style_text_opa(plus, LV_OPA_60, LV_PART_MAIN);
            lv_obj_align(plus, LV_ALIGN_CENTER, 0, 0);
            lv_obj_set_event_bubble(plus, true);
        }
        // Named so lv_obj_find_by_name() reaches it - it is the one element that
        // exists in both the flat and 3D branches, which makes it the stable
        // handle for "is this lane rendering as unassigned-empty?" from tests
        // and from `helix-screen ctl`.
        lv_obj_set_name(ph, "empty_placeholder");
        sv.empty_placeholder = ph;
    }

    // Create error indicator dot (top-right of container, initially hidden)
    {
        lv_obj_t* err = lv_obj_create(container);
        lv_obj_set_size(err, 14, 14);
        lv_obj_set_style_radius(err, LV_RADIUS_CIRCLE, LV_PART_MAIN);
        lv_obj_set_style_bg_color(err, theme_manager_get_color("danger"), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(err, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_border_width(err, 0, LV_PART_MAIN);
        lv_obj_set_align(err, LV_ALIGN_TOP_RIGHT);
        lv_obj_set_style_translate_x(err, -2, LV_PART_MAIN);
        lv_obj_set_style_translate_y(err, 2, LV_PART_MAIN);
        lv_obj_set_scrollable(err, false);
        lv_obj_set_clickable(err, false);
        lv_obj_set_event_bubble(err, true);
        lv_obj_set_hidden(err, true);
        lv_obj_set_name(err, "error_indicator");
        sv.error_indicator = err;
    }

    return sv;
}

/// Update the spool's filament: its color, multi-color split, finish and
/// translucency, as every swatch paints them.
static void spool_visual_set_color(const SpoolVisual& sv, uint32_t rgb,
                                   const std::string& multi_color_hexes,
                                   helix::ui::SwatchFinish finish, bool translucent) {
    if (sv.canvas)
        helix::ui::spool_canvas_set_filament(sv.canvas, rgb, multi_color_hexes, finish,
                                             translucent);
}

/// Update spool fill level 0.0-1.0
static void spool_visual_set_fill(const SpoolVisual& sv, float fill) {
    if (sv.canvas)
        ui_spool_canvas_set_fill_level(sv.canvas, LV_CLAMP(0.0f, fill, 1.0f));
}

// Per-widget user data (managed via static registry for safe shutdown)

/**
 * @brief User data stored on each ams_lane_spool widget.
 *
 * The spool layers themselves are built by create_spool_visual() below
 * into the widget root; this struct holds the returned handles, the last
 * applied inputs, and the observer set. Registry-managed like ui_ams_slot.cpp
 * and ui_ams_lane_bar.cpp: lv_obj user_data can carry other payload on
 * generated collections, and the registry survives lv_deinit().
 */
struct LaneSpoolData {
    int slot_index = -1;
    float fill_level = 1.0f; ///< Last applied fill (0.0-1.0), from slot_fill.
    bool has_error = false;  ///< From slot_has_error - error glow or dot.
    SlotError::Severity severity = SlotError::Severity::INFO; ///< Error glow/dot color.

    /// Last-applied presentation, so a size rebuild can repaint fresh layers.
    helix::ui::LaneState lane_state = helix::ui::LaneState::Empty;
    uint32_t color_int = 0x808080;
    helix::ui::SpoolHighlight highlight = helix::ui::SpoolHighlight::None;
    helix::ui::SpoolSpin spin;

    SpoolVisual sv; ///< Layer handles (3D canvas or flat rings + placeholder + dot).

    /// Death signal for a secondary backend's dynamic subjects; empty for
    /// backend 0, whose observers carry AmsState's subjects lifetime instead.
    SubjectLifetime lifetime;

    // RAII observer handles - automatically removed when this struct is destroyed.
    ObserverGuard lane_state_observer;
    ObserverGuard color_observer;
    ObserverGuard paint_observer; ///< the slot's multi-colour list and finish
    ObserverGuard fill_observer;
    ObserverGuard has_error_observer;
    ObserverGuard severity_observer;
    ObserverGuard theme_observer; ///< a lit glow re-reads the accent

    /// Told when what the lane shows changes, for a view that draws the lane itself.
    void (*listener)(void*) = nullptr;
    void* listener_user = nullptr;
    /// Told the spin instead of the spool, for a view that draws the lane itself.
    void (*spin_sink)(void*, const helix::ui::SpoolSpin&) = nullptr;
    void* spin_sink_user = nullptr;
};

static helix::WidgetDataRegistry<LaneSpoolData> s_lane_spool_registry;

static LaneSpoolData* get_lane_spool_data(lv_obj_t* obj) {
    return s_lane_spool_registry.get(obj);
}

static void register_lane_spool_data(lv_obj_t* obj, LaneSpoolData* data) {
    s_lane_spool_registry.set(obj, data);
}

/**
 * @brief Unregister and cleanup spool data (normal widget deletion path).
 */
static void unregister_lane_spool_data(lv_obj_t* obj) {
    if (LaneSpoolData* registered = s_lane_spool_registry.get(obj)) {
        std::unique_ptr<LaneSpoolData> data(registered);
        if (data) {
            // Expire a secondary backend's token before its observers (#705
            // ordering, as in ui_ams_slot.cpp).
            data->lifetime.reset();
            data->lane_state_observer.reset();
            data->color_observer.reset();
            data->paint_observer.reset();
            data->fill_observer.reset();
            data->has_error_observer.reset();
            data->severity_observer.reset();
            data->theme_observer.reset();
        }
        s_lane_spool_registry.take(obj);
    }
}

/**
 * @brief Teardown cleanup: drop all spool data while widgets are still alive.
 *
 * Runs at every printer switch and before lv_deinit(); same rule as
 * cleanup_all_slot_data() in ui_ams_slot.cpp. The theme subject outlives a
 * switch, so an observer left on it would stay attached for the rest of the process.
 */
static void cleanup_all_lane_spool_data() {
    s_lane_spool_registry.for_each([](lv_obj_t* /*obj*/, LaneSpoolData* data) {
        if (!data)
            return;
        data->lifetime.reset();
        data->lane_state_observer.reset();
        data->color_observer.reset();
        data->paint_observer.reset();
        data->fill_observer.reset();
        data->has_error_observer.reset();
        data->severity_observer.reset();
        data->theme_observer.reset();
        delete data;
    });
    s_lane_spool_registry.clear();
    spdlog::debug("[AmsLaneSpool] Pre-deinit cleanup: all lane spool data released");
}

// Rendering

static void glow_opa_anim_cb(void* obj, int32_t value) {
    lv_obj_set_style_opa(static_cast<lv_obj_t*>(obj), static_cast<lv_opa_t>(value), LV_PART_MAIN);
}

/// The spool glow: bound to the spool's silhouette (cached, shared), shown
/// while the lane holds a spool and is either in error or highlighted. An error
/// wins: it glows in the severity colour and pulses while animations are on;
/// otherwise the current lane glows in the accent. Pulse animates only the
/// layer's opacity, so no frame repaints or re-blurs anything; a running pulse
/// is left alone, so repeated applies never restart it.
static void notify_listener(const LaneSpoolData* d) {
    if (d && d->listener)
        d->listener(d->listener_user);
}

/// Whether the lane glows, and in what: an error's severity, else the accent of a lane
/// highlighted as current. An empty lane never glows; its error shows as a dot.
static bool glow_state(const LaneSpoolData* d, lv_color_t& color, bool& pulse) {
    using helix::ui::SpoolHighlight;
    const bool has_spool = d->lane_state != helix::ui::LaneState::Empty;
    const bool error = has_spool && d->has_error;
    const bool on = error || (has_spool && d->highlight != SpoolHighlight::None);
    pulse = error ? DisplaySettingsManager::instance().get_animations_enabled()
                  : on && d->highlight == SpoolHighlight::Pulse;
    color = error ? ams_draw::severity_color(d->severity) : helix::ui::tube_accent();
    return on;
}

static void apply_highlight(LaneSpoolData* d) {
    lv_obj_t* glow = d->sv.glow;
    if (!glow)
        return;
    lv_color_t color;
    bool pulse = false;
    const bool on = glow_state(d, color, pulse);
    const bool pulsing = lv_anim_get(glow, glow_opa_anim_cb) != nullptr;
    if (pulsing && !pulse) {
        lv_anim_delete(glow, glow_opa_anim_cb);
        lv_obj_set_style_opa(glow, LV_OPA_COVER, LV_PART_MAIN);
    }
    notify_listener(d);
    helix::ui::spool_glow_show(glow, d->sv.canvas, d->sv.spool_size, on, color);
    if (on && pulse && !pulsing) {
        constexpr int32_t kPulseDimOpa = LV_OPA_40;
        constexpr uint32_t kPulseDurationMs = 600;
        lv_anim_t anim;
        lv_anim_init(&anim);
        lv_anim_set_var(&anim, glow);
        lv_anim_set_values(&anim, kPulseDimOpa, LV_OPA_COVER);
        lv_anim_set_duration(&anim, kPulseDurationMs);
        lv_anim_set_reverse_duration(&anim, kPulseDurationMs);
        lv_anim_set_repeat_count(&anim, LV_ANIM_REPEAT_INFINITE);
        lv_anim_set_path_cb(&anim, lv_anim_path_ease_in_out);
        lv_anim_set_exec_cb(&anim, glow_opa_anim_cb);
        lv_anim_start(&anim);
    }
}

/// An error shows as the spool's glow; only an empty lane, with no silhouette
/// to glow around, shows the dot. Keys on the has_error/error_severity subjects
/// AmsState derives from `status == BLOCKED || slot.error`, so it is reactive
/// with no panel refresh.
static void apply_error_decoration(LaneSpoolData* d) {
    if (!d)
        return;
    const bool dot = d->has_error && d->lane_state == helix::ui::LaneState::Empty;
    const bool animate = DisplaySettingsManager::instance().get_animations_enabled();
    ams_draw::update_error_badge(d->sv.error_indicator, dot, d->severity, animate);
    apply_highlight(d);
}

/**
 * @brief THE lane presentation rule, in spool form.
 *
 * One switch over LaneState, no opacity arithmetic at the call sites:
 * - Empty: the spool graphic is hidden and the dashed placeholder shows, so
 *   the lane stays countable without claiming anything is loaded.
 * - Ghosted: the graphic renders at kGhostOpa - the dimming is the disclaimer
 *   that says "assigned, not present" (#1071/#1065).
 * - Present: full strength.
 *
 * The placeholder, the glow and the error dot sit OUTSIDE the dimming on
 * purpose: an empty lane has nothing to dim, and an error must stay readable
 * even when the lane carrying it is otherwise ghosted.
 */
/// The fill the graphic shows: an empty lane's reel is bare, whatever fill is remembered.
static void show_fill(const LaneSpoolData* d) {
    spool_visual_set_fill(d->sv,
                          d->lane_state == helix::ui::LaneState::Empty ? 0.0f : d->fill_level);
}

static void apply_lane_state(LaneSpoolData* d, helix::ui::LaneState state) {
    if (!d)
        return;
    d->lane_state = state;

    // An empty lane shows the bare reel, faint, with a "+" over it; its fill comes back with
    // the filament.
    const bool empty = state == helix::ui::LaneState::Empty;
    const lv_opa_t spool_opa = empty                                    ? ams_draw::kEmptyReelOpa
                               : state == helix::ui::LaneState::Ghosted ? ams_draw::kGhostOpa
                                                                        : LV_OPA_COVER;

    auto set_visible = [](lv_obj_t* o, bool visible) {
        if (!o)
            return;
        if (visible)
            lv_obj_set_hidden(o, false);
        else
            lv_obj_set_hidden(o, true);
    };
    auto set_opa = [](lv_obj_t* o, lv_opa_t opa) {
        if (!o)
            return;
        lv_obj_set_style_opa(o, opa, LV_PART_MAIN);
    };

    set_opa(d->sv.canvas, spool_opa);
    show_fill(d);
    set_visible(d->sv.empty_placeholder, empty);
    apply_error_decoration(d);
}

static void apply_color(LaneSpoolData* d, int color_int) {
    if (!d)
        return;
    d->color_int = static_cast<uint32_t>(color_int);
    // The color subject carries the primary color; the split, finish and
    // translucency ride on the slot it names.
    std::string multi;
    helix::ui::SwatchFinish finish = helix::ui::SwatchFinish::Plain;
    bool translucent = false;
    if (AmsBackend* backend = AmsState::instance().get_backend()) {
        const SlotInfo slot = backend->get_slot_info(d->slot_index);
        multi = slot.multi_color_hexes;
        finish = helix::ui::swatch_finish_of(slot);
        translucent = slot.translucent;
    }
    spool_visual_set_color(d->sv, d->color_int, multi, finish, translucent);
    notify_listener(d);
}

/**
 * @brief Apply a fill percent in the display_fill_pct encoding.
 *
 * pct < 0 means "no data": leave the current render (and fill_level) untouched
 * so a startup skeleton does not blank a lane that already rendered a value.
 *
 * Otherwise the fill renders RAW (0 paints an empty spool) by deliberation,
 * unlike the bar family's ams_draw::floor_fill_pct(): the bar floor exists so
 * a present-but-spent lane keeps a visible sliver, and the spool graphic
 * already gives the lane that visibility on its own - an empty spool is still a
 * drawn spool, not a vanished bar. Painting filament that does not exist
 * would add nothing the graphic lacks. The remaining-percent LABEL beside a
 * strip spool is where exactness is communicated instead.
 */
static void apply_fill_pct(LaneSpoolData* d, int pct) {
    if (!d || pct < 0)
        return;
    pct = std::clamp(pct, 0, 100);
    d->fill_level = static_cast<float>(pct) / 100.0f;
    show_fill(d);
    notify_listener(d);
}

// Widget Event Handler (for cleanup)

static void ams_lane_spool_event_cb(lv_event_t* e) {
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_DELETE) {
        lv_obj_t* obj = lv_event_get_target_obj(e);
        if (obj) {
            unregister_lane_spool_data(obj);
        }
    }
}

// Observers

/**
 * @brief Setup observers for the widget's current slot.
 *
 * Resolves AmsState's per-slot subjects (lane_state, color, fill, has_error,
 * error_severity) for data->slot_index and observes each with observe<int>.
 */
static void setup_lane_spool_observers(LaneSpoolData* data) {
    if (data->slot_index < 0) {
        spdlog::warn("[AmsLaneSpool] Invalid slot index {}, skipping observers", data->slot_index);
        return;
    }
    if (data->slot_index >= AmsState::kMaxSlots) {
        // AmsState warns once for the whole overflow; this slot stays unbound.
        spdlog::debug("[AmsLaneSpool] Slot {} is past the subject ceiling, left unbound",
                      data->slot_index);
        return;
    }

    using helix::ui::observe;
    AmsState& state = AmsState::instance();

    // Each accessor below sets the same token (AmsState's subjects lifetime),
    // so one member carries it.
    const int slot = data->slot_index;
    data->lifetime.reset();
    lv_subject_t* lane_state_subject = state.get_slot_lane_state_subject(slot, data->lifetime);
    lv_subject_t* color_subject = state.get_slot_color_subject(slot, data->lifetime);
    lv_subject_t* paint_subject = state.get_slot_paint_subject(slot, data->lifetime);
    lv_subject_t* fill_subject = state.get_slot_fill_subject(slot, data->lifetime);
    lv_subject_t* has_error_subject = state.get_slot_has_error_subject(slot, data->lifetime);
    lv_subject_t* severity_subject = state.get_slot_error_severity_subject(slot, data->lifetime);
    const SubjectLifetime lifetime = data->lifetime;

    // Capture the root object (not the data pointer) to avoid use-after-free
    // when a deferred callback runs after widget deletion - the registry
    // lookup is the validity check (same pattern as ui_ams_slot.cpp, #83).
    lv_obj_t* obj = data->sv.container;

    if (lane_state_subject) {
        data->lane_state_observer = observe<int>(
            lane_state_subject, obj,
            [](lv_obj_t* o, int state_int) {
                auto* d = get_lane_spool_data(o);
                if (d)
                    apply_lane_state(d, static_cast<helix::ui::LaneState>(state_int));
            },
            lifetime);
    }
    if (color_subject) {
        data->color_observer = observe<int>(
            color_subject, obj,
            [](lv_obj_t* o, int color_int) {
                auto* d = get_lane_spool_data(o);
                if (d)
                    apply_color(d, color_int);
            },
            lifetime);
    }
    if (paint_subject) {
        // The split and finish can change under an unchanged colour.
        data->paint_observer = observe<int>(
            paint_subject, obj,
            [](lv_obj_t* o, int /*paint_key*/) {
                auto* d = get_lane_spool_data(o);
                if (d)
                    apply_color(d, static_cast<int>(d->color_int));
            },
            lifetime);
    }
    if (fill_subject) {
        data->fill_observer = observe<int>(
            fill_subject, obj,
            [](lv_obj_t* o, int pct) {
                auto* d = get_lane_spool_data(o);
                if (d)
                    apply_fill_pct(d, pct);
            },
            lifetime);
    }
    if (severity_subject) {
        // Color before visibility, so a has_error flip never paints one frame
        // with the default color.
        data->severity_observer = observe<int>(
            severity_subject, obj,
            [](lv_obj_t* o, int sev) {
                auto* d = get_lane_spool_data(o);
                if (!d)
                    return;
                d->severity = static_cast<SlotError::Severity>(sev);
                apply_error_decoration(d);
            },
            lifetime);
    }
    if (has_error_subject) {
        data->has_error_observer = observe<int>(
            has_error_subject, obj,
            [](lv_obj_t* o, int has_error) {
                auto* d = get_lane_spool_data(o);
                if (!d)
                    return;
                d->has_error = has_error != 0;
                apply_error_decoration(d);
            },
            lifetime);
    }

    // Trigger initial paint from current subject values.
    if (fill_subject) {
        apply_fill_pct(data, lv_subject_get_int(fill_subject));
    }
    if (lane_state_subject) {
        apply_lane_state(data,
                         static_cast<helix::ui::LaneState>(lv_subject_get_int(lane_state_subject)));
    }
    if (color_subject) {
        apply_color(data, lv_subject_get_int(color_subject));
    }
    if (severity_subject) {
        data->severity = static_cast<SlotError::Severity>(lv_subject_get_int(severity_subject));
    }
    if (has_error_subject) {
        data->has_error = lv_subject_get_int(has_error_subject) != 0;
        apply_error_decoration(data);
    }

    spdlog::trace("[AmsLaneSpool] Created observers for slot {}", data->slot_index);
}

// XML Handlers

static void* ams_lane_spool_xml_create(lv_xml_parser_state_t* state, const char** attrs) {
    void* parent = lv_xml_state_get_parent(state);

    // Spool graphic size: the ams_slot_spool_size responsive token, or an
    // explicit spool_size attr for consumers with a measured cell (the
    // mini-status strip). create_spool_visual() sizes the widget root to
    // spool_size + SPOOL_VISUAL_BADGE_MARGIN_PX so the lane badge is not
    // clipped.
    int32_t spool_size = 0;
    for (int i = 0; attrs && attrs[i]; i += 2) {
        if (strcmp(attrs[i], "spool_size") == 0) {
            spool_size = atoi(attrs[i + 1]);
        }
    }

    lv_obj_t* root = ams_draw::create_transparent_container(static_cast<lv_obj_t*>(parent));
    if (!root) {
        spdlog::error("[AmsLaneSpool] failed to create root container");
        return nullptr;
    }
    // The current-lane glow spills past the spool canvas and this root.
    helix::ui::pass_child_overhang(root);

    auto data_ptr = std::make_unique<LaneSpoolData>();
    data_ptr->slot_index = -1; // Set by xml_apply when slot_index attr is parsed.
    data_ptr->sv = create_spool_visual(root, spool_size);
    if (!data_ptr->sv.empty_placeholder) {
        spdlog::error("[AmsLaneSpool] create_spool_visual failed to populate the root");
    }

    LaneSpoolData* data = data_ptr.get();
    register_lane_spool_data(root, data_ptr.release());
    lv_obj_add_event_cb(root, ams_lane_spool_event_cb, LV_EVENT_DELETE, nullptr);

    if (lv_subject_t* theme = theme_manager_get_changed_subject()) {
        data->theme_observer = helix::ui::observe<int>(
            theme, root,
            [](lv_obj_t* o, int /*generation*/) {
                auto* d = get_lane_spool_data(o);
                if (d && d->sv.glow && !lv_obj_is_hidden(d->sv.glow))
                    apply_highlight(d);
            },
            subject_never_freed());
    }

    spdlog::debug("[AmsLaneSpool] Created widget from XML");
    return root;
}

static void ams_lane_spool_xml_apply(lv_xml_parser_state_t* state, const char** attrs) {
    void* item = lv_xml_state_get_item(state);
    lv_obj_t* obj = static_cast<lv_obj_t*>(item);
    if (!obj) {
        spdlog::error("[AmsLaneSpool] NULL object in xml_apply");
        return;
    }

    lv_xml_obj_apply(state, attrs);

    auto* data = get_lane_spool_data(obj);
    if (!data) {
        spdlog::error("[AmsLaneSpool] No user data in xml_apply");
        return;
    }

    for (int i = 0; attrs[i]; i += 2) {
        const char* name = attrs[i];
        const char* value = attrs[i + 1];

        if (strcmp(name, "slot_index") == 0) {
            int new_index = atoi(value);
            if (new_index != data->slot_index) {
                data->lane_state_observer.reset();
                data->color_observer.reset();
                data->paint_observer.reset();
                data->fill_observer.reset();
                data->has_error_observer.reset();
                data->severity_observer.reset();

                data->slot_index = new_index;

                setup_lane_spool_observers(data);

                spdlog::debug("[AmsLaneSpool] Set slot_index={}", data->slot_index);
            }
        }
    }
}

// Public API

namespace helix::ui {

int32_t ams_slot_spool_size() {
    const int32_t token = theme_manager_get_spacing("ams_slot_spool_size");
    return token > 0 ? token : theme_manager_get_spacing("space_lg") * 4;
}

void ams_lane_spool_set_index(lv_obj_t* spool, int slot_index) {
    auto* data = get_lane_spool_data(spool);
    if (!data || slot_index == data->slot_index) {
        return;
    }
    data->lifetime.reset();
    data->lane_state_observer.reset();
    data->color_observer.reset();
    data->paint_observer.reset();
    data->fill_observer.reset();
    data->has_error_observer.reset();
    data->severity_observer.reset();

    data->slot_index = slot_index;
    setup_lane_spool_observers(data);
}

bool ams_lane_spool_glow(lv_obj_t* spool, lv_color_t& color) {
    const LaneSpoolData* data = get_lane_spool_data(spool);
    bool pulse = false;
    return data && glow_state(data, color, pulse);
}

bool ams_lane_spool_empty(lv_obj_t* spool) {
    const LaneSpoolData* data = get_lane_spool_data(spool);
    return data && data->lane_state == helix::ui::LaneState::Empty;
}

bool ams_lane_spool_ghosted(lv_obj_t* spool) {
    const LaneSpoolData* data = get_lane_spool_data(spool);
    return data && data->lane_state == helix::ui::LaneState::Ghosted;
}

bool ams_lane_spool_error_dot(lv_obj_t* spool, helix::SlotError::Severity& severity) {
    const LaneSpoolData* data = get_lane_spool_data(spool);
    if (!data || !data->has_error || data->lane_state != helix::ui::LaneState::Empty)
        return false;
    severity = data->severity;
    return true;
}

void ams_lane_spool_notify(lv_obj_t* spool) {
    if (const LaneSpoolData* data = get_lane_spool_data(spool))
        notify_listener(data);
}

void ams_lane_spool_set_listener(lv_obj_t* spool, void (*listener)(void*), void* user) {
    if (LaneSpoolData* data = get_lane_spool_data(spool)) {
        data->listener = listener;
        data->listener_user = user;
    }
}

/// Turns the lane's own spool, or tells its sink while a view draws the lane itself.
static void show_spin(LaneSpoolData* data) {
    if (data->spin_sink) {
        spool_canvas_set_spin(data->sv.canvas, SpoolSpin{});
        data->spin_sink(data->spin_sink_user, data->spin);
        return;
    }
    spool_canvas_set_spin(data->sv.canvas, data->spin);
}

void ams_lane_spool_set_size(lv_obj_t* spool, int32_t spool_size) {
    auto* data = get_lane_spool_data(spool);
    if (!data || spool_size <= 0)
        return;
    const bool style_3d = helix::ui::ams_spool_style_3d();
    if (spool_size == data->sv.spool_size && style_3d == data->sv.use_3d)
        return; // already rendered at this size and style

    // Resizing means rebuilding: the layer sizes and the 3D canvas buffer are
    // baked at creation. Deletion stays deferred (this can run inside a queued
    // callback); sv is overwritten before the stale handles could be reused.
    helix::ui::safe_clean_children(spool);
    data->sv = create_spool_visual(spool, spool_size);

    // Repaint the fresh layers with the cached presentation.
    show_fill(data);
    apply_lane_state(data, data->lane_state); // also the glow and error dot
    apply_color(data, static_cast<int>(data->color_int));
    show_spin(data);
}

void ams_lane_spool_set_spin(lv_obj_t* spool, const SpoolSpin& spin) {
    auto* data = get_lane_spool_data(spool);
    if (!data)
        return;
    data->spin = spin;
    show_spin(data);
}

void ams_lane_spool_set_spin_sink(lv_obj_t* spool, void (*sink)(void*, const SpoolSpin&),
                                  void* user) {
    auto* data = get_lane_spool_data(spool);
    if (!data)
        return;
    data->spin_sink = sink;
    data->spin_sink_user = user;
    show_spin(data);
}

void ams_lane_spool_set_highlight(lv_obj_t* spool, SpoolHighlight highlight) {
    auto* data = get_lane_spool_data(spool);
    if (!data || highlight == data->highlight)
        return;
    data->highlight = highlight;
    apply_highlight(data);
}

LaneMaterialKind lane_material_kind(helix::ui::LaneState state, const char* material) {
    if (state == helix::ui::LaneState::Empty)
        return LaneMaterialKind::Empty;
    if (!material || material[0] == '\0')
        return LaneMaterialKind::Unset;
    return LaneMaterialKind::Named;
}

const char* lane_material_text(helix::ui::LaneState state, const char* material) {
    switch (lane_material_kind(state, material)) {
    case LaneMaterialKind::Empty:
        return lv_tr("Empty"); // UI copy, not a material name
    case LaneMaterialKind::Unset:
        return "--";
    case LaneMaterialKind::Named:
        break;
    }
    return material;
}

LaneSummary lane_summary(int slot) {
    LaneSummary lane;
    auto& ams = helix::AmsState::instance();
    helix::AmsBackend* backend = ams.get_backend();
    if (!backend || slot < 0) {
        return lane;
    }
    const helix::SlotInfo info = backend->get_slot_info(slot);
    if (lv_subject_t* s = ams.get_slot_lane_state_subject(slot)) {
        lane.state = static_cast<helix::ui::LaneState>(lv_subject_get_int(s));
    }
    if (lv_subject_t* s = ams.get_slot_active_loaded_subject(slot)) {
        lane.active = lv_subject_get_int(s) != 0;
    }
    lane.material = info.material;
    const float pct = info.get_remaining_percent();
    lane.remaining_pct = pct >= 0.0f ? static_cast<int>(pct + 0.5f) : -1;
    lane.remaining_g = info.remaining_weight_g;
    lane.mapped_tool = info.mapped_tool;
    lane.lane_tools = info.lane_tools;
    lane.tool_override = info.tool_mapping_override;
    return lane;
}

std::string lane_remaining_text(const LaneSummary& lane, bool grams_fit) {
    if (lane.state == helix::ui::LaneState::Empty) {
        return {};
    }
    if (grams_fit && lane.remaining_g >= 0.0f) {
        return helix::format_spool_grams(lane.remaining_g);
    }
    return lane.remaining_pct >= 0 ? std::to_string(lane.remaining_pct) + "%" : std::string();
}

float ams_lane_spool_get_fill_level(lv_obj_t* spool) {
    auto* data = get_lane_spool_data(spool);
    return data ? data->fill_level : 1.0f;
}

void ams_lane_spool_set_fill_level(lv_obj_t* spool, float fill_level) {
    auto* data = get_lane_spool_data(spool);
    if (!data)
        return;
    data->fill_level = std::clamp(fill_level, 0.0f, 1.0f);
    show_fill(data);
}

} // namespace helix::ui

void ui_ams_lane_spool_register(void) {
    lv_xml_register_widget("ams_lane_spool", ams_lane_spool_xml_create, ams_lane_spool_xml_apply);

    // Self-register cleanup - ensures spool data is released before lv_deinit()
    // so that reset() can safely remove observers from live
    // widgets (mirrors ui_ams_slot_register()).
    StaticSubjectRegistry::instance().register_deinit(
        "AmsLaneSpoolWidgets", cleanup_all_lane_spool_data,
        StaticSubjectRegistry::Lifetime::ProcessRunOnSwitch);

    spdlog::info("[AmsLaneSpool] Registered ams_lane_spool widget with XML system");
}
