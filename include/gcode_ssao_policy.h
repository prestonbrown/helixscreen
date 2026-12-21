// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstring>

namespace helix::gcode_viewer {

/// Why enhanced shading (SSAO) ended up on or off. Drives the startup log line.
enum class SsaoReason {
    DefaultOn,    ///< No override
    EnvForcedOn,  ///< HELIX_SSAO=1
    EnvForcedOff, ///< HELIX_SSAO=0
};

/// Outcome of the SSAO decision.
struct SsaoDecision {
    bool enabled;
    SsaoReason reason;
};

/**
 * @brief Whether the 2D renderer should antialias its strokes.
 *
 * On by default on every device tier. Without it a stroke snaps to whole
 * pixels, and on a small preview, where an extrusion is 1.3 px wide or less,
 * neighboring infill lines leave a gap or double up every few lines and a
 * solid fill reads as a dotted moire. Antialiasing draws each stroke at its
 * exact fractional width instead.
 *
 * What it costs is rasterization time, paid once per cache build and spread
 * across frames by the renderer's per-frame batch budget, never per frame.
 * Rendering a 4-color test pie (11,712 segments, 1.27 px lines) takes about
 * 5x the instructions of the aliased path: 29M against 5.6M.
 *
 * HELIX_SSAO=0 turns it off along with the outline, for comparison.
 */
inline bool decide_antialias_enabled(const char* ssao_env) {
    return !(ssao_env && std::strcmp(ssao_env, "0") == 0);
}

/**
 * @brief Decide whether the viewer starts with enhanced shading enabled.
 *
 * Pure function. Enhanced shading (the silhouette outline pass) is on by
 * default on every tier: it needs no full-canvas source copy, and costs about
 * 2ms per cache revalidation, measured on a real AD5M. It records 8 bytes per
 * pixel it darkens, one per edge pixel. An antialiased thin stroke is nearly all
 * edge, so a dense fine-line preview can log as much as the 4-byte-per-pixel
 * canvas itself. The hard bound is 1.6x the canvas: an edge pixel needs an
 * outside neighbor, and one outside pixel serves at most four, so at most 80%
 * of pixels are edges.
 *
 * HELIX_SSAO overrides it in either direction so the effect can be compared.
 * Any other value of the variable (including empty) is ignored: only the exact
 * strings "0" and "1" are honored.
 *
 * @param ssao_env Raw HELIX_SSAO value, or nullptr when unset.
 */
inline SsaoDecision decide_ssao_enabled(const char* ssao_env) {
    if (ssao_env && std::strcmp(ssao_env, "0") == 0) {
        return SsaoDecision{false, SsaoReason::EnvForcedOff};
    }
    if (ssao_env && std::strcmp(ssao_env, "1") == 0) {
        return SsaoDecision{true, SsaoReason::EnvForcedOn};
    }
    return SsaoDecision{true, SsaoReason::DefaultOn};
}

} // namespace helix::gcode_viewer
