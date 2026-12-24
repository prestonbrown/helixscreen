// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace helix::ui {

/// Register `<skew_ring_sketch bind_mm= bind_direction= bind_side=>`: the skew ring seen
/// from above, front at the bottom, with its tabs, letters and dots, and a caliper across
/// the spot being measured. `bind_mm` is the ring's outside size; `bind_direction` is
/// skew_ring::Direction, or -1 for no caliper; `bind_side` is skew_ring::Side. Size it
/// from XML; the drawing scales to fit.
void register_skew_ring_sketch_widget();

} // namespace helix::ui
