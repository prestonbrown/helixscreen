// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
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

    // Triangles per drawable segment a build makes at each tier's own
    // simplification tolerance: the most any of the 18 files in
    // assets/test_gcodes/ made (#2227). These price a tier's bytes; the
    // kTrisPerSeg* figures above gate the GPU and are not the same question.
    //   N16 at 0.01 mm: 39.8 to 59.6        N8 at 0.2 or 0.01 mm: 6.8 to 27.8
    //   N4 at 1.0 mm:   1.7 to 6.6          N4 at 2.0 mm (aggressive): 1.5 to 6.0
    //   N4 at 0.01 mm (triangle-capped): 5.6 to 11.9
    static constexpr size_t kBuildTrisPerSegN16 = 60;
    static constexpr size_t kBuildTrisPerSegN8 = 28;
    static constexpr size_t kBuildTrisPerSegN4 = 7;
    static constexpr size_t kBuildTrisPerSegN4Aggressive = 6;
    static constexpr size_t kBuildTrisPerSegN4Fine = 12;

    // What one strip (one tube face, two triangles) costs while a build is
    // alive. The compact geometry (shared vertices, strip indices, per-strip
    // color and layer) measured 39 to 46 bytes per strip across tube sides
    // and files. The GPU copy is the strip expanded to six 12-byte
    // PackedVertex entries: the upload buffer the build prepares, then the VBO
    // it becomes, which on the boards this runs on is system RAM too.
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

    // Kernel driver name backing the first DRM render node in @p drm_class_dir
    // (basename of its device/driver symlink, e.g. "vc4-drm"); "" on any
    // failure. Static so tests can point it at a scratch sysfs tree.
    static std::string render_driver_name_at(const std::string& drm_class_dir);
    std::string read_render_driver_name() const;

    // Tier selection gates each tier's byte estimate against @p budget_bytes
    // and, when @p max_triangles is nonzero, its triangle estimate against it
    // too. A tier skipped for triangles falls through to the next; 0 disables
    // the triangle check entirely. @p moving_mesh_triangles is the moving-mesh
    // budget the viewer will build to (estimate_build_bytes); 0 for none.
    BudgetConfig select_tier(size_t segment_count, size_t budget_bytes, size_t max_triangles = 0,
                             size_t moving_mesh_triangles = 0) const;

    enum class BudgetAction { CONTINUE, DEGRADE, ABORT };

    static constexpr float kBudgetThreshold = 0.9f;
    static constexpr size_t kCheckIntervalSegments = 5000;
    static constexpr size_t kSystemCheckIntervalSegments = 20000;

    BudgetAction check_budget(size_t current_usage_bytes, size_t budget_bytes,
                              int current_tier) const;
};

} // namespace gcode
} // namespace helix
