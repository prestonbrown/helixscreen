// SPDX-License-Identifier: GPL-3.0-or-later

#include "geometry_budget_manager.h"

#include "memory_utils.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <filesystem>

namespace helix {
namespace gcode {

size_t GeometryBudgetManager::calculate_budget(size_t available_kb) const {
    if (available_kb == 0)
        return 0;
    size_t budget = (available_kb * 1024) / (100 / kBudgetPercent);
    return std::min(budget, kMaxBudgetBytes);
}

size_t GeometryBudgetManager::read_system_available_kb() const {
    return get_system_memory_info().available_kb;
}

bool GeometryBudgetManager::is_system_memory_critical() const {
    return read_system_available_kb() < kCriticalMemoryKb;
}

std::string GeometryBudgetManager::render_driver_name_at(const std::string& drm_class_dir) {
    std::error_code ec;
    for (std::filesystem::directory_iterator it(drm_class_dir, ec), end; it != end && !ec;
         it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (name.rfind("renderD", 0) != 0) {
            continue;
        }
        auto driver = std::filesystem::read_symlink(it->path() / "device" / "driver", ec);
        if (ec) {
            return "";
        }
        return driver.filename().string();
    }
    return "";
}

std::string GeometryBudgetManager::read_render_driver_name() const {
    return render_driver_name_at("/sys/class/drm");
}

GeometryBudgetManager::BudgetConfig
GeometryBudgetManager::select_tier(size_t segment_count, size_t budget_bytes, size_t max_triangles,
                                   size_t moving_mesh_triangles) const {
    if (budget_bytes == 0) {
        spdlog::info("[GeometryBudget] Zero budget — thumbnail only (tier 5)");
        return {.tier = 5,
                .tube_sides = 0,
                .simplification_tolerance = 0.0f,
                .include_travels = false,
                .budget_bytes = 0};
    }
    if (segment_count == 0) {
        return {.tier = 1,
                .tube_sides = 16,
                .simplification_tolerance = 0.01f,
                .include_travels = true,
                .budget_bytes = budget_bytes};
    }

    size_t tris_n16 = saturating_mul(segment_count, kTrisPerSegN16);
    size_t tris_n8 = saturating_mul(segment_count, kTrisPerSegN8);
    size_t tris_n4 = saturating_mul(segment_count, kTrisPerSegN4);
    auto build_bytes = [&](size_t tris_per_seg) {
        return estimate_build_bytes(saturating_mul(segment_count, tris_per_seg),
                                    moving_mesh_triangles);
    };
    size_t est_n16 = build_bytes(kMinTrisPerSegN16);
    size_t est_n8 = build_bytes(kMinTrisPerSegN8);
    size_t est_n4 = build_bytes(kMinTrisPerSegN4);

    // A tier qualifies only when both the byte estimate and (when a GPU
    // triangle budget is set) the triangle estimate fit; a tier the triangle
    // cap excluded is noted once in the tier that ends up chosen. The flag is
    // only ever set by a tier FINER than the one chosen (coarser tiers are
    // never tested past the chosen one, and a tier failing its own triangle
    // test is not chosen), so at a return site it means exactly "bytes alone
    // would have allowed a finer tier". The coarse tolerances exist to save
    // bytes; the cap is what bound the build, so they are spending detail
    // nothing asked them to save. The triangle estimates were calibrated at
    // 0.01 mm, so that is the tolerance a capped build uses.
    bool tris_excluded_a_tier = false;
    auto tris_fit = [&](size_t est_tris) {
        if (max_triangles == 0 || est_tris <= max_triangles) {
            return true;
        }
        tris_excluded_a_tier = true;
        return false;
    };
    auto tris_note = [&](size_t est_tris) -> std::string {
        if (!tris_excluded_a_tier) {
            return "";
        }
        return fmt::format(", est {}k tris / {}k cap", est_tris / 1000, max_triangles / 1000);
    };

    if (est_n16 < budget_bytes && tris_fit(tris_n16)) {
        spdlog::info("[GeometryBudget] Tier 1 (full): est {}MB / {}MB budget{}",
                     est_n16 / (1024 * 1024), budget_bytes / (1024 * 1024), tris_note(tris_n16));
        return {.tier = 1,
                .tube_sides = 16,
                .simplification_tolerance = 0.01f,
                .include_travels = true,
                .budget_bytes = budget_bytes};
    }
    if (est_n8 < budget_bytes && tris_fit(tris_n8)) {
        spdlog::info("[GeometryBudget] Tier 2 (medium): est {}MB / {}MB budget{}",
                     est_n8 / (1024 * 1024), budget_bytes / (1024 * 1024), tris_note(tris_n8));
        return {.tier = 2,
                .tube_sides = 8,
                .simplification_tolerance = tris_excluded_a_tier ? 0.01f : 0.2f,
                .include_travels = true,
                .budget_bytes = budget_bytes,
                .triangle_capped = tris_excluded_a_tier};
    }
    if (est_n4 < budget_bytes && tris_fit(tris_n4)) {
        spdlog::info("[GeometryBudget] Tier 3 (low): est {}MB / {}MB budget{}",
                     est_n4 / (1024 * 1024), budget_bytes / (1024 * 1024), tris_note(tris_n4));
        return {.tier = 3,
                .tube_sides = 4,
                .simplification_tolerance = tris_excluded_a_tier ? 0.01f : 1.0f,
                .include_travels = false,
                .budget_bytes = budget_bytes,
                .triangle_capped = tris_excluded_a_tier};
    }
    spdlog::info("[GeometryBudget] Tier 4 (2D fallback): est {}MB exceeds {}MB budget{}",
                 est_n4 / (1024 * 1024), budget_bytes / (1024 * 1024), tris_note(tris_n4));
    // Capped here means the bytes fit tier 3 and only the triangle cap refused
    // it, so a coarser 3D build (a banded still) is still affordable.
    return {.tier = 4,
            .tube_sides = 0,
            .simplification_tolerance = 0.0f,
            .include_travels = false,
            .budget_bytes = budget_bytes,
            .triangle_capped = tris_excluded_a_tier && est_n4 < budget_bytes};
}

namespace {
/// @p config's budget with no 3D build: the 2D fallback.
GeometryBudgetManager::BudgetConfig no_3d(GeometryBudgetManager::BudgetConfig config) {
    config.tier = 4;
    config.tube_sides = 0;
    config.simplification_tolerance = 0.0f;
    config.include_travels = false;
    config.triangle_capped = false;
    return config;
}
} // namespace

GeometryBudgetManager::BudgetConfig GeometryBudgetManager::next_tier(const BudgetConfig& config) {
    BudgetConfig next = config;
    switch (config.tier) {
    case 1:
        next.tier = 2;
        next.tube_sides = 8;
        next.simplification_tolerance = 0.2f;
        return next;
    case 2:
        next.tier = 3;
        next.tube_sides = 4;
        next.simplification_tolerance = config.triangle_capped ? 0.01f : 1.0f;
        next.include_travels = false;
        return next;
    case 3:
        if (config.simplification_tolerance < kAggressiveToleranceMm) {
            next.simplification_tolerance = kAggressiveToleranceMm;
            next.triangle_capped = false;
            return next;
        }
        break;
    default:
        break;
    }
    return no_3d(config);
}

bool GeometryBudgetManager::build_fits(size_t bytes, size_t triangles, size_t moving_mesh_triangles,
                                       size_t budget_bytes) {
    const size_t mesh = (moving_mesh_triangles > 0 && triangles > moving_mesh_triangles)
                            ? bytes_for_triangles(moving_mesh_triangles)
                            : 0;
    return bytes <= budget_bytes && mesh <= budget_bytes - bytes;
}

GeometryBudgetManager::BudgetConfig GeometryBudgetManager::settle_tier(
    BudgetConfig start, size_t moving_mesh_triangles,
    const std::function<RungBuild(const BudgetConfig&)>& build) const {
    BudgetConfig config = start;
    while (config.tier <= 3) {
        const RungBuild built = build(config);
        if (built.cancelled) {
            return no_3d(config);
        }
        if (!built.exceeded &&
            build_fits(built.bytes, built.triangles, moving_mesh_triangles, config.budget_bytes)) {
            spdlog::info("[GeometryBudget] Tier {} N{} at {:.2f}mm fits: {}MB / {}MB budget",
                         config.tier, config.tube_sides, config.simplification_tolerance,
                         built.bytes / (1024 * 1024), config.budget_bytes / (1024 * 1024));
            return config;
        }
        spdlog::info("[GeometryBudget] Tier {} N{} at {:.2f}mm does not fit: {}MB{} / {}MB "
                     "budget, trying the next tier",
                     config.tier, config.tube_sides, config.simplification_tolerance,
                     built.bytes / (1024 * 1024), built.exceeded ? " and over the build limit" : "",
                     config.budget_bytes / (1024 * 1024));
        config = next_tier(config);
    }
    return config;
}

GeometryBudgetManager::BudgetAction GeometryBudgetManager::check_budget(size_t current_usage_bytes,
                                                                        size_t budget_bytes,
                                                                        int current_tier) const {
    if (budget_bytes == 0)
        return BudgetAction::ABORT;

    float usage_ratio = static_cast<float>(current_usage_bytes) / budget_bytes;
    if (usage_ratio < kBudgetThreshold)
        return BudgetAction::CONTINUE;

    if (current_tier < 3) {
        spdlog::warn("[GeometryBudget] {}MB / {}MB ({:.0f}%) — degrading from tier {}",
                     current_usage_bytes / (1024 * 1024), budget_bytes / (1024 * 1024),
                     usage_ratio * 100, current_tier);
        return BudgetAction::DEGRADE;
    }

    spdlog::warn("[GeometryBudget] {}MB / {}MB ({:.0f}%) — aborting (already at tier 3)",
                 current_usage_bytes / (1024 * 1024), budget_bytes / (1024 * 1024),
                 usage_ratio * 100);
    return BudgetAction::ABORT;
}

} // namespace gcode
} // namespace helix
