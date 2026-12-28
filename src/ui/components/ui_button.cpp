// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_button.h"

#include "ui_fonts.h"
#include "ui_icon_codepoints.h"
#include "ui_obj_flags.h"
#include "ui_text.h"
#include "ui_variant.h"
#include "ui_widget_ref.h"

#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_expr.h"
#include "helix-xml/src/xml/lv_xml_parser.h"
#include "helix-xml/src/xml/lv_xml_utils.h"
#include "helix-xml/src/xml/lv_xml_widget.h"
#include "helix-xml/src/xml/parsers/lv_xml_obj_parser.h"
#include "lvgl/lvgl.h"
#include "lvgl/src/core/lv_obj_private.h"       // obj->styles: LVGL has no style iterator
#include "lvgl/src/core/lv_obj_style_private.h" // _lv_obj_style_t fields
#include "panel_widget_size.h"
#include "sound_manager.h"
#include "theme_manager.h"
#include "ui/ui_widget_helpers.h"

#include <spdlog/spdlog.h>

#include <cstring>
#include <iterator>
#include <optional>
#include <unordered_set>
#include <vector>

using namespace helix;

namespace {

// User data stored on button to track icon/label positions
// NOTE: Magic number required because Modal::wire_button overwrites user_data
// with a Modal* pointer. Without this check, button_delete_cb would try to
// delete a Modal* as if it were UiButtonData*, causing a crash on shutdown.
struct UiButtonData {
    static constexpr uint32_t kMagic = 0x42544E31; // "BTN1"
    uint32_t magic{kMagic};

    lv_obj_t* icon;     // Icon widget (or nullptr if none)
    lv_obj_t* label;    // Label widget (always present)
    bool icon_on_right; // true if icon is after text

    // Declared icon placement, recorded at create time. The icon itself may not
    // exist yet: a button with bind_icon but no static icon= attribute has its
    // icon created later, during the apply pass, and that pass has no access to
    // the XML attributes. Without these, a late-created icon always ends up in a
    // row and icon_position="top"/"bottom" is silently ignored.
    bool icon_vertical{false};  // icon_position top/bottom, or layout="column"
    bool icon_on_bottom{false}; // icon comes after the label in a vertical stack

    // op-state (bind_op_state): 0=idle, 1=busy (spinner), 2=done (check glyph).
    // op_spinner is an lv_arc lazily created in the icon slot the first time the
    // button goes busy; it is shown/hidden as state changes so the button width
    // never reflows. op_idle_glyph caches the original icon codepoint so the idle
    // glyph can be restored after busy/done.
    lv_obj_t* op_spinner{nullptr};
    // Latest bind_op_state value (valid once op_state_bound), re-rendered when the
    // icon's hidden request changes.
    int op_state{0};
    bool op_state_bound{false};
    // icon_hidden_subject / ui_button_set_icon_hidden asked for a text-only button.
    // The op-state glyph, check and spinner all live in the icon slot, so none of
    // them may show while this is set.
    bool icon_hidden_requested{false};
    // icon_fit="auto": the icon shows beside the label only while the button is
    // wide enough for both, and the button is label-only otherwise.
    // icon_fit="icon" is the opposite call: the icon wins and the label shows
    // beside it only while the button is wide enough for both.
    bool icon_fit_auto{false};
    bool icon_fit_icon{false};
    bool icon_no_fit{false};
    bool label_no_fit{false};
    // label_hidden_* / ui_button_set_label_hidden asked for an icon-only button.
    bool label_hidden_requested{false};
    bool in_fit_pass{false};

    // The height the button declares in XML, which the row layout returns to
    // when a stacked button unstacks. A button sized by its container
    // (height="100%") keeps that instead of the fixed button_height.
    int32_t row_height{0};
    bool row_height_set{false};
    // style_min_width="content", replaced by a measured width while the button
    // is stacked (see apply_stacked_min_width).
    bool min_width_content{false};
    char op_idle_glyph[8]{}; // MDI glyph is 4-byte UTF-8 + NUL; 8 is generous

    // long_mode was given: the label is bounded so it can ellipsize or wrap.
    bool label_bounded{false};
};

void fit_column_min_width(lv_obj_t* btn, UiButtonData* data);
void part_resized_cb(lv_event_t* e);

/// Bound the label of a long_mode button. Always full width; beside an icon it
/// is a flex grow item that takes what the icon leaves, the width the row
/// decides. Beside an icon in any long mode, or under one in dots mode, it is
/// capped at one line of its font, so a label too long for that ellipsizes (or
/// clips) inside the button instead of pushing past its edge: a label's dots
/// mode only cuts text that overruns its height. Under an icon in any other
/// mode it takes its text's own height.
void apply_label_bound(UiButtonData* data, bool beside_icon) {
    lv_obj_set_flex_grow(data->label, beside_icon ? 1 : 0);
    lv_obj_set_width(data->label, lv_pct(100));
    const bool one_line =
        beside_icon || lv_label_get_long_mode(data->label) == LV_LABEL_LONG_MODE_DOTS;
    lv_label_set_max_lines(data->label, one_line ? 1 : 0);
}

/// Hide one part of @p btn while @p subject_name equals @p ref: the observer
/// behind label_hidden_subject and icon_hidden_subject.
void bind_part_hidden(lv_xml_parser_state_t* state, lv_obj_t* btn, const char* subject_name,
                      const char* ref, const char* part, lv_observer_cb_t cb) {
    if (!subject_name || subject_name[0] == '\0') {
        return;
    }
    lv_subject_t* subject = lv_xml_get_subject(&state->scope, subject_name);
    if (!subject || !ref) {
        spdlog::warn("[ui_button] {}_hidden_subject '{}' {}", part, subject_name,
                     subject ? "has no _if_eq value" : "not found");
        return;
    }
    const intptr_t ref_val = static_cast<intptr_t>(atoi(ref));
    lv_subject_add_observer_obj(subject, cb, btn, reinterpret_cast<void*>(ref_val));
    spdlog::trace("[ui_button] {} hidden while {} == {}", part, subject_name,
                  static_cast<int>(ref_val));
}

// The widgets that are currently one of OUR live ui_buttons. A button's user_data is
// only known to be a real UiButtonData while it is listed here, whatever the magic
// field would read. Function-local static (not namespace scope) to avoid
// static-init-order issues; main-thread only (create and delete run on the UI thread),
// so no locking is needed.
std::unordered_set<const lv_obj_t*>& live_ui_buttons() {
    static std::unordered_set<const lv_obj_t*> s;
    return s;
}

// A button showing its icon and no label carries this state, so XML styles
// with selector="user_4" can give the icon-only shape (header_action's circle)
// while the same button with its label showing keeps its pill.
constexpr lv_state_t kIconOnlyState = LV_STATE_USER_4;

void sync_icon_only_state(lv_obj_t* btn, const UiButtonData* data) {
    // A busy op-state spinner stands in the icon's slot.
    const bool icon_shown = (data->icon && !lv_obj_is_hidden(data->icon)) ||
                            (data->op_spinner && !lv_obj_is_hidden(data->op_spinner));
    const bool label_shown = data->label && !lv_obj_is_hidden(data->label);
    lv_obj_set_state(btn, kIconOnlyState, icon_shown && !label_shown);
}

/**
 * @brief Resolve an icon font by XML const name (e.g. icon_font_sm/md/lg)
 *
 * Falls back to mdi_icons_24 if the constant is missing or the font isn't
 * compiled in. Not cached — callers pass one of a small set of names and
 * LVGL's const lookup is already cheap.
 */
static const lv_font_t* resolve_icon_font(const char* xml_const) {
    const lv_font_t* font = nullptr;
    const char* font_name = lv_xml_get_const_silent(nullptr, xml_const);
    if (font_name) {
        font = lv_xml_get_font(nullptr, font_name);
        if (!font) {
            spdlog::error("[ui_button] Font '{}' (from '{}') is not compiled — using fallback",
                          font_name, xml_const);
        }
    } else {
        spdlog::error("[ui_button] Font constant '{}' not found — using fallback", xml_const);
    }
    return font ? font : &mdi_icons_24;
}

static const lv_font_t* s_icon_font = nullptr;
static bool s_icon_font_resolved = false;

/**
 * @brief Get the default button icon font (icon_font_sm).
 *
 * Cached because the same value is used for every standard button. Dropped by
 * ui_button_invalidate_icon_font_cache() when the breakpoint re-points the
 * constant.
 */
static const lv_font_t* get_button_icon_font() {
    if (s_icon_font_resolved) {
        return s_icon_font;
    }
    s_icon_font = resolve_icon_font("icon_font_sm");
    s_icon_font_resolved = true;
    spdlog::debug("[ui_button] Default button icon font — line_height={}px",
                  lv_font_get_line_height(s_icon_font));
    return s_icon_font;
}

// op-state spinner (bind_op_state busy animation)
//
// A self-contained Material-style indeterminate arc spinner rendered inside the
// button's icon slot. Mirrors ui_spinner.cpp but uses its own file-local
// animation callbacks (lv_anim_delete keys on obj+exec_cb, so the callbacks must
// be distinct from the standalone <spinner> widget's). The arc is sized to the
// icon line-height so the button width never reflows between idle and busy.
namespace op_spinner_anim {

constexpr uint32_t kRotationDurationMs = 1568;
constexpr uint32_t kSweepDurationMs = 667;
constexpr int32_t kArcMinSweep = 45;
constexpr int32_t kArcMaxSweep = 270;

int32_t g_last_start = 0;
int32_t g_last_end = 0;

int32_t clamp_sweep(int32_t angle, int32_t reference, bool angle_is_start) {
    int32_t sweep = angle_is_start ? (reference - angle) : (angle - reference);
    if (sweep < 0)
        sweep += 360;
    if (sweep >= kArcMinSweep)
        return angle;

    int32_t clamped = angle_is_start ? (reference - kArcMinSweep) : (reference + kArcMinSweep);
    if (clamped < 0)
        clamped += 360;
    if (clamped >= 360)
        clamped -= 360;
    return clamped;
}

void start_angle(void* obj, int32_t value) {
    value = clamp_sweep(value, g_last_end, /*angle_is_start=*/true);
    g_last_start = value;
    lv_arc_set_start_angle(static_cast<lv_obj_t*>(obj), static_cast<uint32_t>(value));
}

void end_angle(void* obj, int32_t value) {
    value = clamp_sweep(value, g_last_start, /*angle_is_start=*/false);
    g_last_end = value;
    lv_arc_set_end_angle(static_cast<lv_obj_t*>(obj), static_cast<uint32_t>(value));
}

void rotation(void* obj, int32_t value) {
    lv_arc_set_rotation(static_cast<lv_obj_t*>(obj), value);
}

void start(lv_obj_t* arc) {
    lv_anim_t a_end;
    lv_anim_init(&a_end);
    lv_anim_set_var(&a_end, arc);
    lv_anim_set_exec_cb(&a_end, end_angle);
    lv_anim_set_duration(&a_end, kSweepDurationMs * 2);
    lv_anim_set_values(&a_end, kArcMinSweep, kArcMinSweep + 360);
    lv_anim_set_repeat_count(&a_end, LV_ANIM_REPEAT_INFINITE);
    lv_anim_set_path_cb(&a_end, lv_anim_path_custom_bezier3);
    lv_anim_set_bezier3_param(&a_end, LV_BEZIER_VAL_FLOAT(0.0), LV_BEZIER_VAL_FLOAT(0.0),
                              LV_BEZIER_VAL_FLOAT(0.2), LV_BEZIER_VAL_FLOAT(1.0));
    lv_anim_start(&a_end);

    lv_anim_t a_start;
    lv_anim_init(&a_start);
    lv_anim_set_var(&a_start, arc);
    lv_anim_set_exec_cb(&a_start, start_angle);
    lv_anim_set_duration(&a_start, kSweepDurationMs * 2);
    lv_anim_set_values(&a_start, 0, 360);
    lv_anim_set_repeat_count(&a_start, LV_ANIM_REPEAT_INFINITE);
    lv_anim_set_path_cb(&a_start, lv_anim_path_custom_bezier3);
    lv_anim_set_bezier3_param(&a_start, LV_BEZIER_VAL_FLOAT(0.8), LV_BEZIER_VAL_FLOAT(0.0),
                              LV_BEZIER_VAL_FLOAT(1.0), LV_BEZIER_VAL_FLOAT(1.0));
    lv_anim_start(&a_start);

    lv_anim_t a_rot;
    lv_anim_init(&a_rot);
    lv_anim_set_var(&a_rot, arc);
    lv_anim_set_exec_cb(&a_rot, rotation);
    lv_anim_set_duration(&a_rot, kRotationDurationMs);
    lv_anim_set_values(&a_rot, 270, 270 + 360);
    lv_anim_set_repeat_count(&a_rot, LV_ANIM_REPEAT_INFINITE);
    lv_anim_set_path_cb(&a_rot, lv_anim_path_linear);
    lv_anim_start(&a_rot);
}

void stop(lv_obj_t* arc) {
    lv_anim_delete(arc, start_angle);
    lv_anim_delete(arc, end_angle);
    lv_anim_delete(arc, rotation);
}

} // namespace op_spinner_anim

// A style set refreshes and repaints the object even when the value is the one
// it already holds. The contrast pass runs on every style and state change and
// once, deferred, after each button is built, so a repeat set would repaint
// every button in the frame after the panel first draws.
void set_local_opa(lv_obj_t* obj, lv_style_prop_t prop, lv_opa_t opa) {
    lv_style_value_t cur;
    if (lv_obj_get_local_style_prop(obj, prop, &cur, LV_PART_MAIN) == LV_RESULT_OK &&
        cur.num == opa)
        return;
    lv_style_value_t v{};
    v.num = opa;
    lv_obj_set_local_style_prop(obj, prop, v, LV_PART_MAIN);
}

// Drops a local property this file set, so the object's styles decide it again.
void clear_local_prop(lv_obj_t* obj, lv_style_prop_t prop) {
    lv_style_value_t cur;
    if (lv_obj_get_local_style_prop(obj, prop, &cur, LV_PART_MAIN) == LV_RESULT_OK) {
        lv_obj_remove_local_style_prop(obj, prop, LV_PART_MAIN);
    }
}

/// The theme's shared variant styles: the accent variants first (those a theme's
/// button_style draws), then their solid twins, then the rest.
constexpr StyleRole kAccentVariantRoles[] = {StyleRole::ButtonPrimary,  StyleRole::ButtonSecondary,
                                             StyleRole::ButtonTertiary, StyleRole::ButtonDanger,
                                             StyleRole::ButtonSuccess,  StyleRole::ButtonWarning};
constexpr StyleRole kOtherVariantRoles[] = {StyleRole::Button,
                                            StyleRole::ButtonGhost,
                                            StyleRole::ButtonTransparent,
                                            StyleRole::ButtonOutline,
                                            StyleRole::ButtonPrimarySolid,
                                            StyleRole::ButtonSecondarySolid,
                                            StyleRole::ButtonTertiarySolid,
                                            StyleRole::ButtonDangerSolid,
                                            StyleRole::ButtonSuccessSolid,
                                            StyleRole::ButtonWarningSolid,
                                            StyleRole::ButtonDisabled,
                                            StyleRole::ButtonPressed};

bool is_role_style(const lv_style_t* style, const StyleRole* roles, size_t count) {
    auto& tm = ThemeManager::instance();
    for (size_t i = 0; i < count; i++) {
        if (style == tm.get_style(roles[i])) {
            return true;
        }
    }
    return false;
}

bool is_variant_style(const lv_style_t* style) {
    return is_role_style(style, kAccentVariantRoles, std::size(kAccentVariantRoles)) ||
           is_role_style(style, kOtherVariantRoles, std::size(kOtherVariantRoles));
}

/// The button's styles in precedence order (local first) that apply to its main
/// part in the default state.
template <typename Fn> void for_each_default_style(const lv_obj_t* btn, Fn&& fn) {
    for (uint32_t i = 0; i < btn->style_cnt; i++) {
        const _lv_obj_style_t& entry = btn->styles[i];
        if (entry.is_theme || entry.is_trans || entry.is_disabled || !entry.style) {
            continue;
        }
        if (lv_obj_style_get_selector_part(entry.selector) != LV_PART_MAIN ||
            lv_obj_style_get_selector_state(entry.selector) != LV_STATE_DEFAULT) {
            continue;
        }
        if (fn(entry.style)) {
            return;
        }
    }
}

/**
 * The text colour a button's author put on it: a local style_text_color, or an XML
 * style bound onto it (bind_style) that carries one, in its default state. The shared
 * variant styles do not count, so a variant's own colour still yields to the contrast
 * pick. Styles are searched in precedence order, local first.
 */
std::optional<lv_color_t> authored_text_color(const lv_obj_t* btn) {
    std::optional<lv_color_t> found;
    for_each_default_style(btn, [&](const lv_style_t* style) {
        lv_style_value_t value;
        if (!is_variant_style(style) &&
            lv_style_get_prop(style, LV_STYLE_TEXT_COLOR, &value) == LV_STYLE_RES_FOUND) {
            found = value.color;
        }
        return found.has_value();
    });
    return found;
}

} // namespace

// The accent variant style is checked against the button's own fill, so a fill an
// author bound on top of it (bind_style) falls back to the contrast pick.
// NAMESPACE_OK: joins this header's global ui_button_* free-function API
std::optional<lv_color_t> ui_button_themed_text_color(lv_obj_t* btn) {
    std::optional<lv_color_t> found;
    for_each_default_style(btn, [&](const lv_style_t* style) {
        if (!is_role_style(style, kAccentVariantRoles, std::size(kAccentVariantRoles))) {
            return false;
        }
        lv_style_value_t text;
        lv_style_value_t fill;
        if (lv_style_get_prop(style, LV_STYLE_TEXT_COLOR, &text) == LV_STYLE_RES_FOUND &&
            lv_style_get_prop(style, LV_STYLE_BG_COLOR, &fill) == LV_STYLE_RES_FOUND &&
            lv_color_eq(fill.color, lv_obj_get_style_bg_color(btn, LV_PART_MAIN))) {
            found = text.color;
        }
        return true;
    });
    return found;
}

namespace {

/**
 * @brief Update button text color for contrast against the button background
 *
 * Handles both internal label/icon (from text= attr) and XML child labels
 * (from layout="column" buttons with text_body/text_small children).
 * Solid variants are accent fills, so the text starts from the palette text
 * colour and shifts toward its own pole just enough to stay readable
 * (theme_manager_get_contrast_adjusted_text()).
 *
 * @param btn The button widget
 */
void update_button_text_contrast(lv_obj_t* btn) {
    // Check magic to ensure user_data hasn't been overwritten (e.g., by Modal::wire_button)
    UiButtonData* data = static_cast<UiButtonData*>(lv_obj_get_user_data(btn));
    if (!data || data->magic != UiButtonData::kMagic) {
        // Normal for buttons whose user_data was repurposed (e.g., Modal::wire_button)
        return;
    }

    bool is_disabled = lv_obj_has_state(btn, LV_STATE_DISABLED);
    // Only the disabled look is local: an enabled button takes its opacity from
    // its styles, so a bound style (bind_style) can dim it. A local COVER here
    // would outrank every style.
    if (is_disabled) {
        set_local_opa(btn, LV_STYLE_OPA, LV_OPA_50);
    } else {
        clear_local_prop(btn, LV_STYLE_OPA);
    }
    lv_opa_t bg_opa = lv_obj_get_style_bg_opa(btn, LV_PART_MAIN);
    bool is_ghost = bg_opa < LV_OPA_50;

    lv_color_t text_color;
    if (const auto authored = authored_text_color(btn)) {
        text_color = *authored;
    } else if (const auto themed = ui_button_themed_text_color(btn)) {
        // A disabled accent button drops its accent, so it never reads as live.
        text_color = is_disabled ? theme_manager_get_color("text_muted") : *themed;
    } else if (is_ghost) {
        text_color = theme_manager_get_color("text");
    } else {
        lv_color_t bg = lv_obj_get_style_bg_color(btn, LV_PART_MAIN);

        // Disabled buttons render at 50% opacity, so blend with screen bg
        // to get the effective color for contrast calculation
        if (is_disabled) {
            lv_color_t screen_bg = theme_manager_get_color("screen_bg");
            bg = lv_color_mix(bg, screen_bg, LV_OPA_50);
        }

        text_color = theme_manager_get_contrast_adjusted_text(theme_manager_get_color("text"), bg);
    }

    spdlog::trace("[ui_button] contrast: ghost={} disabled={} text=0x{:06X}", is_ghost, is_disabled,
                  lv_color_to_u32(text_color) & 0xFFFFFF);

    // Text opacity: slightly higher than button opacity (50%) for disabled state
    // to maintain readability while indicating disabled
    lv_opa_t text_opa = is_disabled ? LV_OPA_70 : LV_OPA_COVER;

    auto set_contrast = [&](lv_obj_t* obj) {
        if (!obj)
            return;
        helix::ui::set_local_text_color(obj, text_color);
        set_local_opa(obj, LV_STYLE_TEXT_OPA, text_opa);
    };

    // Button's own label and icon always get contrast colors -
    // they're internal widgets that must match the button background
    set_contrast(data->label);
    set_contrast(data->icon);

    // Walk XML child labels for "shell" buttons (no text= attr) built from XML
    // children, descending through layout wrappers. Icon-font children keep an
    // accent variant of their own (e.g. nav bar icons with variant="primary");
    // only those on the default text variant follow the button's contrast.
    // A nested button manages its own contrast.
    if (!data->label && !data->icon) {
        auto walk = [&](auto& self, lv_obj_t* parent) -> void {
            uint32_t count = lv_obj_get_child_count(parent);
            for (uint32_t i = 0; i < count; i++) {
                lv_obj_t* child = lv_obj_get_child(parent, i);
                if (!child || lv_obj_check_type(child, &lv_button_class))
                    continue;
                if (!lv_obj_check_type(child, &lv_label_class)) {
                    self(self, child);
                    continue;
                }
                const lv_font_t* font = lv_obj_get_style_text_font(child, LV_PART_MAIN);
                if (helix::ui::is_icon_font(font) && !helix::ui::has_text_variant(child))
                    continue;
                set_contrast(child);
            }
        };
        walk(walk, btn);
    }
}

/// The square the icon slot occupies: the op-state spinner is sized to the icon
/// font's line height, which can exceed the glyph's own width.
int32_t icon_slot_size(const lv_obj_t* icon) {
    const lv_font_t* font = lv_obj_get_style_text_font(icon, LV_PART_MAIN);
    const int32_t line = font ? static_cast<int32_t>(lv_font_get_line_height(font)) : 16;
    return LV_MAX(line, lv_obj_get_self_width(const_cast<lv_obj_t*>(icon)));
}

void update_icon_fit(lv_obj_t* btn, UiButtonData* data);

std::vector<helix::ui::WeakWidget>& pending_contrast() {
    static std::vector<helix::ui::WeakWidget> pending;
    return pending;
}

// Apply the queued contrast updates to the buttons still alive.
void drain_pending_contrast() {
    std::vector<helix::ui::WeakWidget> batch;
    batch.swap(pending_contrast());
    for (lv_obj_t* btn : batch) {
        if (!btn)
            continue;
        UiButtonData* d = static_cast<UiButtonData*>(lv_obj_get_user_data(btn));
        if (!d || d->magic != UiButtonData::kMagic)
            continue;
        update_button_text_contrast(btn);
        // A style bound after create (bind_style, bind_style_if) can bring a
        // content minimum to a column button.
        fit_column_min_width(btn, d);
        // Padding, gap and border changes move the room the icon has.
        update_icon_fit(btn, d);
    }
}

void contrast_render_start_cb(lv_event_t* /*e*/) {
    drain_pending_contrast();
}

// Queue a contrast recompute for after the current style cascade (see
// button_style_changed_cb). It lands at the display's next LV_EVENT_RENDER_START,
// so a new panel's first frame already draws its buttons' final text colours
// instead of repainting every button in the frame after. The queued drain covers
// a display that renders nothing, and is a no-op once the render-start one ran.
void defer_button_contrast_update(lv_obj_t* btn) {
    UiButtonData* data = static_cast<UiButtonData*>(lv_obj_get_user_data(btn));
    if (!data || data->magic != UiButtonData::kMagic)
        return;
    pending_contrast().emplace_back(btn);

    if (lv_display_t* disp = lv_obj_get_display(btn)) {
        bool hooked = false;
        for (uint32_t i = 0; i < lv_display_get_event_count(disp) && !hooked; i++)
            hooked =
                lv_event_dsc_get_cb(lv_display_get_event_dsc(disp, i)) == contrast_render_start_cb;
        if (!hooked)
            lv_display_add_event_cb(disp, contrast_render_start_cb, LV_EVENT_RENDER_START, nullptr);
    }
    helix::ui::queue_update("ui_button::contrast_update", [] { drain_pending_contrast(); });
}

/**
 * @brief Event callback for LV_EVENT_STYLE_CHANGED and LV_EVENT_STATE_CHANGED
 *
 * Called when button style changes (e.g., theme update) or state changes
 * (e.g., disabled via bind_state_if_eq). Recalculates and applies text contrast.
 *
 * @param e Event object
 */
void button_style_changed_cb(lv_event_t* e) {
    lv_obj_t* btn = lv_event_get_target_obj(e);
    // Defer contrast update to avoid setting styles mid-cascade.
    // refresh_children_style sends STYLE_CHANGED recursively; modifying child
    // styles in that handler triggers trans_delete on partially-initialized
    // transitions, crashing in lv_obj_set_local_style_prop (#729).
    defer_button_contrast_update(btn);
}

/**
 * @brief Event callback for LV_EVENT_CLICKED — plays button tap sound
 *
 * Hooked at the component level so ALL <ui_button> instances get audio
 * feedback automatically. SoundManager::play() handles the sounds_enabled
 * and ui_sounds_enabled checks internally, so no gating needed here.
 *
 * @param e Event object (unused)
 */
void button_clicked_sound_cb(lv_event_t* e) {
    auto* btn = static_cast<lv_obj_t*>(lv_event_get_target(e));
    if (helix::ui::obj_has_flags(btn, LV_OBJ_FLAG_USER_4))
        return; // click_sound="false": the button's action makes its own sound
    SoundManager::instance().play("button_tap");
}

/// Is the button laid out as a column (icon over label)?
bool is_column(lv_obj_t* btn) {
    return lv_obj_get_style_layout(btn, LV_PART_MAIN) == LV_LAYOUT_FLEX &&
           (lv_obj_get_style_flex_flow(btn, LV_PART_MAIN) & LV_FLEX_COLUMN) != 0;
}

/// The wider of the icon and label plus the button's padding and border: the
/// minimum a column button holds in place of style_min_width="content".
void apply_stacked_min_width(lv_obj_t* btn, UiButtonData* data) {
    int32_t inner = 0;
    if (data->icon && !lv_obj_is_hidden(data->icon)) {
        inner = lv_obj_get_width(data->icon);
    }
    if (data->label && !lv_obj_is_hidden(data->label)) {
        inner = LV_MAX(inner, lv_obj_get_width(data->label));
    }
    const int32_t min_w = inner + lv_obj_get_style_space_left(btn, LV_PART_MAIN) +
                          lv_obj_get_style_space_right(btn, LV_PART_MAIN);
    if (lv_obj_get_style_min_width(btn, LV_PART_MAIN) != min_w) {
        // DECLARATIVE_OK: measured from the button's own parts, which XML cannot name
        lv_obj_set_style_min_width(btn, min_w, LV_PART_MAIN);
    }
}

/// A column button cannot take style_min_width="content" as written: LVGL
/// measures a column's content width from where its centered items sit, which
/// moves as the button resizes, so the minimum feeds back into the width and
/// the layout can loop forever. Whichever way the content minimum arrives (the
/// XML attribute, a bind_style, a restack), a column button holds the measured
/// minimum of apply_stacked_min_width() instead, and gets the content minimum
/// back when it returns to a row.
void fit_column_min_width(lv_obj_t* btn, UiButtonData* data) {
    if (!is_column(btn)) {
        return;
    }
    if (lv_obj_get_style_min_width(btn, LV_PART_MAIN) == LV_SIZE_CONTENT) {
        data->min_width_content = true;
    }
    if (data->min_width_content) {
        apply_stacked_min_width(btn, data);
    }
}

/// Does the icon slot (glyph, check or spinner) show at all?
bool icon_slot_visible(const UiButtonData* data) {
    return !data->icon_hidden_requested && !data->icon_no_fit;
}

void apply_op_state(lv_obj_t* btn, UiButtonData* data, int op_state);

/// Re-render the icon slot after its visibility inputs changed.
void refresh_icon_slot(lv_obj_t* btn, UiButtonData* data) {
    if (data->op_state_bound) {
        // The op state decides what the slot shows (glyph, spinner or check).
        apply_op_state(btn, data, data->op_state);
    } else {
        lv_obj_set_hidden(data->icon, !icon_slot_visible(data));
    }
    if (data->min_width_content) {
        fit_column_min_width(btn, data);
    }
    sync_icon_only_state(btn, data);
}

/// icon_fit="auto": show the icon beside the label only when the button's width
/// holds both, so a narrow or short button never stacks them or clips the label.
/// The button keeps the label's width as its minimum, so the decision does not
/// depend on whether the icon is showing.
void update_icon_fit(lv_obj_t* btn, UiButtonData* data) {
    if (!(data->icon_fit_auto || data->icon_fit_icon) || !data->icon || !data->label ||
        data->in_fit_pass) {
        return;
    }
    data->in_fit_pass = true;
    const int32_t chrome = lv_obj_get_style_space_left(btn, LV_PART_MAIN) +
                           lv_obj_get_style_space_right(btn, LV_PART_MAIN);
    const int32_t icon_w = icon_slot_size(data->icon);
    if (data->icon_fit_icon) {
        // The icon slot always holds its width; the label shows beside it only
        // when the button is wide enough for both.
        const int32_t label_w = lv_obj_get_self_width(data->label);
        const int32_t gap = lv_obj_get_style_pad_column(btn, LV_PART_MAIN);
        const int32_t min_w = icon_w + chrome;
        if (lv_obj_get_style_min_width(btn, LV_PART_MAIN) != min_w) {
            // DECLARATIVE_OK: measured from the button's own parts, which XML cannot name
            lv_obj_set_style_min_width(btn, min_w, LV_PART_MAIN);
        }
        const bool no_fit = !data->label_hidden_requested &&
                            lv_obj_get_width(btn) < icon_w + gap + label_w + chrome;
        if (no_fit != data->label_no_fit) {
            data->label_no_fit = no_fit;
            lv_obj_set_hidden(data->label, data->label_hidden_requested || no_fit);
            sync_icon_only_state(btn, data);
        }
        data->in_fit_pass = false;
        return;
    }
    // A collapsed label leaves an icon-only button: nothing to fit against, so
    // the icon holds its slot and the button's minimum is the icon's.
    const bool label_shown = !lv_obj_is_hidden(data->label);
    const int32_t label_w = label_shown ? lv_obj_get_self_width(data->label) : 0;
    const int32_t gap = lv_obj_get_style_pad_column(btn, LV_PART_MAIN);
    const int32_t min_w = (label_shown ? label_w : icon_w) + chrome;
    if (lv_obj_get_style_min_width(btn, LV_PART_MAIN) != min_w) {
        // DECLARATIVE_OK: measured from the button's own parts, which XML cannot name
        lv_obj_set_style_min_width(btn, min_w, LV_PART_MAIN);
    }
    const bool no_fit = label_shown && lv_obj_get_width(btn) < icon_w + gap + label_w + chrome;
    if (no_fit != data->icon_no_fit) {
        data->icon_no_fit = no_fit;
        refresh_icon_slot(btn, data);
    }
    data->in_fit_pass = false;
}

void button_resized_cb(lv_event_t* e) {
    auto* btn = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
    auto* data = static_cast<UiButtonData*>(lv_obj_get_user_data(btn));
    if (data && data->magic == UiButtonData::kMagic) {
        update_icon_fit(btn, data);
    }
}

/// The label or icon of a button changed size. A flex_grow button with a
/// content minimum takes at least that width from its row, but the row only
/// reruns its layout when one of its own children resizes, and a grow item
/// keeps the width the row gave it, so the button asks the row directly. A
/// column button re-measures the minimum it holds first.
void part_resized_cb(lv_event_t* e) {
    auto* part = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
    lv_obj_t* btn = lv_obj_get_parent(part);
    lv_obj_t* row = btn ? lv_obj_get_parent(btn) : nullptr;
    if (!row) {
        return;
    }
    auto* data = static_cast<UiButtonData*>(lv_obj_get_user_data(btn));
    if (data && data->magic == UiButtonData::kMagic) {
        update_icon_fit(btn, data);
    }
    if (data && data->magic == UiButtonData::kMagic && data->min_width_content &&
        (data->label == part || data->icon == part) && is_column(btn)) {
        apply_stacked_min_width(btn, data);
        lv_obj_mark_layout_as_dirty(row);
    } else if (lv_obj_get_style_min_width(btn, LV_PART_MAIN) == LV_SIZE_CONTENT) {
        lv_obj_mark_layout_as_dirty(row);
    }
}

/**
 * @brief Event callback for LV_EVENT_DELETE
 *
 * Called when button is deleted. Frees the UiButtonData user data.
 *
 * @param e Event object
 */
void button_delete_cb(lv_event_t* e) {
    lv_obj_t* btn = lv_event_get_target_obj(e);
    live_ui_buttons().erase(btn);
    UiButtonData* data = static_cast<UiButtonData*>(lv_obj_get_user_data(btn));
    // Only delete if magic matches - user_data may have been overwritten
    // by Modal::wire_button with a Modal* pointer
    if (data && data->magic == UiButtonData::kMagic) {
        delete data;
        lv_obj_set_user_data(btn, nullptr);
    }
}

/**
 * @brief Create icon widget for button
 *
 * Creates a font-based MDI icon label inside the button.
 *
 * @param btn Parent button widget
 * @param icon_name Icon name (e.g., "settings", "heat_wave")
 * @return Created icon widget or nullptr on failure
 */
lv_obj_t* create_button_icon(lv_obj_t* btn, const char* icon_name,
                             const char* size_override = nullptr) {
    if (!icon_name || strlen(icon_name) == 0) {
        return nullptr;
    }

    const char* codepoint = helix::ui::icon::lookup_codepoint(icon_name);
    if (!codepoint) {
        const char* stripped = helix::ui::icon::strip_legacy_prefix(icon_name);
        if (stripped != icon_name) {
            codepoint = helix::ui::icon::lookup_codepoint(stripped);
        }
    }

    if (!codepoint) {
        spdlog::warn("[ui_button] Icon '{}' not found", icon_name);
        return nullptr;
    }

    // Pick the icon font. "sm" / empty => default (cached); "md"/"lg" read the
    // matching responsive const so callers can oversize icon-only buttons
    // (e.g. e-stop at micro) without pulling the rest of the UI with them.
    const lv_font_t* font = get_button_icon_font();
    if (size_override && size_override[0] && strcmp(size_override, "sm") != 0) {
        char const_name[32];
        snprintf(const_name, sizeof(const_name), "icon_font_%s", size_override);
        font = resolve_icon_font(const_name);
    }

    lv_obj_t* icon = lv_label_create(btn);
    lv_label_set_text(icon, codepoint);
    lv_obj_set_style_text_font(icon, font, LV_PART_MAIN);
    // DECLARATIVE_OK: the widget's own icon relays its size (see part_resized_cb)
    lv_obj_add_event_cb(icon, part_resized_cb, LV_EVENT_SIZE_CHANGED, nullptr);

    spdlog::trace("[ui_button] Created icon '{}' -> codepoint", icon_name);
    return icon;
}

/// The shared style role for a variant name; @p solid picks an accent variant's
/// solid twin. An unknown name is primary.
StyleRole button_variant_role(const char* variant, bool solid) {
    struct Row {
        const char* name;
        StyleRole role;
        StyleRole solid_role;
    };
    static constexpr Row kRows[] = {
        {"primary", StyleRole::ButtonPrimary, StyleRole::ButtonPrimarySolid},
        {"secondary", StyleRole::ButtonSecondary, StyleRole::ButtonSecondarySolid},
        {"tertiary", StyleRole::ButtonTertiary, StyleRole::ButtonTertiarySolid},
        {"danger", StyleRole::ButtonDanger, StyleRole::ButtonDangerSolid},
        {"success", StyleRole::ButtonSuccess, StyleRole::ButtonSuccessSolid},
        {"warning", StyleRole::ButtonWarning, StyleRole::ButtonWarningSolid},
        {"ghost", StyleRole::ButtonGhost, StyleRole::ButtonGhost},
        {"transparent", StyleRole::ButtonTransparent, StyleRole::ButtonTransparent},
        {"outline", StyleRole::ButtonOutline, StyleRole::ButtonOutline},
    };
    for (const Row& row : kRows) {
        if (strcmp(variant, row.name) == 0) {
            return solid ? row.solid_role : row.role;
        }
    }
    spdlog::warn("[ui_button] Unknown variant '{}', defaulting to primary", variant);
    return solid ? StyleRole::ButtonPrimarySolid : StyleRole::ButtonPrimary;
}

/**
 * @brief XML create callback for <ui_button> widget
 *
 * Creates a semantic button with:
 * - lv_button as base widget
 * - Shared style based on variant (primary/secondary/danger/ghost/outline)
 * - Optional icon with auto-contrast
 * - Child lv_label with text attribute
 * - LV_EVENT_STYLE_CHANGED handler for auto-contrast updates
 *
 * Attributes:
 * - variant: Button style (primary/secondary/danger/success/tertiary/warning/ghost/outline)
 * - text: Button label text
 * - icon: Optional icon name (e.g., "settings", "heat_wave")
 * - icon_position: "left" (default), "right", "top" or "bottom". Honoured whether
 *   the icon comes from the static icon= attribute or from a bind_icon subject.
 * - label_align: "center" (default) or "start"; where a long_mode label puts its text.
 * - icon_fit: "auto" shows the icon beside the label only while the button is wide
 *   enough for both, and the label alone otherwise (op-state check and spinner
 *   included). Needs a width that does not depend on the icon (width="0" with
 *   flex_grow); the button's minimum is the label's width. While the label is
 *   collapsed by a label_hidden_* binding the icon always shows.
 *   "icon" is the opposite call: the icon always shows, and the label shows beside
 *   it only while the button is wide enough for both. Same width advice; the
 *   button's minimum is the icon slot plus its padding.
 *
 * @param state XML parser state
 * @param attrs XML attributes
 * @return Created button object
 */
namespace {

/**
 * The theme's button padding (LVGL's PAD_SMALL, about 9px a side at 480x272) leaves a
 * 24-26px micro button too little room for its 18px icon, so at the micro breakpoint every
 * ui_button takes micro_button_pad_ver instead. It is a shared style added when the button
 * is created, ahead of its XML styles, so a <style> or style_pad_* on the button still
 * wins; at every other breakpoint it is empty and the theme's padding stands.
 */
lv_style_t* micro_button_pad_style() {
    static lv_style_t style;
    static bool initialized = false;
    if (!initialized) {
        lv_style_init(&style);
        initialized = true;
    }
    const bool micro = helix::widget_size::current_breakpoint() == UiBreakpoint::Micro;
    lv_style_value_t current{};
    const bool has = lv_style_get_prop(&style, LV_STYLE_PAD_TOP, &current) == LV_STYLE_RES_FOUND;
    if (micro) {
        const auto pad = static_cast<int32_t>(theme_manager_get_spacing("micro_button_pad_ver"));
        if (!has || current.num != pad) {
            lv_style_set_pad_ver(&style, pad);
            lv_obj_report_style_change(&style);
        }
    } else if (has) {
        lv_style_remove_prop(&style, LV_STYLE_PAD_TOP);
        lv_style_remove_prop(&style, LV_STYLE_PAD_BOTTOM);
        lv_obj_report_style_change(&style);
    }
    return &style;
}

} // namespace

void* ui_button_create(lv_xml_parser_state_t* state, const char** attrs) {
    lv_obj_t* parent = static_cast<lv_obj_t*>(lv_xml_state_get_parent(state));

    lv_obj_t* btn = lv_button_create(parent);
    lv_obj_set_height(btn, theme_manager_get_spacing("button_height"));
    lv_obj_add_style(btn, micro_button_pad_style(), LV_PART_MAIN);

    // If focusable="false", remove from default input group
    // This prevents keyboard Tab navigation focus (and focus ring)
    // Separate from click_focusable which only affects click-based focus
    const char* focusable = lv_xml_get_value_of(attrs, "focusable");
    if (focusable && strcmp(focusable, "false") == 0) {
        lv_group_t* group = lv_group_get_default();
        if (group) {
            lv_group_remove_obj(btn);
        }
    }

    const char* variant_str = lv_xml_get_value_of(attrs, "variant");
    if (!variant_str) {
        variant_str = "primary";
    }

    // solid="true" keeps an accent variant solid whatever the theme's button_style:
    // a dialog's confirming action.
    const char* solid_str = lv_xml_get_value_of(attrs, "solid");
    const bool solid = solid_str && lv_xml_to_bool(solid_str);
    lv_style_t* style = ui_button_variant_style(variant_str, solid);

    if (style) {
        lv_obj_add_style(btn, style, LV_PART_MAIN);
    }

    // Parse text attribute
    // text="@subject" is handled in apply phase (subject binding) — treat as
    // empty here for label creation but still set has_text=true for layout.
    const char* text = lv_xml_get_value_of(attrs, "text");
    bool text_is_subject = (text && text[0] == '@');
    if (!text) {
        text = "";
    }
    const char* label_text = text_is_subject ? "" : text;

    const char* translation_tag = lv_xml_get_value_of(attrs, "translation_tag");

    const char* icon_name = lv_xml_get_value_of(attrs, "icon");
    // Optional icon size override: "sm" (default), "md", "lg". Maps to
    // icon_font_<size> in globals.xml so icon-only buttons can scale up
    // on small displays without bumping icon_font_sm globally.
    const char* icon_size = lv_xml_get_value_of(attrs, "icon_size");

    const char* icon_pos_str = lv_xml_get_value_of(attrs, "icon_position");
    bool icon_on_right = (icon_pos_str && strcmp(icon_pos_str, "right") == 0);
    bool icon_on_top = (icon_pos_str && strcmp(icon_pos_str, "top") == 0);
    bool icon_on_bottom = (icon_pos_str && strcmp(icon_pos_str, "bottom") == 0);
    bool vertical_layout = icon_on_top || icon_on_bottom;

    // Parse layout attribute for explicit flex direction on button children
    // Supported values: "row", "column"
    // This enables stacking text + XML children properly
    const char* layout_str = lv_xml_get_value_of(attrs, "layout");
    bool explicit_column = (layout_str && strcmp(layout_str, "column") == 0);
    bool explicit_row = (layout_str && strcmp(layout_str, "row") == 0);
    if (explicit_column) {
        vertical_layout = true;
    }

    UiButtonData* data = new UiButtonData{.magic = UiButtonData::kMagic,
                                          .icon = nullptr,
                                          .label = nullptr,
                                          .icon_on_right = icon_on_right,
                                          .icon_vertical = vertical_layout,
                                          .icon_on_bottom = icon_on_bottom};

    bool has_icon = (icon_name && strlen(icon_name) > 0);
    const char* bind_text_create = lv_xml_get_value_of(attrs, "bind_text");
    bool has_text =
        (text && strlen(text) > 0) || (bind_text_create && strlen(bind_text_create) > 0);

    if (has_icon && has_text) {
        if (vertical_layout) {
            lv_obj_set_flex_flow(btn, LV_FLEX_FLOW_COLUMN);
            lv_obj_set_flex_align(btn, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                                  LV_FLEX_ALIGN_CENTER);
            // No pad_row - use pad_top on label to match Motors Off button style
            lv_obj_set_style_pad_row(btn, 0, LV_PART_MAIN);

            if (icon_on_bottom) {
                data->label = lv_label_create(btn);
                lv_label_set_text(data->label, label_text);
                data->icon = create_button_icon(btn, icon_name, icon_size);
            } else {
                data->icon = create_button_icon(btn, icon_name, icon_size);
                data->label = lv_label_create(btn);
                lv_label_set_text(data->label, label_text);
            }
            // Use small font for vertical layout labels (matches text_small)
            if (data->label) {
                lv_obj_set_style_text_font(data->label, theme_manager_get_font("font_small"),
                                           LV_PART_MAIN);
                lv_obj_set_style_pad_top(data->label, theme_manager_get_spacing("space_xxs"),
                                         LV_PART_MAIN);
            }
        } else {
            lv_obj_set_flex_flow(btn, LV_FLEX_FLOW_ROW);
            lv_obj_set_flex_align(btn, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                                  LV_FLEX_ALIGN_CENTER);
            lv_obj_set_style_pad_column(btn, theme_manager_get_spacing("space_xs"), LV_PART_MAIN);

            if (icon_on_right) {
                data->label = lv_label_create(btn);
                lv_label_set_text(data->label, label_text);
                data->icon = create_button_icon(btn, icon_name, icon_size);
            } else {
                data->icon = create_button_icon(btn, icon_name, icon_size);
                data->label = lv_label_create(btn);
                lv_label_set_text(data->label, label_text);
            }
        }
    } else if (has_icon) {
        data->icon = create_button_icon(btn, icon_name, icon_size);
        if (data->icon) {
            lv_obj_center(data->icon);
        }
    } else if (has_text) {
        if (explicit_column) {
            // Text with column layout: set up flex for XML children below
            lv_obj_set_flex_flow(btn, LV_FLEX_FLOW_COLUMN);
            lv_obj_set_flex_align(btn, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                                  LV_FLEX_ALIGN_CENTER);
            data->label = lv_label_create(btn);
            lv_label_set_text(data->label, label_text);
        } else if (explicit_row) {
            // Text with row layout: set up flex for XML children beside
            lv_obj_set_flex_flow(btn, LV_FLEX_FLOW_ROW);
            lv_obj_set_flex_align(btn, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                                  LV_FLEX_ALIGN_CENTER);
            lv_obj_set_style_pad_column(btn, theme_manager_get_spacing("space_xs"), LV_PART_MAIN);
            data->label = lv_label_create(btn);
            lv_label_set_text(data->label, label_text);
        } else {
            data->label = lv_label_create(btn);
            lv_label_set_text(data->label, label_text);
            lv_obj_center(data->label);
        }
    } else if (explicit_column || explicit_row) {
        // No icon, no text, but explicit layout: set up flex for XML children
        if (explicit_column) {
            lv_obj_set_flex_flow(btn, LV_FLEX_FLOW_COLUMN);
            lv_obj_set_flex_align(btn, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                                  LV_FLEX_ALIGN_CENTER);
        } else {
            lv_obj_set_flex_flow(btn, LV_FLEX_FLOW_ROW);
            lv_obj_set_flex_align(btn, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                                  LV_FLEX_ALIGN_CENTER);
            lv_obj_set_style_pad_column(btn, theme_manager_get_spacing("space_xs"), LV_PART_MAIN);
        }
    } else {
        // No icon, no text, no layout: XML children fill the button. Centre them
        // on every axis like the built-in layouts, so a flex_flow row of icon +
        // caption lines up with a text button beside it; LVGL's default track
        // place would pin it to the top. XML style_flex_* attributes still win.
        lv_obj_set_flex_align(btn, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                              LV_FLEX_ALIGN_CENTER);
    }

    if (data->label) {
        // DECLARATIVE_OK: the widget's own label relays its size to the row (see part_resized_cb)
        lv_obj_add_event_cb(data->label, part_resized_cb, LV_EVENT_SIZE_CHANGED, nullptr);
    }

    // Apply translation tag if provided (for i18n hot-reload support)
    if (translation_tag && strlen(translation_tag) > 0 && data->label) {
        lv_label_set_translation_tag(data->label, translation_tag);
    }

    lv_obj_set_user_data(btn, data);
    // Track this address as a live ui_button so deferred work can verify the
    // button hasn't been freed and its address reused (#1111).
    live_ui_buttons().insert(btn);

    lv_obj_add_event_cb(btn, button_style_changed_cb, LV_EVENT_STYLE_CHANGED, nullptr);
    lv_obj_add_event_cb(btn, button_style_changed_cb, LV_EVENT_STATE_CHANGED, nullptr);
    lv_obj_add_event_cb(btn, button_clicked_sound_cb, LV_EVENT_CLICKED, nullptr);
    lv_obj_add_event_cb(btn, button_delete_cb, LV_EVENT_DELETE, nullptr);

    update_button_text_contrast(btn);

    // Defer a second pass for "shell" buttons whose XML children aren't
    // created yet. By the time the async callback fires, children will have
    // their fonts and variant styles applied, so contrast and icon-skip
    // logic works correctly.
    defer_button_contrast_update(btn);

    // Prevent accidental click when scrolling.
    lv_obj_set_press_lock(btn, false);

    const char* pos_name = icon_on_top      ? "top"
                           : icon_on_bottom ? "bottom"
                           : icon_on_right  ? "right"
                                            : "left";
    const char* layout_name = explicit_column ? "column" : (explicit_row ? "row" : "auto");
    spdlog::trace(
        "[ui_button] Created button variant='{}' text='{}' icon='{}' icon_pos='{}' layout='{}'",
        variant_str, text, icon_name ? icon_name : "", pos_name, layout_name);

    return btn;
}

/**
 * @brief Observer callback for bind_icon subject changes
 *
 * Updates the icon label text when the bound string subject changes.
 * The icon label is stored in user_data, and the button is in user_data of observer.
 *
 * @param observer The LVGL observer
 * @param subject The subject that changed (string subject with icon name)
 */
void icon_subject_observer_cb(lv_observer_t* observer, lv_subject_t* subject) {
    lv_obj_t* icon = static_cast<lv_obj_t*>(lv_observer_get_target_obj(observer));
    lv_obj_t* btn = static_cast<lv_obj_t*>(lv_observer_get_user_data(observer));

    if (!icon) {
        return;
    }

    const char* icon_value = lv_subject_get_string(subject);
    if (!icon_value || strlen(icon_value) == 0) {
        spdlog::trace("[ui_button] bind_icon: empty icon value, keeping current");
        return;
    }

    // Check if value is already a UTF-8 codepoint (starts with high byte 0xF0+)
    // MDI icons are in the Unicode Private Use Area, encoded as 4-byte UTF-8
    // starting with 0xF3 (U+F0000..U+FFFFF range)
    const unsigned char first_byte = static_cast<unsigned char>(icon_value[0]);
    if (first_byte >= 0xF0) {
        lv_label_set_text(icon, icon_value);
        spdlog::trace("[ui_button] bind_icon: updated to codepoint");
    } else {
        const char* codepoint = helix::ui::icon::lookup_codepoint(icon_value);
        if (!codepoint) {
            const char* stripped = helix::ui::icon::strip_legacy_prefix(icon_value);
            if (stripped != icon_value) {
                codepoint = helix::ui::icon::lookup_codepoint(stripped);
            }
        }

        if (codepoint) {
            lv_label_set_text(icon, codepoint);
            spdlog::trace("[ui_button] bind_icon: updated to '{}'", icon_value);
        } else {
            spdlog::warn("[ui_button] Icon '{}' not found during bind_icon update", icon_value);
            return;
        }
    }

    if (btn) {
        update_button_text_contrast(btn);
    }
}

/**
 * @brief Cleanup callback for the op-state spinner arc
 *
 * Stops the running animations before the arc is freed so the animation engine
 * never dereferences a deleted object. The arc is a child of the button, so this
 * fires automatically when the button (and thus the arc) is deleted.
 */
void op_spinner_delete_cb(lv_event_t* e) {
    op_spinner_anim::stop(lv_event_get_target_obj(e));
}

/**
 * @brief Lazily create the busy spinner arc inside the button's icon slot
 *
 * Sized to the icon line-height and inserted at the icon's position so it
 * occupies the same footprint — toggling between glyph and spinner never reflows
 * the button. Created once and reused; returns the existing arc on later calls.
 */
lv_obj_t* ensure_op_spinner(lv_obj_t* btn, UiButtonData* data) {
    if (data->op_spinner) {
        return data->op_spinner;
    }
    if (!data->icon) {
        return nullptr;
    }

    // Match the icon glyph footprint so width/height stay constant.
    const lv_font_t* icon_font = lv_obj_get_style_text_font(data->icon, LV_PART_MAIN);
    int32_t sz = icon_font ? static_cast<int32_t>(lv_font_get_line_height(icon_font)) : 16;
    int32_t arc_width = sz >= 24 ? 3 : 2;

    lv_obj_t* arc = lv_arc_create(btn);
    lv_obj_set_size(arc, sz, sz);
    lv_obj_set_clickable(arc, false);
    lv_arc_set_bg_angles(arc, 0, 360);
    lv_arc_set_rotation(arc, 270);
    lv_obj_set_style_opa(arc, LV_OPA_0, LV_PART_KNOB);
    lv_obj_add_style(arc, ThemeManager::instance().get_style(StyleRole::Spinner),
                     LV_PART_INDICATOR);
    lv_obj_set_style_arc_width(arc, arc_width, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(arc, true, LV_PART_INDICATOR);
    lv_obj_set_style_arc_opa(arc, LV_OPA_0, LV_PART_MAIN);
    lv_arc_set_angles(arc, 0, op_spinner_anim::kArcMaxSweep);

    // Occupy the icon's slot in the flex flow.
    int32_t icon_index = lv_obj_get_index(data->icon);
    lv_obj_move_to_index(arc, icon_index);

    lv_obj_set_hidden(arc, true); // shown only while busy
    lv_obj_add_event_cb(arc, op_spinner_delete_cb, LV_EVENT_DELETE, nullptr);

    data->op_spinner = arc;
    return arc;
}

/**
 * @brief Render an op-state value (0=idle, 1=busy, 2=done) on the button
 */
void apply_op_state(lv_obj_t* btn, UiButtonData* data, int op_state) {
    if (!data || data->magic != UiButtonData::kMagic || !data->icon) {
        return;
    }
    data->op_state = op_state;
    data->op_state_bound = true;
    const bool slot_visible = icon_slot_visible(data);

    switch (op_state) {
    case 1: { // busy: hide glyph, show animated spinner
        lv_obj_set_hidden(data->icon, true);
        lv_obj_t* arc = slot_visible ? ensure_op_spinner(btn, data) : data->op_spinner;
        if (arc) {
            op_spinner_anim::stop(arc); // restart cleanly if re-entered
            lv_obj_set_hidden(arc, !slot_visible);
            if (slot_visible) {
                op_spinner_anim::start(arc);
            }
        }
        break;
    }
    case 2: { // done: show check glyph, hide spinner
        if (data->op_spinner) {
            op_spinner_anim::stop(data->op_spinner);
            lv_obj_set_hidden(data->op_spinner, true);
        }
        const char* check_cp = helix::ui::icon::lookup_codepoint("check");
        if (check_cp) {
            lv_label_set_text(data->icon, check_cp);
        }
        lv_obj_set_hidden(data->icon, !slot_visible);
        break;
    }
    case 0:
    default: { // idle: restore original glyph, hide spinner
        if (data->op_spinner) {
            op_spinner_anim::stop(data->op_spinner);
            lv_obj_set_hidden(data->op_spinner, true);
        }
        if (data->op_idle_glyph[0] != '\0') {
            lv_label_set_text(data->icon, data->op_idle_glyph);
        }
        lv_obj_set_hidden(data->icon, !slot_visible);
        break;
    }
    }
    sync_icon_only_state(btn, data);
    update_button_text_contrast(btn);
}

/**
 * @brief Observer callback for bind_op_state int subject changes
 *
 * The int subject value (0/1/2) drives the icon-slot rendering. The button is in
 * the observer's user_data, its UiButtonData in user_data of the button.
 */
void op_state_observer_cb(lv_observer_t* observer, lv_subject_t* subject) {
    lv_obj_t* btn = static_cast<lv_obj_t*>(lv_observer_get_user_data(observer));
    if (!btn) {
        return;
    }
    UiButtonData* data = static_cast<UiButtonData*>(lv_obj_get_user_data(btn));
    apply_op_state(btn, data, lv_subject_get_int(subject));
}

/**
 * @brief XML apply callback for <ui_button> widget
 *
 * Delegates to standard object parser for base properties (align, hidden, etc.)
 * Also sets derived names for icon/label children if the button has a name.
 *
 * @param state XML parser state
 * @param attrs XML attributes
 */
void ui_button_apply(lv_xml_parser_state_t* state, const char** attrs) {
    lv_xml_obj_apply(state, attrs);

    void* item = lv_xml_state_get_item(state);
    lv_obj_t* btn = static_cast<lv_obj_t*>(item);
    if (const char* first_touch = lv_xml_get_value_of(attrs, "first_touch")) {
        lv_obj_set_first_touch(btn, lv_xml_to_bool(first_touch));
    }
    UiButtonData* data = static_cast<UiButtonData*>(lv_obj_get_user_data(btn));
    if (data && data->magic == UiButtonData::kMagic) {
        // icon_position="top" or layout="column" with style_min_width="content"
        fit_column_min_width(btn, data);
    }

    // Text binding convention:
    //   text="literal"       → static text (set during create, no action here)
    //   text="@subject_name" → '@' prefix triggers reactive subject binding
    //   bind_text="subject"  → LVGL-standard attribute, always a subject (no '@' needed)
    // Both paths share the same binding logic below.

    const char* subject_name = nullptr;
    const char* fmt_attr = nullptr;
    const char* text_val = lv_xml_get_value_of(attrs, "text");
    const char* bind_text_val = lv_xml_get_value_of(attrs, "bind_text");

    if (bind_text_val && bind_text_val[0] != '\0') {
        // bind_text is always a subject name (LVGL standard)
        // Strip '@' prefix if present (for consistency with text="@subject" convention)
        subject_name = (bind_text_val[0] == '@') ? bind_text_val + 1 : bind_text_val;
        fmt_attr = lv_xml_get_value_of(attrs, "bind_text-fmt");
    } else if (text_val && text_val[0] == '@') {
        subject_name = text_val + 1;
        fmt_attr = lv_xml_get_value_of(attrs, "text-fmt");
    }

    if (subject_name && subject_name[0] != '\0' && data && data->magic == UiButtonData::kMagic) {
        if (!data->label) {
            data->label = lv_label_create(btn);
            lv_obj_center(data->label);
            // DECLARATIVE_OK: the widget's own label relays its size (see part_resized_cb)
            lv_obj_add_event_cb(data->label, part_resized_cb, LV_EVENT_SIZE_CHANGED, nullptr);
        }

        lv_subject_t* subject = lv_xml_get_subject(&state->scope, subject_name);
        if (subject) {
            if (fmt_attr) {
                fmt_attr = lv_strdup(fmt_attr);
                lv_obj_add_event_cb(data->label, lv_event_free_user_data_cb, LV_EVENT_DELETE,
                                    const_cast<char*>(fmt_attr));
            }
            lv_label_bind_text(data->label, subject, fmt_attr);

            // When subject changes, LVGL only redraws the label area — the
            // button background needs a full repaint. Defer invalidation via
            // queue_invalidate so it runs after the observer chain completes
            // (invalidating mid-observer causes wrong style state).
            lv_subject_add_observer_obj(
                subject,
                [](lv_observer_t* obs, lv_subject_t*) {
                    lv_obj_t* parent_btn = static_cast<lv_obj_t*>(lv_observer_get_target_obj(obs));
                    if (parent_btn) {
                        helix::ui::queue_invalidate(parent_btn);
                    }
                },
                btn, nullptr);

            update_button_text_contrast(btn);
            spdlog::trace("[ui_button] Bound label to subject '{}'", subject_name);
        } else {
            spdlog::warn("[ui_button] Subject '{}' not found for text binding", subject_name);
            lv_label_set_text(data->label, subject_name);
            update_button_text_contrast(btn);
        }
    }

    const char* bind_icon = lv_xml_get_value_of(attrs, "bind_icon");
    if (bind_icon && data && data->magic == UiButtonData::kMagic) {
        lv_subject_t* subject = lv_xml_get_subject(&state->scope, bind_icon);
        if (subject) {
            if (!data->icon) {
                data->icon = lv_label_create(btn);
                lv_obj_set_style_text_font(data->icon, get_button_icon_font(), LV_PART_MAIN);
                // DECLARATIVE_OK: the widget's own icon relays its size (see part_resized_cb)
                lv_obj_add_event_cb(data->icon, part_resized_cb, LV_EVENT_SIZE_CHANGED, nullptr);

                if (data->label) {
                    // Icon + text: set up flex layout matching the position the
                    // button declared at create time. Mirrors the static-icon
                    // layout in ui_button_create().
                    // Clear any centering on the label (it was centered when text-only)
                    lv_obj_set_align(data->label, LV_ALIGN_DEFAULT);
                    // The XML's own main-axis placement, already applied, wins.
                    const lv_flex_align_t main_place =
                        lv_xml_get_value_of(attrs, "style_flex_main_place")
                            ? lv_obj_get_style_flex_main_place(btn, LV_PART_MAIN)
                            : LV_FLEX_ALIGN_CENTER;
                    lv_obj_set_flex_align(btn, main_place, LV_FLEX_ALIGN_CENTER,
                                          LV_FLEX_ALIGN_CENTER);

                    if (data->icon_vertical) {
                        lv_obj_set_flex_flow(btn, LV_FLEX_FLOW_COLUMN);
                        // No pad_row - the label carries pad_top instead
                        lv_obj_set_style_pad_row(btn, 0, LV_PART_MAIN);
                        lv_obj_move_to_index(data->icon, data->icon_on_bottom ? -1 : 0);
                        // Small font for vertical layout labels (matches text_small)
                        lv_obj_set_style_text_font(
                            data->label, theme_manager_get_font("font_small"), LV_PART_MAIN);
                        lv_obj_set_style_pad_top(
                            data->label, theme_manager_get_spacing("space_xxs"), LV_PART_MAIN);
                    } else {
                        lv_obj_set_flex_flow(btn, LV_FLEX_FLOW_ROW);
                        lv_obj_set_style_pad_column(btn, theme_manager_get_spacing("space_xs"),
                                                    LV_PART_MAIN);
                        lv_obj_move_to_index(data->icon, data->icon_on_right ? -1 : 0);
                    }
                    spdlog::trace("[ui_button] bind_icon: created icon with {} flex layout",
                                  data->icon_vertical ? "column" : "row");
                } else {
                    lv_obj_center(data->icon);
                    spdlog::trace("[ui_button] bind_icon: created centered icon-only");
                }
            }

            // Get initial icon value from subject and set icon text
            // Value can be either an icon name ("light") or raw codepoint ("\xF3\xB0\x8C\xB6")
            const char* icon_value = lv_subject_get_string(subject);
            if (icon_value && strlen(icon_value) > 0) {
                const unsigned char first_byte = static_cast<unsigned char>(icon_value[0]);
                if (first_byte >= 0xF0) {
                    lv_label_set_text(data->icon, icon_value);
                } else {
                    const char* codepoint = helix::ui::icon::lookup_codepoint(icon_value);
                    if (!codepoint) {
                        const char* stripped = helix::ui::icon::strip_legacy_prefix(icon_value);
                        if (stripped != icon_value) {
                            codepoint = helix::ui::icon::lookup_codepoint(stripped);
                        }
                    }
                    if (codepoint) {
                        lv_label_set_text(data->icon, codepoint);
                    } else {
                        spdlog::warn("[ui_button] Icon '{}' not found for bind_icon", icon_value);
                    }
                }
            }

            lv_subject_add_observer_obj(subject, icon_subject_observer_cb, data->icon, btn);

            update_button_text_contrast(btn);
            spdlog::trace("[ui_button] Bound icon to subject '{}'", bind_icon);
        } else {
            spdlog::warn("[ui_button] Subject '{}' not found for bind_icon", bind_icon);
        }
    }

    // Handle bind_op_state - drive idle/busy/done rendering from an int subject.
    // 0=idle (original icon glyph), 1=busy (animated spinner in the icon slot),
    // 2=done ("check" glyph). Requires an icon to render into.
    const char* bind_op_state = lv_xml_get_value_of(attrs, "bind_op_state");
    if (bind_op_state && bind_op_state[0] != '\0' && data && data->magic == UiButtonData::kMagic) {
        if (!data->icon) {
            spdlog::warn("[ui_button] bind_op_state '{}' ignored — button has no icon",
                         bind_op_state);
        } else {
            // Cache the current (idle) glyph so it can be restored after busy/done.
            const char* current_glyph = lv_label_get_text(data->icon);
            if (current_glyph) {
                lv_strlcpy(data->op_idle_glyph, current_glyph, sizeof(data->op_idle_glyph));
            }

            lv_subject_t* subject = lv_xml_get_subject(&state->scope, bind_op_state);
            if (subject) {
                // Render the initial state, then react to changes. Observer is
                // object-tied (auto-removed when the button is deleted), matching
                // the bind_icon precedent above.
                apply_op_state(btn, data, lv_subject_get_int(subject));
                lv_subject_add_observer_obj(subject, op_state_observer_cb, btn, btn);
                spdlog::trace("[ui_button] Bound op_state to subject '{}'", bind_op_state);
            } else {
                spdlog::warn("[ui_button] Subject '{}' not found for bind_op_state", bind_op_state);
            }
        }
    }

    const char* long_mode = lv_xml_get_value_of(attrs, "long_mode");
    if (long_mode && data && data->magic == UiButtonData::kMagic && data->label) {
        lv_label_long_mode_t mode = LV_LABEL_LONG_MODE_WRAP; // default
        if (strcmp(long_mode, "dots") == 0)
            mode = LV_LABEL_LONG_MODE_DOTS;
        else if (strcmp(long_mode, "clip") == 0)
            mode = LV_LABEL_LONG_MODE_CLIP;
        else if (strcmp(long_mode, "scroll") == 0)
            mode = LV_LABEL_LONG_MODE_SCROLL;
        else if (strcmp(long_mode, "scroll_circular") == 0)
            mode = LV_LABEL_LONG_MODE_SCROLL_CIRCULAR;
        lv_label_set_long_mode(data->label, mode);
        // Label must have a bounded width for long_mode to take effect
        data->label_bounded = true;
        apply_label_bound(data,
                          data->icon != nullptr &&
                              lv_obj_get_style_flex_flow(btn, LV_PART_MAIN) == LV_FLEX_FLOW_ROW);
        // The expanded label centres its text unless label_align="start" lines it
        // up with the start-aligned rows of a list.
        const char* label_align = lv_xml_get_value_of(attrs, "label_align");
        const bool start = label_align && strcmp(label_align, "start") == 0;
        lv_obj_set_style_text_align(data->label, start ? LV_TEXT_ALIGN_LEFT : LV_TEXT_ALIGN_CENTER,
                                    LV_PART_MAIN);
        spdlog::trace("[ui_button] Set long_mode to '{}'", long_mode);
    }

    // If button has a name, give icon a derived name so it can be found
    const char* btn_name = lv_obj_get_name(btn);
    if (btn_name && strlen(btn_name) > 0) {
        if (data && data->magic == UiButtonData::kMagic && data->icon) {
            char icon_name[128];
            snprintf(icon_name, sizeof(icon_name), "%s_icon", btn_name);
            lv_obj_set_name(data->icon, icon_name);
            spdlog::trace("[ui_button] Set icon name to '{}'", icon_name);
        }
    }

    // Attribute-level analog of `<bind_flag_if_eq subject=... flag="hidden"
    // ref_value="N"/>`, but targeting the internal label instead of the button
    // itself, which XML child bindings can't reach. Lets `ui_button` collapse
    // to icon-only without parallel button instances. label_hidden_if_bp_eq is
    // the ui_breakpoint spelling of label_hidden_subject + label_hidden_if_eq.
    const char* label_hidden_bp = lv_xml_get_value_of(attrs, "label_hidden_if_bp_eq");
    const char* label_hidden_subject = lv_xml_get_value_of(attrs, "label_hidden_subject");
    const char* label_hidden_ref = lv_xml_get_value_of(attrs, "label_hidden_if_eq");
    if (label_hidden_bp) {
        label_hidden_subject = helix::kBreakpointSubjectName;
        label_hidden_ref = label_hidden_bp;
    }
    // Hiding the label collapses the button to its icon, so a button with no
    // icon, static or bound, takes no label-hiding binding: it would go blank.
    const char* bind_icon_attr = lv_xml_get_value_of(attrs, "bind_icon");
    const bool can_collapse = data && data->magic == UiButtonData::kMagic && data->label &&
                              (data->icon || (bind_icon_attr && bind_icon_attr[0] != '\0'));
    if (can_collapse) {
        bind_part_hidden(state, btn, label_hidden_subject, label_hidden_ref, "label",
                         [](lv_observer_t* o, lv_subject_t* s) {
                             auto* target = static_cast<lv_obj_t*>(lv_observer_get_target_obj(o));
                             intptr_t ref =
                                 reinterpret_cast<intptr_t>(lv_observer_get_user_data(o));
                             ui_button_set_label_hidden(target, lv_subject_get_int(s) == ref);
                         });
    }

    // The expression spelling: label_hidden_cond="ui_is_portrait and ui_breakpoint lt 3"
    // hides the label while the condition holds, resolved in this button's scope.
    const char* label_hidden_cond = lv_xml_get_value_of(attrs, "label_hidden_cond");
    if (label_hidden_cond && label_hidden_cond[0] != '\0' && can_collapse) {
        lv_xml_expr_t* expr = lv_xml_expr_compile(
            label_hidden_cond,
            [](void* ctx, const char* name) -> lv_subject_t* {
                return lv_xml_get_subject(static_cast<lv_xml_component_scope_t*>(ctx), name);
            },
            &state->scope);
        if (expr) {
            lv_xml_expr_bind(
                expr, btn,
                [](void* user_data, int32_t value) {
                    ui_button_set_label_hidden(static_cast<lv_obj_t*>(user_data), value != 0);
                },
                btn);
        } else {
            spdlog::warn("[ui_button] label_hidden_cond '{}' does not compile", label_hidden_cond);
        }
    }

    const char* icon_fit = lv_xml_get_value_of(attrs, "icon_fit");
    const bool fit_icon = icon_fit && strcmp(icon_fit, "icon") == 0;
    if (icon_fit && (strcmp(icon_fit, "auto") == 0 || fit_icon) && data &&
        data->magic == UiButtonData::kMagic && data->icon && data->label) {
        data->icon_fit_auto = !fit_icon;
        data->icon_fit_icon = fit_icon;
        // DECLARATIVE_OK: the widget's own size drives the fit decision
        lv_obj_add_event_cb(btn, button_resized_cb, LV_EVENT_SIZE_CHANGED, nullptr);
    }

    // The icon's spelling of label_hidden_subject: a button that reads as text
    // alone at some sizes keeps one declaration instead of two instances.
    if (data && data->magic == UiButtonData::kMagic && data->icon) {
        bind_part_hidden(state, btn, lv_xml_get_value_of(attrs, "icon_hidden_subject"),
                         lv_xml_get_value_of(attrs, "icon_hidden_if_eq"), "icon",
                         [](lv_observer_t* o, lv_subject_t* s) {
                             auto* target = static_cast<lv_obj_t*>(lv_observer_get_target_obj(o));
                             intptr_t ref =
                                 reinterpret_cast<intptr_t>(lv_observer_get_user_data(o));
                             ui_button_set_icon_hidden(target, lv_subject_get_int(s) == ref);
                         });
    }

    // Attribute-level sibling of label_hidden_if_bp_eq for the opposite
    // problem: at ui_breakpoint <= N the row layout's width budget clips the
    // label, so restack the button icon-over-label (the create-time
    // icon_position="top" recipe) instead of hiding it. Above N the button
    // returns to the row layout it declared at create time.
    const char* stacked_bp = lv_xml_get_value_of(attrs, "stacked_if_bp_lte");
    if ((stacked_bp || lv_xml_get_value_of(attrs, "stacked_subject")) && data &&
        data->magic == UiButtonData::kMagic) {
        data->row_height = lv_obj_get_style_height(btn, LV_PART_MAIN);
        data->row_height_set = true;
    }
    if (stacked_bp && data && data->magic == UiButtonData::kMagic && data->icon && data->label) {
        lv_subject_t* bp_subject = lv_xml_get_subject(&state->scope, helix::kBreakpointSubjectName);
        if (bp_subject) {
            intptr_t ref_val = static_cast<intptr_t>(atoi(stacked_bp));
            lv_subject_add_observer_obj(
                bp_subject,
                [](lv_observer_t* o, lv_subject_t* s) {
                    auto* target = static_cast<lv_obj_t*>(lv_observer_get_target_obj(o));
                    intptr_t ref = reinterpret_cast<intptr_t>(lv_observer_get_user_data(o));
                    ui_button_set_stacked(target, lv_subject_get_int(s) <= ref);
                },
                btn, reinterpret_cast<void*>(ref_val));
            spdlog::trace("[ui_button] stacked_if_bp_lte={} bound to ui_breakpoint",
                          static_cast<int>(ref_val));
        } else {
            spdlog::warn("[ui_button] stacked_if_bp_lte set but ui_breakpoint subject "
                         "not found");
        }
    }

    // The subject spelling of stacked_if_bp_lte, as label_hidden_subject is of
    // label_hidden_if_bp_eq: stacked while the subject equals stacked_if_eq. A
    // <subject_expr> lets a layout stack on any condition (orientation and tier).
    const char* stacked_subject = lv_xml_get_value_of(attrs, "stacked_subject");
    const char* stacked_ref = lv_xml_get_value_of(attrs, "stacked_if_eq");
    if (stacked_subject && stacked_subject[0] != '\0' && data &&
        data->magic == UiButtonData::kMagic && data->icon && data->label) {
        lv_subject_t* subject = lv_xml_get_subject(&state->scope, stacked_subject);
        if (subject && stacked_ref) {
            intptr_t ref_val = static_cast<intptr_t>(atoi(stacked_ref));
            lv_subject_add_observer_obj(
                subject,
                [](lv_observer_t* o, lv_subject_t* s) {
                    auto* target = static_cast<lv_obj_t*>(lv_observer_get_target_obj(o));
                    intptr_t ref = reinterpret_cast<intptr_t>(lv_observer_get_user_data(o));
                    ui_button_set_stacked(target, lv_subject_get_int(s) == ref);
                },
                btn, reinterpret_cast<void*>(ref_val));
            spdlog::trace("[ui_button] stacked while {} == {}", stacked_subject,
                          static_cast<int>(ref_val));
        } else {
            spdlog::warn("[ui_button] stacked_subject '{}' {}", stacked_subject,
                         subject ? "has no stacked_if_eq" : "not found");
        }
    }

    const char* click_sound = lv_xml_get_value_of(attrs, "click_sound");
    if (click_sound && strcmp(click_sound, "false") == 0) {
        helix::ui::obj_set_flags(btn, LV_OBJ_FLAG_USER_4, true);
    }

    if (data && data->magic == UiButtonData::kMagic) {
        sync_icon_only_state(btn, data);
    }
}

} // namespace

// NAMESPACE_OK: joins this header's global ui_button_* free-function API
lv_style_t* ui_button_variant_style(const char* variant, bool solid) {
    return ThemeManager::instance().get_style(
        button_variant_role(variant ? variant : "primary", solid));
}

// Exported for teardown paths that null user_data across a widget tree (see
// Modal::disarm_tree): they must leave ui_button's own allocation in place so
// button_delete_cb can still find and free it.
bool ui_button_owns_user_data(const lv_obj_t* obj) {
    if (!obj || live_ui_buttons().count(obj) == 0) {
        return false;
    }
    const auto* data =
        static_cast<const UiButtonData*>(lv_obj_get_user_data(const_cast<lv_obj_t*>(obj)));
    return data && data->magic == UiButtonData::kMagic;
}

void ui_button_init() {
    lv_xml_register_widget("ui_button", ui_button_create, ui_button_apply);
    spdlog::trace("[ui_button] Registered semantic button widget");
}

void ui_button_invalidate_icon_font_cache() {
    s_icon_font_resolved = false;
}

void ui_button_set_text(lv_obj_t* btn, const char* text) {
    if (!btn || !text) {
        return;
    }
    auto* data = static_cast<UiButtonData*>(lv_obj_get_user_data(btn));
    if (!data || data->magic != UiButtonData::kMagic || !data->label) {
        return;
    }
    lv_label_set_text(data->label, text);
    // Label invalidation only redraws the label area — force the whole button
    // to repaint so the background behind the label is consistent
    lv_obj_invalidate(btn);
}

void ui_button_set_icon(lv_obj_t* btn, const char* icon_name) {
    if (!btn || !icon_name) {
        return;
    }
    auto* data = static_cast<UiButtonData*>(lv_obj_get_user_data(btn));
    if (!data || data->magic != UiButtonData::kMagic || !data->icon) {
        return;
    }

    const char* codepoint = helix::ui::icon::lookup_codepoint(icon_name);
    if (!codepoint) {
        const char* stripped = helix::ui::icon::strip_legacy_prefix(icon_name);
        if (stripped != icon_name) {
            codepoint = helix::ui::icon::lookup_codepoint(stripped);
        }
    }
    if (!codepoint) {
        spdlog::warn("[ui_button] Icon '{}' not found", icon_name);
        return;
    }

    lv_label_set_text(data->icon, codepoint);
    lv_obj_invalidate(btn);
}

void ui_button_set_label_hidden(lv_obj_t* btn, bool hidden) {
    if (!btn) {
        return;
    }
    auto* data = static_cast<UiButtonData*>(lv_obj_get_user_data(btn));
    if (!data || data->magic != UiButtonData::kMagic || !data->label) {
        return;
    }
    data->label_hidden_requested = hidden;
    lv_obj_set_hidden(data->label, hidden || data->label_no_fit);
    if (data->min_width_content) {
        fit_column_min_width(btn, data);
    }
    update_icon_fit(btn, data);
    sync_icon_only_state(btn, data);
}

// NAMESPACE_OK: joins this header's global ui_button_* free-function API
void ui_button_set_icon_hidden(lv_obj_t* btn, bool hidden) {
    if (!btn) {
        return;
    }
    auto* data = static_cast<UiButtonData*>(lv_obj_get_user_data(btn));
    if (!data || data->magic != UiButtonData::kMagic || !data->icon) {
        return;
    }
    data->icon_hidden_requested = hidden;
    refresh_icon_slot(btn, data);
}

// NAMESPACE_OK: joins this header's global ui_button_* free-function API
void ui_button_set_stacked(lv_obj_t* btn, bool stacked) {
    if (!btn) {
        return;
    }
    auto* data = static_cast<UiButtonData*>(lv_obj_get_user_data(btn));
    if (!data || data->magic != UiButtonData::kMagic || !data->icon || !data->label) {
        return;
    }
    if (stacked) {
        // Icon over label, the create-time icon_position="top" recipe. The
        // button also fills its parent's height: a stacked button lives in a
        // growable row, and a fixed-height button would float inside it.
        lv_obj_set_flex_flow(btn, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(btn, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                              LV_FLEX_ALIGN_CENTER);
        // No pad_row - the label carries pad_top instead
        lv_obj_set_style_pad_row(btn, 0, LV_PART_MAIN);
        lv_obj_set_style_height(btn, lv_pct(100), LV_PART_MAIN);
        fit_column_min_width(btn, data);
        lv_obj_move_to_index(data->icon, data->icon_on_bottom ? -1 : 0);
        lv_obj_set_style_text_font(data->label, theme_manager_get_font("font_small"), LV_PART_MAIN);
        lv_obj_set_style_pad_top(data->label, theme_manager_get_spacing("space_xxs"), LV_PART_MAIN);
        if (data->label_bounded)
            apply_label_bound(data, false);
    } else {
        // Icon beside label, the create-time row recipe, at the height the
        // button declared.
        lv_obj_set_flex_flow(btn, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(btn, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                              LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(btn, theme_manager_get_spacing("space_xs"), LV_PART_MAIN);
        lv_obj_set_style_height(btn,
                                data->row_height_set ? data->row_height
                                                     : theme_manager_get_spacing("button_height"),
                                LV_PART_MAIN);
        lv_obj_move_to_index(data->icon, data->icon_on_right ? -1 : 0);
        if (data->min_width_content) {
            lv_obj_set_style_min_width(btn, LV_SIZE_CONTENT, LV_PART_MAIN);
        }
        lv_obj_remove_local_style_prop(data->label, LV_STYLE_TEXT_FONT, LV_PART_MAIN);
        lv_obj_remove_local_style_prop(data->label, LV_STYLE_PAD_TOP, LV_PART_MAIN);
        if (data->label_bounded)
            apply_label_bound(data, true);
    }
}

lv_obj_t* ui_button_get_icon(lv_obj_t* btn) {
    if (!btn) {
        return nullptr;
    }
    auto* data = static_cast<UiButtonData*>(lv_obj_get_user_data(btn));
    if (!data || data->magic != UiButtonData::kMagic) {
        return nullptr;
    }
    return data->icon;
}

// NAMESPACE_OK: joins this header's global ui_button_* free-function API
lv_obj_t* ui_button_get_label(lv_obj_t* btn) {
    if (!btn) {
        return nullptr;
    }
    auto* data = static_cast<UiButtonData*>(lv_obj_get_user_data(btn));
    if (!data || data->magic != UiButtonData::kMagic) {
        return nullptr;
    }
    return data->label;
}

lv_obj_t* ui_button_get_op_spinner(lv_obj_t* btn) {
    if (!btn) {
        return nullptr;
    }
    auto* data = static_cast<UiButtonData*>(lv_obj_get_user_data(btn));
    if (!data || data->magic != UiButtonData::kMagic) {
        return nullptr;
    }
    return data->op_spinner;
}
