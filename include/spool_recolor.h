// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// A spool's color in Spoolman belongs to its filament, which other spools may share, while
// the color's name is an extra field tools put on either. These writes keep both true.

#include "i_moonraker_sub_apis.h"

#include <string>

#include "hv/json.hpp"

namespace helix::spoolman {

using RecolorDone = ISpoolmanAPI::SuccessCallback;
using RecolorFail = ISpoolmanAPI::ErrorCallback;

/// The words for a color as Spoolman holds it, empty for a multi-color filament or no color.
std::string color_words(const std::string& color_hex, const std::string& multi_color_hexes);

/// PATCH spool @p spool_id with @p patch, and with the color name its extra fields hold set to
/// @p color_words when its color went by other words. A spool that cannot be read, or whose
/// name field refuses the new words, still gets @p patch.
void patch_recolored_spool(ISpoolmanAPI& api, int spool_id, const nlohmann::json& patch,
                           const std::string& color_words, RecolorDone on_success,
                           RecolorFail on_error);

/// Give spool @p spool_id alone the color in @p color_patch (color_hex, multi_color_hexes,
/// multi_color_direction; null clears one), and @p spool_patch with it. A filament no other
/// spool uses changes in place. A shared one is left as it is: the spool moves to the
/// vendor's filament that is the same in the new color, or to a copy made for it.
void recolor_spool(ISpoolmanAPI& api, int spool_id, const nlohmann::json& spool_patch,
                   const nlohmann::json& color_patch, RecolorDone on_success, RecolorFail on_error);

} // namespace helix::spoolman
