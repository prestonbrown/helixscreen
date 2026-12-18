// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// How the Printer State home widget draws its dot and word in a box. Pure: the widget
// measures, this decides.

namespace helix {

/// Measured pixel inputs, all for the content box (the tile less its padding).
struct PrinterStateInput {
    int content_w = 0;
    int content_h = 0;
    /// The status dot's diameter.
    int dot_d = 0;
    /// Flex gap between the dot and the word.
    int gap = 0;
    /// The word the current state shows, in the font it renders in.
    int word_w = 0;
    /// One line of that font.
    int line_h = 0;
};

struct PrinterStateVerdict {
    /// The word fits beside the dot; otherwise the dot shows alone.
    bool show_word = false;
    /// The dot fits. What fits_at() reports.
    bool fits = false;
};

inline PrinterStateVerdict decide_printer_state_layout(const PrinterStateInput& in) {
    PrinterStateVerdict v;
    v.fits = in.dot_d > 0 && in.content_w >= in.dot_d && in.content_h >= in.dot_d;
    v.show_word = v.fits && in.line_h > 0 && in.content_h >= in.line_h &&
                  in.content_w >= in.dot_d + in.gap + in.word_w;
    return v;
}

} // namespace helix
