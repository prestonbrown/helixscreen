// tests/test_helpers/print_select_detail_callbacks.h
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The print_file_detail.xml event callbacks, for a test that creates the detail
// view without PrintSelectPanel.
#pragma once

#include "ui_callback_helpers.h"

#include "lvgl.h"

namespace helix::test {

inline void detail_noop_cb(lv_event_t* /*e*/) {}

/// No-op stand-ins for the callbacks PrintSelectPanel's init_subjects registers.
/// The XML references them at create() time; the handlers themselves do not
/// matter to a test of the view's subjects.
inline void register_detail_callbacks() {
    ::register_xml_callbacks({
        {"on_print_select_detail_backdrop", detail_noop_cb},
        {"on_print_select_print_button", detail_noop_cb},
        {"on_print_select_delete_button", detail_noop_cb},
        {"on_print_select_more_button", detail_noop_cb},
        {"on_print_detail_back_clicked", detail_noop_cb},
        {"on_toggle_sliced_colors", detail_noop_cb},
        {"on_print_select_detail_objects", detail_noop_cb},
    });
}

} // namespace helix::test
