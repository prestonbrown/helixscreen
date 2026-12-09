// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

namespace helix {
namespace gcode {

class GeometryBudgetManager {
  public:
    static constexpr size_t kMaxBudgetBytes = 256 * 1024 * 1024;
    static constexpr int kBudgetPercent = 25;
    static constexpr size_t kCriticalMemoryKb = 100 * 1024;

    struct BudgetConfig {
        int tier;
        int tube_sides;
        float simplification_tolerance;
        bool include_travels;
        size_t budget_bytes;
        /// True when the GPU triangle cap (not the byte budget) is what chose
        /// this tier: bytes alone allowed a finer one. Consumers may then spend
        /// the memory headroom on detail (finer tolerance, tighter merge angle).
        bool triangle_capped = false;
    };

    // Upper-ish triangles per raw gcode segment, calibrated on a Pi 3B with a
    // 3DBenchy (88,096 drawable segments, travels included at tier 1). Coarser
    // tiers' simplification only lowers the real count, so these estimates
    // safely gate the GPU triangle budget. A triangle here is what the GPU
    // draws: two per strip.
    static constexpr size_t kTrisPerSegN16 = 53;
    static constexpr size_t kTrisPerSegN8 = 25;
    static constexpr size_t kTrisPerSegN4 = 11;
    /// An outer-wall ribbon (GeometryBuilder::set_wall_ribbons): a wall strip and
    /// a tread strip, two triangles each, a segment, with no caps. Exact, not
    /// calibrated.
    static constexpr size_t kTrisPerSegRibbon = 4;

    // Triangles per drawable segment a build makes at each tier's own
    // simplification tolerance, over the 18 files in assets/test_gcodes/
    // (#2227). How far a coarse tolerance simplifies depends on the file, so
    // no per-segment rate predicts a build's cost: the fewest any file made
    // picks the finest tier worth building, and the build's real size decides
    // (settle_tier). The kTrisPerSeg* figures above gate the GPU instead.
    //   N16 at 0.01 mm: 39.8 to 59.6        N8 at 0.2 mm: 6.8 to 23.4
    //   N4 at 1.0 mm:   1.7 to 6.6          N4 at 2.0 mm: 1.5 to 6.0
    static constexpr size_t kMinTrisPerSegN16 = 39;
    static constexpr size_t kMinTrisPerSegN8 = 6;
    static constexpr size_t kMinTrisPerSegN4 = 1;

    /// The coarsest N4 rung's simplification tolerance.
    static constexpr float kAggressiveToleranceMm = 2.0f;

    // What one strip (one tube face, two triangles) costs while a build is
    // alive. The compact geometry (shared vertices, strip indices, per-strip
    // color and layer) measured 39 to 46 bytes per strip across tube sides
    // and files. The GPU copy is the strip expanded to six 12-byte
    // PackedVertex entries in a VBO, which on the boards this runs on is
    // system RAM too.
    // gcode_geometry_builder.cpp pins the GPU figure to PackedVertex.
    static constexpr size_t kGeometryBytesPerStrip = 46;
    static constexpr size_t kUploadBytesPerStrip = 72;
    static constexpr size_t kBytesPerTriangle = (kGeometryBytesPerStrip + kUploadBytesPerStrip) / 2;

    /// @p a times @p b, held at SIZE_MAX instead of wrapping: an absurd segment
    /// count must price as unaffordable, never as small.
    static constexpr size_t saturating_mul(size_t a, size_t b) {
        return (a != 0 && b > SIZE_MAX / a) ? SIZE_MAX : a * b;
    }

    /// Bytes a build of @p triangles costs: its compact geometry plus its GPU copy.
    static constexpr size_t bytes_for_triangles(size_t triangles) {
        return saturating_mul(triangles, kBytesPerTriangle);
    }

    /// Estimated bytes of a tier's whole build: the main geometry and, when its
    /// triangles exceed @p moving_mesh_triangles, the moving mesh the viewer
    /// builds beside it (at most that many triangles). 0 means no moving mesh.
    static size_t estimate_build_bytes(size_t est_triangles, size_t moving_mesh_triangles) {
        const size_t mesh = (moving_mesh_triangles > 0 && est_triangles > moving_mesh_triangles)
                                ? moving_mesh_triangles
                                : 0;
        const size_t total = est_triangles > SIZE_MAX - mesh ? SIZE_MAX : est_triangles + mesh;
        return bytes_for_triangles(total);
    }

    size_t calculate_budget(size_t available_kb) const;
    size_t read_system_available_kb() const;
    bool is_system_memory_critical() const;

    // Kernel driver name backing the first DRM render node under /sys/class/drm
    // (drm_render_driver_name_at()); "" on any failure.
    std::string read_render_driver_name() const;

    // The finest tier worth building: each tier's lightest-file byte estimate
    // gates against @p budget_bytes and, when @p max_triangles is nonzero, its
    // triangle estimate against it too. A tier skipped for triangles falls
    // through to the next; 0 disables the triangle check entirely.
    // @p moving_mesh_triangles is the moving-mesh budget the viewer will build
    // to (estimate_build_bytes); 0 for none. The tier a file draws at is
    // settle_tier()'s answer, from real builds.
    BudgetConfig select_tier(size_t segment_count, size_t budget_bytes, size_t max_triangles = 0,
                             size_t moving_mesh_triangles = 0) const;

    /// The next coarser rung of the ladder: N16, N8, N4 at 1.0 mm (0.01 mm
    /// when triangle-capped), N4 at 2.0 mm, then tier 4 (no 3D).
    static BudgetConfig next_tier(const BudgetConfig& config);

    /// What one build at a rung really came to.
    struct RungBuild {
        size_t bytes = 0;      ///< Its compact geometry plus its GPU copy
        size_t triangles = 0;  ///< Triangles the GPU will draw
        bool exceeded = false; ///< The builder's in-build check stopped it
        bool cancelled = false;
    };

    /// Whether a build of @p bytes and @p triangles fits @p budget_bytes with
    /// the moving mesh it brings: one is built, at up to
    /// @p moving_mesh_triangles, whenever the build has more triangles.
    static bool build_fits(size_t bytes, size_t triangles, size_t moving_mesh_triangles,
                           size_t budget_bytes);

    /// Build rung by rung from @p start, through @p build, until one's real
    /// cost fits its budget (build_fits). Returns that rung, or tier 4 when
    /// none does or a build is cancelled. A tier is never kept on an estimate:
    /// only a build that fits ends the walk.
    BudgetConfig settle_tier(BudgetConfig start, size_t moving_mesh_triangles,
                             const std::function<RungBuild(const BudgetConfig&)>& build) const;

    enum class BudgetAction { CONTINUE, DEGRADE, ABORT };

    static constexpr float kBudgetThreshold = 0.9f;
    static constexpr size_t kCheckIntervalSegments = 5000;
    static constexpr size_t kSystemCheckIntervalSegments = 20000;

    BudgetAction check_budget(size_t current_usage_bytes, size_t budget_bytes,
                              int current_tier) const;
};

} // namespace gcode
} // namespace helix
