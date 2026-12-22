// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace helix::ui {

/// Register `<rotation_distance_sketch bind_stage= bind_mark= bind_fed= bind_readout= bind_asked=
/// bind_target=>`: the
/// marked filament going into a PTFE tube, with a caliper from the tube's rim to the mark
/// while the user measures and the strand moving while the printer extrudes. `bind_stage` is
/// rotation_distance::Stage; `bind_mark` (0 for none yet) and `bind_fed` are tenths of a mm;
/// `bind_readout` is what the caliper shows. On the result `bind_asked` (tenths of a mm) and
/// `bind_target` (its label) place the line where the mark should have stopped. Size it from XML;
/// the drawing scales to fit.
void register_rotation_distance_sketch_widget();

} // namespace helix::ui
