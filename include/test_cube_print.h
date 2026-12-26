// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The HelixScreen test cube as a shipped toolpath: assets/test_cube/ has one per nozzle and
// the picture for the print file (scripts/gen_test_cube_toolpaths.py). toolpath_print.h
// makes the print file.

#include "toolpath_print.h"

#include <optional>
#include <string>

namespace helix::test_cube {

inline constexpr int kSizeMm = 25;

inline constexpr toolpath::Model kModel{"test-cube",
                                        "Test Cube",
                                        "test_cube",
                                        0.0,
                                        {{{0.2f, "02"}, {0.4f, "04"}, {0.6f, "06"}, {0.8f, "08"}}}};

/// The thumbnail comment block that heads the print file.
inline constexpr const char* kThumbnailAsset = "assets/test_cube/thumbnail.gcode.gz";

/// The name the file is uploaded and printed under. An ordinary print: is_tuner_print()
/// does not count it, so its end shows the usual completion message.
inline constexpr const char* kUploadFilename = "helix_test_cube.gcode";

/// Where the cube's STL is, for whoever slices it with their own profile. No scheme: it is
/// shown to be typed.
inline constexpr const char* kModelLink =
    "github.com/prestonbrown/helixscreen/blob/main/docs/images/user/test-cube.stl";

/// The toolpath for this nozzle, as a path under the data root (pass it to
/// helix::asset_path()); nullopt when none ships for it.
[[nodiscard]] inline std::optional<std::string> toolpath_asset(float nozzle_mm) {
    const auto* nozzle = toolpath::nozzle_for(kModel, nozzle_mm);
    return nozzle
               ? std::optional("assets/test_cube/cube_n" + std::string(nozzle->tag) + ".gcode.gz")
               : std::nullopt;
}

} // namespace helix::test_cube
