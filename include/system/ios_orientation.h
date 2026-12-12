// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace helix {

#ifdef HELIX_PLATFORM_IOS
/// Allow @p sdl_orientations (SDL_HINT_ORIENTATIONS words) from now on. UIKit
/// re-reads the allowed set at once and turns the screen if the orientation it
/// shows has been taken away. Main thread only. Defined in ios/ios_orientation.mm.
void ios_set_orientations(const char* sdl_orientations);
#endif

} // namespace helix
