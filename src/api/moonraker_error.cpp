// SPDX-License-Identifier: GPL-3.0-or-later
#include "moonraker_error.h"

#include "lvgl.h"

// Out of line so moonraker_error.h stays free of LVGL: the ESP32 network
// component includes it without an lv_conf.h.
std::string MoonrakerError::localized_message() const {
    const char* tag = display_tag();
    return tag ? helix::fill_placeholders(lv_tr(tag), message_args) : message;
}
