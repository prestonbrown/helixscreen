// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "lvgl/lvgl.h"

#include <cstdint>
#include <string>
#include <vector>

namespace helix::ui {

/**
 * @brief What a user did inside a view that rebuilding it from XML does not bring back
 *
 * Scroll offsets, the text in each field and the control key focus returns to.
 * Captured from a view's tree before a rebuild and applied to the replacement,
 * matched by widget name. A name used more than once in either tree is skipped:
 * it cannot say which of its widgets was scrolled or typed in.
 *
 * @threading Main thread only
 */
class ViewStateCarry {
  public:
    /// Reads @p root's tree. A null root captures nothing.
    [[nodiscard]] static ViewStateCarry capture(lv_obj_t* root);

    /// Applies what was captured to the widgets of the same name under @p root.
    void restore(lv_obj_t* root) const;

  private:
    struct Scroll {
        std::string name;
        int32_t x;
        int32_t y;
    };
    struct Text {
        std::string name;
        std::string text;
    };

    std::vector<Scroll> scrolls_;
    std::vector<Text> texts_;
    std::string focus_;
};

} // namespace helix::ui
