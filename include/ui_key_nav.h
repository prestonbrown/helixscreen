// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_widget_ref.h"

#include "lvgl.h"

#include <functional>
#include <unordered_map>
#include <vector>

/**
 * @file ui_key_nav.h
 * @brief Arrow, OK and Back navigation for a keypad, a keyboard or a TV remote (#1871)
 *
 * KeyNavigator wraps each keypad input device's read callback and decides every key
 * press before LVGL's keypad handling sees it:
 *  - The focus scope is the top layer: the on-screen keyboard, else the top modal dialog,
 *    else the top overlay, else the app layout (navbar and the active panel).
 *  - Arrows move focus to the nearest control in that direction inside the scope. A
 *    control is anything shown and enabled that reacts to a tap (helix::ui::handles_tap).
 *  - OK clicks the focused control. On a slider, arc, roller or spinbox it enters edit
 *    mode, where arrows change the value; OK or Back leaves it. On a text field it raises
 *    the on-screen keyboard. Dropdowns and button matrices keep LVGL's own key handling.
 *  - Back leaves edit mode, closes an open dropdown, the keyboard, the top modal or the
 *    top overlay, in that order; at the root it goes to the home panel, then to the
 *    platform's root handler.
 *  - Each scope remembers its last focused control, so closing an overlay or a modal
 *    hands focus back to the control that opened it.
 *  - Entering a scope with nothing remembered, focus lands on the control marked
 *    `key_nav_start="true"` in XML (or the first inside a marked container). Without one,
 *    a first arrow enters from the edge it moves away from (Right at the left edge, Up at
 *    the bottom); OK, or a layer opening, takes the first control in reading order.
 *  - A key press on a sleeping or dimmed screen only wakes it.
 *
 * @threading Main thread only
 */
namespace helix::ui {

class KeyNavigator {
  public:
    static KeyNavigator& instance();

    /// Wraps @p indev's read callback. A second call for the same device does nothing.
    void attach(lv_indev_t* indev);
    /// Unwraps every device and forgets all state.
    void reset();

    /// A pointer press hides the focus ring and leaves edit mode. Call for each pointer.
    void watch_pointer(lv_indev_t* indev);

    /// The top layer changed (an overlay, a modal or the keyboard came or went). When a key
    /// was the last input, focus moves into the new top layer on the next tick.
    void scope_changed();

    /// The control focus returns to when @p root is the top layer again, else nullptr.
    [[nodiscard]] lv_obj_t* remembered_focus(const lv_obj_t* root) const;

    /// Makes @p target the control focus returns to in @p root. A rebuilt layer hands
    /// its new root the counterpart of the control its old root remembered.
    void remember_focus(lv_obj_t* root, lv_obj_t* target);

    /// @p keyboard is closing: key focus returns to @p field, the one it typed into. A focused
    /// widget that hides hands LVGL's focus to the next object in the group, and a field there
    /// would raise the keyboard again.
    void keyboard_closing(lv_obj_t* keyboard, lv_obj_t* field);

    /// Runs the Back route. Returns false when nothing handled it.
    bool back();

    /// The layer focus is confined to now.
    [[nodiscard]] lv_obj_t* scope_root() const;

    /// The controls arrows can reach inside @p root (root excluded), in tree order.
    [[nodiscard]] static std::vector<lv_obj_t*> candidates(lv_obj_t* root);

    /// The control an arrow @p key moves to from @p from, or nullptr.
    [[nodiscard]] static lv_obj_t* pick(lv_obj_t* from, const std::vector<lv_obj_t*>& candidates,
                                        uint32_t key);

    /// A touch or click happened: the ring hides and edit mode ends. Watched pointers call
    /// it on their press; the sleep wrapper calls it for a wake touch LVGL never sees.
    void pointer_input();

    /// True while a key was the last input (focus-visible).
    [[nodiscard]] bool key_input_last() const {
        return key_input_last_;
    }

    /// The object KeyNavigator is moving focus to right now, else nullptr. Focus handlers
    /// read it to tell a key move from a tap.
    [[nodiscard]] lv_obj_t* moving_focus_to() const {
        return moving_to_.get();
    }

    /// Returns true when a key press woke the screen; that press is then not acted on.
    /// DisplayManager installs its sleep controller's wake here; with none, no press wakes.
    void set_wake_hook(std::function<bool()> hook);
    /// What Back does at the home panel with nothing open (Android TV leaves the app).
    void set_root_back_handler(std::function<void()> handler);
    /// Replaces the scope rule; nullptr restores the default. Tests only.
    void set_scope_provider(std::function<lv_obj_t*()> provider);

  private:
    KeyNavigator() = default;

    struct Wrapped {
        lv_indev_t* indev;
        lv_indev_read_cb_t original;
        bool down = false;       ///< the device reports a key held
        bool swallowing = false; ///< the held key was consumed here; hide it until release
        bool repeats = false;    ///< the held key is an arrow handled here, so holding repeats it
        uint32_t key = 0;
        uint32_t pressed_at = 0;  ///< lv_tick of the press
        uint32_t repeated_at = 0; ///< lv_tick of the last repeat
    };

    void forget(lv_indev_t* indev);
    static void read_cb(lv_indev_t* indev, lv_indev_data_t* data);
    static void pointer_pressed_cb(lv_event_t* e);

    /// Decides one key press. True means it was handled here and LVGL must not see it.
    bool on_key(lv_indev_t* indev, uint32_t key);
    /// Lands focus in @p root: the control it last had, else the one marked
    /// `key_nav_start`, else for an arrow @p key the control at the edge it enters from,
    /// else the first in reading order.
    bool focus_in_scope(lv_group_t* group, lv_obj_t* root, uint32_t key = 0);
    void focus(lv_group_t* group, lv_obj_t* root, lv_obj_t* target);
    bool step_value(lv_obj_t* obj, uint32_t key);
    /// Leaves edit mode. A slider or arc a key moved gets LV_EVENT_RELEASED, as a finger
    /// lifting off it would send: settings that commit on release save then.
    void end_edit(lv_group_t* group);
    lv_group_t* group() const;

    std::vector<Wrapped> wrapped_;
    std::unordered_map<const lv_obj_t*, WeakWidget> memory_;
    WeakWidget last_scope_; ///< the layer the last key focus landed in
    std::function<bool()> wake_hook_;
    std::function<void()> root_back_;
    std::function<lv_obj_t*()> scope_provider_;
    WeakWidget moving_to_;
    WeakWidget typed_in_; ///< the field a closed keyboard typed into, until a key moves focus
    WeakWidget stepped_;  ///< the value widget a key moved in this edit, owed its release
    bool key_input_last_ = false;
    bool restore_queued_ = false;
};

} // namespace helix::ui
