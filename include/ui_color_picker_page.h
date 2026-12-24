// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_color_picker_view.h"

#include "overlay_base.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace helix::ui {

/**
 * The color picker as an overlay page: back, the readout and the Grid | Sliders
 * switch in the header, the picker filling the body. A host with a draft of its
 * own (the slot editor) opens it: every change reaches on_change at once, Back
 * returns, and the host's own Save commits. on_close fires whenever the page
 * leaves the stack. A host may add its own controls between the header and the
 * picker: @p host_controls names an XML component the page builds there (the
 * slot editor's color options row); without one the page is the bare picker.
 */
class ColorPickerPage : public OverlayBase {
  public:
    bool open(lv_obj_t* parent_screen, uint32_t initial_rgb, const ColorPickerConfig& config,
              std::function<void(uint32_t rgb)> on_change, std::function<void()> on_close,
              std::string host_controls = {}, std::function<void(uint32_t rgb)> on_confirm = {});
    /// The Confirm button was tapped: report the color, then leave the page.
    void confirm();

    ColorPickerView& view() {
        return view_;
    }

    const char* get_name() const override {
        return "Color Picker";
    }
    const char* xml_component() const override {
        return "color_picker_page";
    }
    bool destroy_on_close() const override {
        return true;
    }
    /// before_show() builds the picker and the host's controls into the tree for
    /// each open, so a kept tree would hold the last open's copies too.
    bool keep_tree_when_closed() const override {
        return false;
    }
    HELIX_KIND_TAG(ColorPickerPage)

  protected:
    void before_show() override;
    void on_dismissed() override;
    void on_ui_destroyed() override;

  private:
    ColorPickerView view_;
    ColorPickerConfig config_;
    uint32_t initial_ = 0;
    /// Set by the first Confirm; a tap during the slide-out is ignored.
    bool closing_ = false;
    std::function<void(uint32_t)> on_change_;
    std::function<void()> on_close_;
    std::function<void(uint32_t)> on_confirm_;
    std::string host_controls_;
};

ColorPickerPage& get_color_picker_page();

/**
 * The color page for a host whose pick has a consequence (a spool's color, a unit's
 * colors, the LED): Confirm in the header keeps the pick, and Back drops it.
 *
 * Every change reaches the preview callback, so a host can show it live (the LED lights
 * it). Confirm reports the color through the color callback and, when remember_on_confirm
 * is set, adds it to the strip's recents. Back, and any close that is not Confirm,
 * reports the original color to the preview callback, so a live preview is undone.
 * The page is one shared overlay: a host opens one picker at a time.
 */
class ColorPickerPanel {
  public:
    using ColorCallback = std::function<void(uint32_t color_rgb, const std::string& color_name)>;

    ColorPickerPanel() = default;
    ~ColorPickerPanel();
    ColorPickerPanel(const ColorPickerPanel&) = delete;
    ColorPickerPanel& operator=(const ColorPickerPanel&) = delete;

    /// The palette and strip to show; set before show_with_color().
    void set_config(const ColorPickerConfig& config) {
        config_ = config;
    }
    /// Confirm adds the color to the strip's recents (the LED's commit point).
    /// Filament hosts commit on their own Save and leave this off.
    void set_remember_on_confirm(bool remember) {
        remember_on_confirm_ = remember;
    }
    void set_color_callback(ColorCallback callback) {
        color_callback_ = std::move(callback);
    }
    void set_preview_callback(std::function<void(uint32_t rgb)> callback) {
        preview_callback_ = std::move(callback);
    }
    /// Fires when Back puts the original back after a pick previewed: what the
    /// preview stopped can start again here.
    void set_restore_callback(std::function<void()> callback) {
        restore_callback_ = std::move(callback);
    }
    /// Fires on every close, after the color or preview callback.
    void set_dismiss_callback(std::function<void()> callback) {
        dismiss_callback_ = std::move(callback);
    }

    bool show_with_color(lv_obj_t* parent, uint32_t initial_rgb);
    [[nodiscard]] bool is_visible() const;
    /// Close the page without keeping the pick.
    void hide();

    /// The picker inside, while shown (tests drive it).
    ColorPickerView& view() {
        return get_color_picker_page().view();
    }

  private:
    struct Session;

    ColorPickerConfig config_;
    bool remember_on_confirm_ = false;
    ColorCallback color_callback_;
    std::function<void(uint32_t)> preview_callback_;
    std::function<void()> restore_callback_;
    std::function<void()> dismiss_callback_;
    std::shared_ptr<Session> session_;
};

} // namespace helix::ui
