// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_key_nav.h"

#include "ui_effects.h"
#include "ui_keyboard_manager.h"
#include "ui_modal.h"
#include "ui_nav.h"
#include "ui_nav_manager.h"
#include "ui_tap_target.h"

#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "lvgl/src/indev/lv_indev_private.h" // long_press_time, long_press_repeat_time: no public getter
#include "theme_manager.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <climits>
#include <cstdlib>
#include <iterator>
#include <utility>

namespace helix::ui {
namespace {

bool is_arrow(uint32_t key) {
    return key == LV_KEY_UP || key == LV_KEY_DOWN || key == LV_KEY_LEFT || key == LV_KEY_RIGHT;
}

bool is_type(const lv_obj_t* obj, const lv_obj_class_t* cls) {
    return obj != nullptr && lv_obj_check_type(obj, cls);
}

bool is_spinbox(const lv_obj_t* obj) {
#if LV_USE_SPINBOX
    return is_type(obj, &lv_spinbox_class);
#else
    (void)obj;
    return false;
#endif
}

/// A plain text field: OK raises the keyboard, Left and Right move its cursor.
bool is_text_field(const lv_obj_t* obj) {
    return is_type(obj, &lv_textarea_class) && !is_spinbox(obj);
}

bool is_roller(const lv_obj_t* obj) {
#if LV_USE_ROLLER
    return is_type(obj, &lv_roller_class);
#else
    (void)obj;
    return false;
#endif
}

/// Widgets OK puts in edit mode, where arrows change the value instead of moving focus.
bool takes_edit_mode(const lv_obj_t* obj) {
    return is_type(obj, &lv_slider_class) || is_type(obj, &lv_arc_class) || is_roller(obj) ||
           is_spinbox(obj);
}

/// A button matrix or a widget built on one: the on-screen keyboard is an lv_keyboard.
bool is_button_matrix(const lv_obj_t* obj) {
    return obj != nullptr && lv_obj_has_class(obj, &lv_buttonmatrix_class);
}

/// Widgets whose arrows and OK LVGL already handles: an open dropdown's list and a button
/// matrix (the on-screen keyboard among them) move their own selection.
bool owns_keys(const lv_obj_t* obj) {
    if (is_type(obj, &lv_dropdown_class)) {
        return lv_dropdown_is_open(const_cast<lv_obj_t*>(obj));
    }
    return is_button_matrix(obj);
}

/// A scope that is itself the control: the on-screen keyboard is one button matrix.
bool root_is_control(const lv_obj_t* root) {
    return is_button_matrix(root);
}

bool visible_inside(lv_obj_t* obj, const lv_obj_t* root) {
    for (lv_obj_t* o = obj; o != nullptr; o = lv_obj_get_parent(o)) {
        if (lv_obj_is_hidden(o)) {
            return false;
        }
        if (o == root) {
            return true;
        }
    }
    return false;
}

/// True when some of @p obj shows: what its ancestors' bounds leave of it is not empty.
/// A row below a list's fold or a carousel's next page is not on screen.
bool on_screen(lv_obj_t* obj) {
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    for (lv_obj_t* p = lv_obj_get_parent(obj); p != nullptr; p = lv_obj_get_parent(p)) {
        lv_area_t b;
        lv_obj_get_coords(p, &b);
        a = {std::max(a.x1, b.x1), std::max(a.y1, b.y1), std::min(a.x2, b.x2),
             std::min(a.y2, b.y2)};
        if (a.x1 > a.x2 || a.y1 > a.y2) {
            return false;
        }
    }
    return true;
}

bool is_ancestor_of(const lv_obj_t* ancestor, lv_obj_t* obj) {
    for (lv_obj_t* o = lv_obj_get_parent(obj); o != nullptr; o = lv_obj_get_parent(o)) {
        if (o == ancestor) {
            return true;
        }
    }
    return false;
}

/// Draws the focus ring's outline again after the object's children, as a border inside its
/// edge: a chart or image that fills its card would otherwise hide the ring under it.
void draw_ring_over_children(lv_event_t* e) {
    lv_obj_t* obj = lv_event_get_target_obj(e);
    if (!lv_obj_has_state(obj, LV_STATE_FOCUS_KEY)) {
        return;
    }
    const int32_t width = lv_obj_get_style_outline_width(obj, LV_PART_MAIN);
    if (width <= 0) {
        return;
    }
    lv_draw_rect_dsc_t dsc;
    lv_draw_rect_dsc_init(&dsc);
    dsc.bg_opa = LV_OPA_TRANSP;
    dsc.border_color = lv_obj_get_style_outline_color(obj, LV_PART_MAIN);
    dsc.border_opa = lv_obj_get_style_outline_opa(obj, LV_PART_MAIN);
    dsc.border_width = width;
    dsc.radius = lv_obj_get_style_radius(obj, LV_PART_MAIN);
    lv_area_t area;
    lv_obj_get_coords(obj, &area);
    lv_draw_rect(lv_event_get_layer(e), &dsc, &area);
}

/// Where a cover is looked for: the screen beside the app layout, or LVGL's top layer.
enum class CoverLayer { Screen, Top };

/// The topmost visible child of @p parent, above @p stop, that covers all of @p area, else
/// nullptr. A child smaller than the area (a toast) and screen chrome never take the keys.
/// On the screen a backdrop is passed over, as one can outlive its closing dialog. On the
/// top layer a backdrop belongs to a dialog drawn over everything below it, so the search
/// stops there and the dialog takes the keys; a top-layer child with nothing to press
/// (confetti, a busy scrim) is passed over.
lv_obj_t* cover_in(lv_obj_t* parent, const lv_area_t& area, const lv_obj_t* stop,
                   CoverLayer layer) {
    for (int32_t i = static_cast<int32_t>(lv_obj_get_child_count(parent)) - 1; i >= 0; --i) {
        lv_obj_t* child = lv_obj_get_child(parent, i);
        if (child == stop) {
            break;
        }
        if (lv_obj_is_hidden(child) || helix::ui::is_screen_chrome(child)) {
            continue;
        }
        if (nav::is_backdrop(child)) {
            if (layer == CoverLayer::Top) {
                return nullptr;
            }
            continue;
        }
        lv_area_t over;
        lv_obj_get_coords(child, &over);
        if (over.x1 > area.x1 || over.y1 > area.y1 || over.x2 < area.x2 || over.y2 < area.y2) {
            continue;
        }
        if (layer == CoverLayer::Top && KeyNavigator::candidates(child).empty()) {
            continue;
        }
        return child;
    }
    return nullptr;
}

/// A full-screen layer on LVGL's top layer (the first-run tour, the lock screen). It draws
/// over everything on the screen, dialogs included.
lv_obj_t* top_layer_cover() {
    lv_obj_t* top = lv_layer_top();
    lv_obj_t* screen = lv_screen_active();
    if (top == nullptr || screen == nullptr) {
        return nullptr;
    }
    lv_area_t area;
    lv_obj_get_coords(screen, &area);
    return cover_in(top, area, nullptr, CoverLayer::Top);
}

/// A full-screen flow built on the screen beside the app layout (the setup wizard), above
/// the layout and any overlay on it, else nullptr. It owns the keys even while its every
/// button is disabled, so nothing hidden under it is reached.
lv_obj_t* app_cover() {
    lv_obj_t* layout = nav::app_layout();
    lv_obj_t* parent = layout != nullptr ? lv_obj_get_parent(layout) : nullptr;
    if (parent == nullptr) {
        return nullptr;
    }
    lv_obj_t* overlay = nav::top_overlay();
    lv_area_t area;
    lv_obj_get_coords(layout, &area);
    lv_obj_t* cover =
        cover_in(parent, area, overlay != nullptr ? overlay : layout, CoverLayer::Screen);
    return cover != layout ? cover : nullptr;
}

/// True when @p obj is @p root or inside it.
bool within(const lv_obj_t* obj, const lv_obj_t* root) {
    for (; obj != nullptr; obj = lv_obj_get_parent(obj)) {
        if (obj == root) {
            return true;
        }
    }
    return false;
}

/// The open on-screen keyboard that takes the keys, else nullptr. A top-layer cover (the
/// lock screen) hides a keyboard left open under it, unless the keyboard is its own.
lv_obj_t* live_keyboard() {
    KeyboardManager& kb = KeyboardManager::instance();
    lv_obj_t* keyboard = kb.is_visible() ? kb.get_instance() : nullptr;
    // One sliding out has no field any more, and takes no keys.
    if (keyboard == nullptr || lv_keyboard_get_textarea(keyboard) == nullptr) {
        return nullptr;
    }
    lv_obj_t* cover = top_layer_cover();
    return cover == nullptr || within(keyboard, cover) ? keyboard : nullptr;
}

bool center_inside(const lv_obj_t* obj, const lv_obj_t* other) {
    lv_area_t a;
    lv_area_t b;
    lv_obj_get_coords(obj, &a);
    lv_obj_get_coords(other, &b);
    const int32_t cx = (a.x1 + a.x2) / 2;
    const int32_t cy = (a.y1 + a.y2) / 2;
    return cx >= b.x1 && cx <= b.x2 && cy >= b.y1 && cy <= b.y2;
}

/// Collects the controls arrows can reach under @p obj:
///  - an input widget is one control, and its children are its face;
///  - an object whose subtree holds controls delegates to them (a carousel that hit-tests
///    its tiles), so only the controls inside count;
///  - an object centered on a control already collected duplicates it (a count badge
///    over its bell), so only the first counts.
void collect(lv_obj_t* obj, std::vector<lv_obj_t*>& out) {
    const uint32_t n = lv_obj_get_child_count(obj);
    for (uint32_t i = 0; i < n; ++i) {
        lv_obj_t* child = lv_obj_get_child(obj, static_cast<int32_t>(i));
        if (lv_obj_is_hidden(child)) {
            continue;
        }
        const bool control = lv_obj_is_clickable(child) &&
                             !lv_obj_has_state(child, LV_STATE_DISABLED) &&
                             lv_obj_get_width(child) > 0 && lv_obj_get_height(child) > 0 &&
                             handles_tap(child, TapReaction::Activate);
        if (control && is_input_widget(child)) {
            out.push_back(child);
            continue;
        }
        const size_t before = out.size();
        collect(child, out);
        if (control && out.size() == before) {
            out.push_back(child);
        }
    }
}

/// Drops each control centered on one listed before it that is not its ancestor.
void drop_duplicates(std::vector<lv_obj_t*>& list) {
    std::vector<lv_obj_t*> kept;
    for (lv_obj_t* obj : list) {
        const bool duplicate = std::any_of(kept.begin(), kept.end(), [obj](lv_obj_t* k) {
            return !is_ancestor_of(k, obj) && center_inside(obj, k);
        });
        if (!duplicate) {
            kept.push_back(obj);
        }
    }
    list.swap(kept);
}

/// Reading order: top to bottom, then left to right.
lv_obj_t* first_in_reading_order(const std::vector<lv_obj_t*>& list) {
    lv_obj_t* best = nullptr;
    lv_area_t best_area{};
    for (lv_obj_t* obj : list) {
        lv_area_t a;
        lv_obj_get_coords(obj, &a);
        if (best == nullptr || a.y1 < best_area.y1 ||
            (a.y1 == best_area.y1 && a.x1 < best_area.x1)) {
            best = obj;
            best_area = a;
        }
    }
    return best;
}

/// The control an arrow entering the scope lands on: the one nearest the edge the arrow
/// moves away from. Right enters at the left edge, Left at the right, Down at the top and
/// Up at the bottom; a tie goes to the topmost (Right, Left) or leftmost (Down, Up). A
/// control on screen wins over one a scroll would bring in.
lv_obj_t* entry_for_arrow(const std::vector<lv_obj_t*>& list, uint32_t key) {
    const bool horizontal = key == LV_KEY_LEFT || key == LV_KEY_RIGHT;
    // Smaller is nearer the entry edge.
    auto rank = [key, horizontal](const lv_area_t& a) {
        const int32_t edge = key == LV_KEY_RIGHT  ? a.x1
                             : key == LV_KEY_LEFT ? -a.x2
                             : key == LV_KEY_DOWN ? a.y1
                                                  : -a.y2;
        return std::pair<int32_t, int32_t>(edge, horizontal ? a.y1 : a.x1);
    };
    lv_obj_t* best = nullptr;
    std::pair<int32_t, int32_t> best_rank{};
    bool best_shown = false;
    for (lv_obj_t* obj : list) {
        const bool shown = on_screen(obj);
        if (best_shown && !shown) {
            continue;
        }
        lv_area_t a;
        lv_obj_get_coords(obj, &a);
        const auto r = rank(a);
        if (best == nullptr || (shown && !best_shown) || r < best_rank) {
            best = obj;
            best_rank = r;
            best_shown = shown;
        }
    }
    return best;
}

/// The control the scope declares as its start (`key_nav_start` in XML), else nullptr. A
/// mark on a container covers the controls inside it; among several, reading order decides.
lv_obj_t* declared_start(const std::vector<lv_obj_t*>& list, const lv_obj_t* root) {
    std::vector<lv_obj_t*> marked;
    for (lv_obj_t* obj : list) {
        for (lv_obj_t* o = obj; o != nullptr && o != root; o = lv_obj_get_parent(o)) {
            if (lv_xml_is_key_nav_start(o)) {
                marked.push_back(obj);
                break;
            }
        }
    }
    return first_in_reading_order(marked);
}

/// Gap between the spans [a1, a2] and [b1, b2]; 0 when they overlap.
int32_t span_gap(int32_t a1, int32_t a2, int32_t b1, int32_t b2) {
    if (b1 > a2) {
        return b1 - a2;
    }
    if (a1 > b2) {
        return a1 - b2;
    }
    return 0;
}

} // namespace

KeyNavigator& KeyNavigator::instance() {
    static KeyNavigator nav;
    return nav;
}

void KeyNavigator::attach(lv_indev_t* indev) {
    if (indev == nullptr || lv_indev_get_type(indev) != LV_INDEV_TYPE_KEYPAD) {
        return;
    }
    if (lv_indev_get_read_cb(indev) == &KeyNavigator::read_cb) {
        return;
    }
    forget(indev);
    wrapped_.push_back({indev, lv_indev_get_read_cb(indev)});
    lv_indev_set_read_cb(indev, &KeyNavigator::read_cb);
    lv_indev_add_event_cb(
        indev,
        [](lv_event_t* e) {
            instance().forget(static_cast<lv_indev_t*>(lv_event_get_current_target(e)));
        },
        LV_EVENT_DELETE, nullptr);
    spdlog::debug("[KeyNav] Keypad {} attached", static_cast<void*>(indev));
}

void KeyNavigator::forget(lv_indev_t* indev) {
    wrapped_.erase(std::remove_if(wrapped_.begin(), wrapped_.end(),
                                  [indev](const Wrapped& w) { return w.indev == indev; }),
                   wrapped_.end());
}

void KeyNavigator::reset() {
    for (const Wrapped& w : wrapped_) {
        if (lv_indev_get_read_cb(w.indev) == &KeyNavigator::read_cb) {
            lv_indev_set_read_cb(w.indev, w.original);
        }
    }
    wrapped_.clear();
    // Every live pointer stops reporting to this navigator, whichever ones were watched.
    for (lv_indev_t* i = lv_indev_get_next(nullptr); i != nullptr; i = lv_indev_get_next(i)) {
        lv_indev_remove_event_cb_with_user_data(i, &KeyNavigator::pointer_pressed_cb, nullptr);
    }
    memory_.clear();
    last_scope_.reset();
    wake_hook_ = nullptr;
    root_back_ = nullptr;
    scope_provider_ = nullptr;
    moving_to_.reset();
    typed_in_.reset();
    stepped_.reset();
    key_input_last_ = false;
    restore_queued_ = false;
}

void KeyNavigator::watch_pointer(lv_indev_t* indev) {
    if (indev == nullptr || lv_indev_get_type(indev) != LV_INDEV_TYPE_POINTER) {
        return;
    }
    lv_indev_remove_event_cb_with_user_data(indev, &KeyNavigator::pointer_pressed_cb, nullptr);
    lv_indev_add_event_cb(indev, &KeyNavigator::pointer_pressed_cb, LV_EVENT_PRESSED, nullptr);
}

void KeyNavigator::pointer_pressed_cb(lv_event_t* /*e*/) {
    instance().pointer_input();
}

void KeyNavigator::pointer_input() {
    key_input_last_ = false;
    lv_group_t* g = group();
    if (g == nullptr) {
        return;
    }
    end_edit(g);
    if (lv_obj_t* focused = lv_group_get_focused(g)) {
        lv_obj_remove_state(focused, LV_STATE_FOCUS_KEY);
    }
}

void KeyNavigator::set_wake_hook(std::function<bool()> hook) {
    wake_hook_ = std::move(hook);
}

void KeyNavigator::set_root_back_handler(std::function<void()> handler) {
    root_back_ = std::move(handler);
}

void KeyNavigator::set_scope_provider(std::function<lv_obj_t*()> provider) {
    scope_provider_ = std::move(provider);
}

lv_group_t* KeyNavigator::group() const {
    for (const Wrapped& w : wrapped_) {
        if (lv_group_t* g = lv_indev_get_group(w.indev)) {
            return g;
        }
    }
    return lv_group_get_default();
}

lv_obj_t* KeyNavigator::scope_root() const {
    if (scope_provider_) {
        return scope_provider_();
    }
    if (lv_obj_t* keyboard = live_keyboard()) {
        return keyboard;
    }
    if (lv_obj_t* cover = top_layer_cover()) {
        return cover;
    }
    if (lv_obj_t* dialog = ModalStack::instance().top_dialog()) {
        return dialog;
    }
    if (lv_obj_t* cover = app_cover()) {
        return cover;
    }
    if (lv_obj_t* overlay = nav::top_overlay()) {
        return overlay;
    }
    if (lv_obj_t* layout = nav::app_layout()) {
        return layout;
    }
    return lv_screen_active();
}

std::vector<lv_obj_t*> KeyNavigator::candidates(lv_obj_t* root) {
    std::vector<lv_obj_t*> out;
    if (root_is_control(root)) {
        out.push_back(root);
    } else if (root != nullptr) {
        collect(root, out);
        drop_duplicates(out);
    }
    return out;
}

lv_obj_t* KeyNavigator::pick(lv_obj_t* from, const std::vector<lv_obj_t*>& list, uint32_t key) {
    if (from == nullptr || !is_arrow(key)) {
        return nullptr;
    }
    lv_area_t f;
    lv_obj_get_coords(from, &f);
    const bool horizontal = key == LV_KEY_LEFT || key == LV_KEY_RIGHT;
    const bool forward = key == LV_KEY_RIGHT || key == LV_KEY_DOWN;
    const int32_t from_center = horizontal ? (f.x1 + f.x2) / 2 : (f.y1 + f.y2) / 2;

    // A control on screen wins over one a scroll would bring in: the next row below a
    // list's fold, or the carousel's next page, is reached only from the edge.
    lv_obj_t* best = nullptr;
    int64_t best_score = INT64_MAX;
    bool best_shown = false;
    for (lv_obj_t* obj : list) {
        if (obj == from) {
            continue;
        }
        const bool shown = on_screen(obj);
        if (best_shown && !shown) {
            continue;
        }
        lv_area_t c;
        lv_obj_get_coords(obj, &c);
        // The candidate's near edge must lie past the current control's center, which
        // keeps a neighbor in the same row out of Up and Down.
        const int32_t near_edge = horizontal ? (forward ? c.x1 : c.x2) : (forward ? c.y1 : c.y2);
        if (forward ? near_edge <= from_center : near_edge >= from_center) {
            continue;
        }
        const int32_t far_edge = horizontal ? (forward ? f.x2 : f.x1) : (forward ? f.y2 : f.y1);
        const int64_t along =
            std::max<int32_t>(0, forward ? near_edge - far_edge : far_edge - near_edge);
        const int64_t across =
            horizontal ? span_gap(f.y1, f.y2, c.y1, c.y2) : span_gap(f.x1, f.x2, c.x1, c.x2);
        const int64_t center_offset = horizontal ? std::abs((c.y1 + c.y2) / 2 - (f.y1 + f.y2) / 2)
                                                 : std::abs((c.x1 + c.x2) / 2 - (f.x1 + f.x2) / 2);
        // Straight ahead beats diagonal: a control the move's beam crosses wins over a nearer
        // one off to the side. Among controls the beam crosses, the nearer wins unless the
        // other is far better centered: a settings row's switch sits at its far end.
        const int64_t score = along + 4 * across + center_offset / 8;
        if (score < best_score || (shown && !best_shown)) {
            best_score = score;
            best = obj;
            best_shown = shown;
        }
    }
    return best;
}

void KeyNavigator::focus(lv_group_t* g, lv_obj_t* root, lv_obj_t* target) {
    if (g == nullptr || target == nullptr) {
        return;
    }
    if (lv_obj_get_group(target) != g) {
        if (lv_obj_get_group(target) != nullptr) {
            lv_group_remove_obj(target);
        }
        lv_group_add_obj(g, target);
    }
    // The ring styles join the object the first time a key focuses it, so a touch-only
    // session never carries them. Removing first keeps one copy of each.
    // A button matrix rings its selected key, a slider or arc its knob, anything else itself.
    auto& tm = ThemeManager::instance();
    const bool knob = is_type(target, &lv_slider_class) || is_type(target, &lv_arc_class);
    const lv_style_selector_t part = is_type(target, &lv_buttonmatrix_class) ? LV_PART_ITEMS
                                     : knob                                  ? LV_PART_KNOB
                                                                             : LV_PART_MAIN;
    lv_style_t* ring = tm.get_style(knob ? StyleRole::FocusKnob : StyleRole::FocusRing);
    lv_style_t* edit = tm.get_style(knob ? StyleRole::FocusKnobEdit : StyleRole::FocusEdit);
    lv_obj_remove_style(target, ring, part | LV_STATE_FOCUS_KEY);
    lv_obj_remove_style(target, edit, part | LV_STATE_FOCUS_KEY | LV_STATE_EDITED);
    lv_obj_add_style(target, ring, part | LV_STATE_FOCUS_KEY);
    lv_obj_add_style(target, edit, part | LV_STATE_FOCUS_KEY | LV_STATE_EDITED);
    if (knob) {
        // The track's selectors match the base theme's focus and edit outlines, which win
        // on state precedence otherwise.
        lv_style_t* track = tm.get_style(StyleRole::FocusTrack);
        lv_obj_remove_style(target, track, LV_PART_MAIN | LV_STATE_FOCUS_KEY);
        lv_obj_remove_style(target, track, LV_PART_MAIN | LV_STATE_FOCUS_KEY | LV_STATE_EDITED);
        lv_obj_add_style(target, track, LV_PART_MAIN | LV_STATE_FOCUS_KEY);
        lv_obj_add_style(target, track, LV_PART_MAIN | LV_STATE_FOCUS_KEY | LV_STATE_EDITED);
    }
    if (part == LV_PART_MAIN) {
        // DECLARATIVE_OK: a draw hook; the ring is redrawn over the children that cover it.
        lv_obj_remove_event_cb(target, draw_ring_over_children);
        lv_obj_add_event_cb(target, draw_ring_over_children, LV_EVENT_DRAW_POST, nullptr);
    }

    typed_in_.reset();
    WeakWidget alive(target);
    moving_to_ = alive;
    lv_group_focus_obj(target);
    moving_to_.reset();
    if (lv_obj_t* still = alive.get()) {
        // LVGL selects a first button only for a focus it credits to a keypad, and with a
        // touchscreen attached it credits the touchscreen. OK acts on the selected one.
        if (is_button_matrix(still) &&
            lv_buttonmatrix_get_selected_button(still) == LV_BUTTONMATRIX_BUTTON_NONE) {
            lv_buttonmatrix_set_selected_button(still, 0);
        }
        lv_obj_add_state(still, LV_STATE_FOCUS_KEY);
        lv_obj_scroll_to_view_recursive(still, LV_ANIM_ON);
        last_scope_ = WeakWidget(root);
        if (root != nullptr) {
            for (auto e = memory_.begin(); e != memory_.end();) {
                e = e->second.get() == nullptr ? memory_.erase(e) : std::next(e);
            }
            memory_[root] = WeakWidget(still);
        }
    }
}

lv_obj_t* KeyNavigator::remembered_focus(const lv_obj_t* root) const {
    const auto it = memory_.find(root);
    return it == memory_.end() ? nullptr : it->second.get();
}

void KeyNavigator::remember_focus(lv_obj_t* root, lv_obj_t* target) {
    if (root == nullptr || target == nullptr) {
        return;
    }
    memory_[root] = WeakWidget(target);
}

void KeyNavigator::keyboard_closing(lv_obj_t* keyboard, lv_obj_t* field) {
    if (field == nullptr || lv_obj_is_hidden(keyboard)) {
        return;
    }
    typed_in_ = WeakWidget(field);
    lv_group_t* g = lv_obj_get_group(keyboard);
    if (g == nullptr || lv_group_get_focused(g) != keyboard || lv_obj_get_group(field) != g) {
        return;
    }
    moving_to_ = WeakWidget(field);
    lv_group_focus_obj(field);
    moving_to_.reset();
}

bool KeyNavigator::focus_in_scope(lv_group_t* g, lv_obj_t* root, uint32_t key) {
    if (root == nullptr) {
        return false;
    }
    lv_obj_update_layout(root);
    const std::vector<lv_obj_t*> list = candidates(root);
    lv_obj_t* target = nullptr;
    // A field just typed into outranks the layer's memory: a touch may have focused it.
    for (lv_obj_t* last : {typed_in_.get(), remembered_focus(root)}) {
        if (target == nullptr && last != nullptr &&
            std::find(list.begin(), list.end(), last) != list.end()) {
            target = last;
        }
    }
    if (target == nullptr) {
        target = declared_start(list, root);
    }
    if (target == nullptr) {
        target = is_arrow(key) ? entry_for_arrow(list, key) : first_in_reading_order(list);
    }
    if (target == nullptr) {
        return false;
    }
    focus(g, root, target);
    return true;
}

bool KeyNavigator::step_value(lv_obj_t* obj, uint32_t key) {
    const bool up = key == LV_KEY_RIGHT || key == LV_KEY_UP;
    int32_t min = 0;
    int32_t max = 0;
    int32_t value = 0;
    if (is_type(obj, &lv_slider_class)) {
        min = lv_slider_get_min_value(obj);
        max = lv_slider_get_max_value(obj);
        value = lv_slider_get_value(obj);
    } else if (is_type(obj, &lv_arc_class)) {
        min = lv_arc_get_min_value(obj);
        max = lv_arc_get_max_value(obj);
        value = lv_arc_get_value(obj);
    } else {
        return false;
    }
    // A twentieth of the range a press: a 0-100 slider crosses in 20 presses, not 100.
    const int32_t step = std::max<int32_t>(1, (max - min) / 20);
    const int32_t next =
        std::clamp(value + (up ? step : -step), std::min(min, max), std::max(min, max));
    if (next == value) {
        return true;
    }
    if (is_type(obj, &lv_slider_class)) {
        lv_slider_set_value(obj, next, LV_ANIM_ON);
    } else {
        lv_arc_set_value(obj, next);
    }
    stepped_ = WeakWidget(obj);
    lv_obj_send_event(obj, LV_EVENT_VALUE_CHANGED, nullptr);
    return true;
}

void KeyNavigator::end_edit(lv_group_t* g) {
    lv_group_set_editing(g, false);
    lv_obj_t* moved = stepped_.get();
    stepped_.reset();
    if (moved != nullptr) {
        lv_obj_send_event(moved, LV_EVENT_RELEASED, nullptr);
    }
}

bool KeyNavigator::back() {
    lv_group_t* g = group();
    lv_obj_t* focused = g ? lv_group_get_focused(g) : nullptr;
    if (g != nullptr && lv_group_get_editing(g)) {
        end_edit(g);
        return true;
    }
    if (is_type(focused, &lv_dropdown_class) && lv_dropdown_is_open(focused)) {
        lv_dropdown_close(focused);
        return true;
    }
    if (live_keyboard() != nullptr) {
        KeyboardManager::instance().hide();
        scope_changed();
        return true;
    }
    // A full-screen layer over the app owns Back: its own Escape handling decides, and the
    // dialogs, panels and overlays under it never see it.
    if (lv_obj_t* cover = top_layer_cover()) {
        uint32_t esc = LV_KEY_ESC;
        lv_obj_send_event(cover, LV_EVENT_KEY, &esc);
        return true;
    }
    ModalStack& modals = ModalStack::instance();
    if (lv_obj_t* dialog = modals.top_dialog()) {
        // The dialog's own Escape path, so a modal's on_escape() decides what Back means.
        if (lv_obj_t* backdrop = modals.backdrop_for(dialog)) {
            uint32_t esc = LV_KEY_ESC;
            lv_obj_send_event(backdrop, LV_EVENT_KEY, &esc);
            return true;
        }
    }
    if (lv_obj_t* cover = app_cover()) {
        uint32_t esc = LV_KEY_ESC;
        lv_obj_send_event(cover, LV_EVENT_KEY, &esc);
        return true;
    }
    if (nav::top_overlay() != nullptr) {
        NavigationManager::instance().mark_user_back();
        return nav::go_back();
    }
    // Only a built app has panels to go home to; navigation without a layout has none.
    lv_subject_t* active = nav::app_layout() != nullptr ? nav::active_panel_subject() : nullptr;
    if (active != nullptr && lv_subject_get_int(active) != static_cast<int>(PanelId::Home)) {
        nav::set_active(PanelId::Home);
        return true;
    }
    if (root_back_) {
        root_back_();
        return true;
    }
    return false;
}

void KeyNavigator::scope_changed() {
    if (!key_input_last_ || restore_queued_) {
        return;
    }
    restore_queued_ = true;
    queue_update("KeyNavigator::scope_changed", [] {
        KeyNavigator& nav = instance();
        nav.restore_queued_ = false;
        lv_group_t* g = nav.group();
        lv_obj_t* root = nav.scope_root();
        lv_obj_t* focused = g ? lv_group_get_focused(g) : nullptr;
        if (g == nullptr || root == nullptr || nav.wrapped_.empty()) {
            return;
        }
        // A new top layer takes the focus it last had (or its first control), even where
        // LVGL's own refocus already landed somewhere inside it.
        if (focused == nullptr || !visible_inside(focused, root) ||
            (focused == root && !root_is_control(root)) || nav.last_scope_.get() != root) {
            nav.focus_in_scope(g, root);
        }
    });
}

bool KeyNavigator::on_key(lv_indev_t* indev, uint32_t key) {
    lv_group_t* g = lv_indev_get_group(indev);
    if (g == nullptr) {
        return false;
    }
    key_input_last_ = true;
    lv_obj_t* root = scope_root();
    lv_obj_t* focused = lv_group_get_focused(g);
    // A touch raised the keyboard and focus is still on its field: a physical keyboard types
    // there, so Enter submits it rather than moving into the on-screen keys.
    lv_obj_t* keyboard = live_keyboard();
    const bool typing =
        focused != nullptr && keyboard != nullptr && lv_keyboard_get_textarea(keyboard) == focused;
    const bool in_scope =
        typing || (focused != nullptr && root != nullptr &&
                   (focused != root || root_is_control(root)) && visible_inside(focused, root));

    if (key == LV_KEY_ESC || (key == LV_KEY_BACKSPACE && !(in_scope && is_text_field(focused)))) {
        if (in_scope && is_type(focused, &lv_dropdown_class) && lv_dropdown_is_open(focused)) {
            return false; // the dropdown closes its own list on Escape
        }
        back();
        return true;
    }
    if (!is_arrow(key) && key != LV_KEY_ENTER) {
        return false;
    }
    if (!in_scope) {
        // Nothing to act on in the top layer yet: the first arrow or OK lands focus there,
        // and never reaches a control under an overlay. An arrow enters from the edge it
        // moves away from; OK takes the first control in reading order.
        focus_in_scope(g, root, key);
        return true;
    }
    if (lv_group_get_editing(g)) {
        if (key == LV_KEY_ENTER) {
            end_edit(g);
            return true;
        }
        return step_value(focused, key);
    }
    if (owns_keys(focused)) {
        return false;
    }
    if (key == LV_KEY_ENTER) {
        if (takes_edit_mode(focused)) {
            lv_group_set_editing(g, true);
            return true;
        }
        if (typing) {
            return false;
        }
        if (is_text_field(focused)) {
            KeyboardManager& kb = KeyboardManager::instance();
            kb.show(focused);
            if (kb.is_visible() && kb.get_instance() != nullptr) {
                focus(g, kb.get_instance(), kb.get_instance());
            }
            return true;
        }
        return false;
    }
    if (is_text_field(focused) && (key == LV_KEY_LEFT || key == LV_KEY_RIGHT)) {
        return false; // the cursor moves
    }
    // Positions are read below: a panel rebuilt since the last frame has none yet.
    lv_obj_update_layout(root);
    if (lv_obj_t* next = pick(focused, candidates(root), key)) {
        focus(g, root, next);
    }
    return true;
}

void KeyNavigator::read_cb(lv_indev_t* indev, lv_indev_data_t* data) {
    KeyNavigator& nav = instance();
    auto it = std::find_if(nav.wrapped_.begin(), nav.wrapped_.end(),
                           [indev](const Wrapped& w) { return w.indev == indev; });
    if (it == nav.wrapped_.end()) {
        return;
    }
    if (it->original != nullptr) {
        it->original(indev, data);
    }
    const bool pressed = data->state == LV_INDEV_STATE_PRESSED;
    const bool press_edge = pressed && !it->down;
    it->down = pressed;

    // on_key() may push an overlay or delete widgets, but never the indev or this entry.
    const size_t index = static_cast<size_t>(it - nav.wrapped_.begin());
    if (press_edge) {
        const bool woke = nav.wake_hook_ && nav.wake_hook_();
        const bool handled = woke || nav.on_key(indev, data->key);
        Wrapped& w = nav.wrapped_[index];
        w.swallowing = handled;
        w.repeats = handled && !woke && is_arrow(data->key);
        w.key = data->key;
        w.pressed_at = w.repeated_at = lv_tick_get();
    } else if (pressed && it->swallowing && it->repeats) {
        // A held arrow repeats on the indev's long-press timings, as LVGL repeats a key it
        // sees held. A device that sends its own repeats as fresh presses never gets here.
        if (lv_tick_elaps(it->pressed_at) >= indev->long_press_time &&
            lv_tick_elaps(it->repeated_at) >= indev->long_press_repeat_time) {
            it->repeated_at = lv_tick_get();
            nav.on_key(indev, it->key);
        }
    }
    it = nav.wrapped_.begin() + static_cast<std::ptrdiff_t>(index);
    if (it->swallowing) {
        // LVGL sees the key as never pressed. The release clears the latch.
        data->state = LV_INDEV_STATE_RELEASED;
        if (!pressed) {
            it->swallowing = false;
        }
    }
}

} // namespace helix::ui
