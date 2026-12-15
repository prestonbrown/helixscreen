// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "lvgl/lvgl.h"
#include "lvgl/lvgl_private.h"

namespace helix::test {

/// Installs an LVGL print callback while alive and puts back the one it replaced,
/// so a failed REQUIRE inside the scope cannot leave it installed for later cases.
class ScopedLvglPrintCb {
  public:
    explicit ScopedLvglPrintCb(lv_log_print_g_cb_t cb)
        : previous_(LV_GLOBAL_DEFAULT()->custom_log_print_cb) {
        lv_log_register_print_cb(cb);
    }
    ~ScopedLvglPrintCb() {
        lv_log_register_print_cb(previous_);
    }
    ScopedLvglPrintCb(const ScopedLvglPrintCb&) = delete;
    ScopedLvglPrintCb& operator=(const ScopedLvglPrintCb&) = delete;

  private:
    lv_log_print_g_cb_t previous_;
};

} // namespace helix::test
