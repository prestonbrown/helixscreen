// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace helix::ui {

/// Register `<tip_shape_sketch shape="0..3">` (the end of an unloaded strand: clean
/// taper, long hair, fat and ribbed, blob) and `<hotend_side_view bind_*=...>` (a
/// hotend to scale with the band its tip's cooling strokes run in). Size both from
/// XML; the drawings scale to fit.
void register_tip_forming_sketch_widgets();

} // namespace helix::ui
