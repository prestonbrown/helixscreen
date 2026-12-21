// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>

typedef struct _lv_display_t lv_display_t;

namespace helix::ui {

/// Running totals of the UI work that makes a screen slow to open, counted since the
/// process started. Counts, not times: the same open does the same work on every machine,
/// so a regression shows on the desktop mock before it shows on a slow device.
struct UiWorkSample {
    /// Widgets LVGL constructed. Every object passes the theme's apply callback once.
    uint32_t widgets_created = 0;
    /// lv_obj_update_layout() calls made outside a display refresh: code that needed a
    /// size before the next frame and forced the layout pass to get it.
    uint32_t forced_layouts = 0;
    /// Display refreshes started.
    uint32_t refreshes = 0;
    /// Widgets alive on the display when the sample was taken (screens and layers).
    uint32_t live_widgets = 0;
    /// Image files decoded. With LVGL's image cache off, every draw of an image decodes
    /// it again, once per strip when it sits in a masked or transformed layer.
    uint32_t image_decodes = 0;
    /// Decodes of a file already decoded since the previous full sample.
    uint32_t repeat_image_decodes = 0;
};

/// The work done between two samples.
struct UiWork {
    uint32_t widgets_created = 0;
    /// Widgets that existed at the first sample or were created since, and are gone at
    /// the second: built and thrown away, such as a list built once to measure it and
    /// again to fit.
    uint32_t widgets_deleted = 0;
    uint32_t forced_layouts = 0;
    /// Display refreshes drawn synchronously, inside the code that builds a screen.
    uint32_t sync_refreshes = 0;
    uint32_t image_decodes = 0;
    /// Decodes of an image file this window had already decoded.
    uint32_t repeat_image_decodes = 0;
};

/// Pure. Counters only grow; a later sample with a smaller total reads as no work.
UiWork ui_work_between(const UiWorkSample& from, const UiWorkSample& to);

/// Called by the theme's apply callback, once per constructed widget.
void note_widget_created();

/// Totals now, with the live widgets on `display` counted (a walk of its trees). Hooks
/// the display's layout and refresh events and the image decoders first, and starts a
/// new window for repeat decodes. Main thread only.
UiWorkSample sample_ui_work(lv_display_t* display);

/// Totals now, without the walk: live_widgets reads 0.
UiWorkSample sample_ui_work_counters();

} // namespace helix::ui
