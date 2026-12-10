// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The gcode viewer's file loading: the streaming and full-load paths, the
// background parse/geometry build, and the on-demand 3D build. One loader thread
// per viewer (GCodeViewerState::start_build); it touches only the state's atomics
// and data it allocated, never LVGL or the renderers. Results return through
// queue_update, guarded by the load generation.

#if HELIX_HAS_GCODE_VIEWER

#include "ui_gcode_viewer.h"
#include "ui_toast_manager.h"
#include "ui_utils.h"

#include "app_globals.h"
#include "color_utils.h"
#include "core/file_io.h"
#include "core/static_subject_registry.h"
#include "core/timer_guard.h"
#include "core/update_queue.h"
#include "gcode_color_metadata.h"
#include "gcode_gl_fallback.h"
#include "gcode_parser.h"
#include "gcode_pause_scan.h"
#include "gcode_preview_cache.h"
#include "gcode_preview_cost.h"
#include "gcode_preview_gate.h"
#include "gcode_preview_setup.h"
#include "gcode_render_schedule.h"
#include "gcode_streaming_config.h"
#include "gcode_streaming_controller.h"
#include "gcode_temp_reclaim.h"
#include "gcode_viewer_state.h"
#include "geometry_budget_manager.h"
#include "lvgl.h"
#include "memory_utils.h"
#include "print_status_preview_decision.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "system/crash_handler.h"
#include "system/telemetry_manager.h"

#include <spdlog/spdlog.h>

#include <cerrno>
#include <cstring>

using namespace helix;
using namespace helix::gcode_viewer;

// Lines parsed between cancellation polls in the background load. Small enough
// that cancel_build()'s join returns promptly, large enough that the atomic load
// is noise next to parsing that many lines.
constexpr size_t kCancelPollLines = 2048;

#ifdef ENABLE_3D_RENDERER
/// Hand freshly built geometry for st->gcode_file to the 3D renderer. The
/// renderer writes per-tool overrides into a mesh's palette, so the AMS colors
/// the viewer holds have to be written into each new mesh.
static void install_3d_geometry(gcode_viewer_state_t* st,
                                std::unique_ptr<helix::gcode::RibbonGeometry> geometry) {
    st->renderer_->set_prebuilt_geometry(std::move(geometry), st->gcode_file->filename);
    st->applied_3d.tool_colors.clear();
    apply_view_options(st);
}
#endif

/// The 2D renderer's default extrusion color as 0xRRGGBB. Reads the theme, so
/// call it on the main thread and hand the value to the build thread.
static uint32_t default_3d_extrusion_rgb() {
    return lv_color_to_int(helix::gcode::GCodeLayerRenderer::default_extrusion_color());
}

/// The rate a 3D build plans with: what this run's renderer measured, kept per
/// board through record_render_rate(), or the rate stored for this board while
/// nothing has drawn yet this run. Main thread.
static float planning_render_rate() {
    const float measured = helix::gcode::render_schedule::last_measured_rate().load();
    if (measured > 0.0f) {
        helix::ui::record_render_rate(measured);
        return measured;
    }
    return static_cast<float>(helix::ui::learned_render_rate());
}

#ifdef ENABLE_3D_RENDERER
/// Segments a banded build keeps: shells are strided by the band depth;
/// surfaces (skins, and the whole first layer so the model keeps its bottom)
/// are kept on every layer when they fit. Counted the way GeometryBuilder
/// selects them, so plan_bands() sizes the band the builder will make.
namespace helix {
struct BandSegmentCounts {
    size_t shell = 0;
    size_t surface = 0;
    size_t ribbon = 0; ///< of the shell, outer walls a still draws as wall ribbons
};
} // namespace helix

static BandSegmentCounts count_band_segments(const helix::gcode::ParsedGCodeFile& file) {
    BandSegmentCounts counts;
    const size_t first_layer = helix::gcode::first_print_layer(file);
    for (size_t li = first_layer; li < file.layers.size(); ++li) {
        for (const auto& seg : file.layers[li].segments) {
            if (!seg.is_extrusion || helix::gcode::is_auxiliary_geometry(seg.feature_type)) {
                continue;
            }
            if (helix::gcode::is_band_shell_feature(seg.feature_type)) {
                ++counts.shell;
                if (li != first_layer && helix::gcode::is_outer_wall(seg.feature_type)) {
                    ++counts.ribbon;
                }
            } else if (li == first_layer || helix::gcode::is_surface_feature(seg.feature_type)) {
                ++counts.surface;
            }
        }
    }
    return counts;
}

/// Build a 3D RibbonGeometry from a parsed gcode file using the memory budget
/// system. Returns nullptr if the budget tier forces 2D or the build exceeds
/// the budget. Shared between the initial async-load path and the on-demand
/// path that fires when the user switches to 3D mode after starting in 2D.
///
/// @p default_rgb colors every segment the file's tool palette does not cover.
/// Pass default_3d_extrusion_rgb(), resolved on the main thread.
static std::unique_ptr<helix::gcode::RibbonGeometry>
build_3d_geometry_in_budget(const helix::gcode::ParsedGCodeFile& file, const char* context_tag,
                            uint32_t default_rgb, float measured_rate,
                            const std::function<bool()>& should_cancel = {}) {
    helix::gcode::GeometryBudgetManager budget_mgr;
    size_t available_kb = budget_mgr.read_system_available_kb();
    size_t budget = budget_mgr.calculate_budget(available_kb);
    std::string render_driver = budget_mgr.read_render_driver_name();
    size_t max_tris = helix::gcode::build_triangle_cap(measured_rate, render_driver.c_str());
    // HELIX_GCODE_WALL_RIBBONS=0 keeps a capped still's walls tubes even where
    // the planner would pick ribbons, to compare the two.
    const char* ribbons_env = std::getenv("HELIX_GCODE_WALL_RIBBONS");
    const bool ribbons_allowed = !(ribbons_env && std::strcmp(ribbons_env, "0") == 0);
    // A pinned cap shows on a fast GPU what a slower board builds; it can only
    // lower the derived cap, never lift a GPU-hang guard.
    if (const char* pinned = std::getenv("HELIX_GCODE_TRI_CAP"); pinned && *pinned) {
        const size_t derived = max_tris;
        max_tris = helix::gcode::pinned_triangle_cap(derived, pinned);
        spdlog::info("[GCode Viewer] {}: HELIX_GCODE_TRI_CAP='{}' -> triangle cap {} (derived {})",
                     context_tag, pinned, max_tris, derived);
    }
    // Size the tier on what the builder will actually build. GeometryBuilder
    // drops auxiliary (purge / prime tower) segments, so estimating from
    // total_segments charged the budget for mass that never becomes geometry
    // and could downgrade tubes - or refuse 3D outright - on a tower-heavy
    // multi-color file.
    // The moving mesh is built beside the main geometry, so its budget is
    // charged to every tier that will need one.
    const size_t moving_budget =
        helix::gcode::render_schedule::moving_budget_triangles(measured_rate);
    auto budget_config =
        budget_mgr.select_tier(file.drawable_segments, budget, max_tris, moving_budget);

    spdlog::info(
        "[GCode Viewer] {}: {}MB available, {}MB budget, driver '{}' tri cap {}, {} drawable of "
        "{} segments -> tier {}",
        context_tag, available_kb / 1024, budget / (1024 * 1024), render_driver, max_tris,
        file.drawable_segments, file.total_segments, budget_config.tier);

    // A file the triangle cap alone pushed to 2D gets a banded still instead:
    // shells on every n-th layer, n layers tall, skins and the first layer whole.
    helix::gcode::render_schedule::BandPlan still_bands{1, true, false};
    bool wall_ribbons = false;
    auto banded_still_config = [](const helix::gcode::GeometryBudgetManager::BudgetConfig& from) {
        return helix::gcode::GeometryBudgetManager::BudgetConfig{.tier = 3,
                                                                 .tube_sides = 4,
                                                                 .simplification_tolerance = 0.01f,
                                                                 .include_travels = false,
                                                                 .budget_bytes = from.budget_bytes,
                                                                 .triangle_capped = true};
    };
    if (budget_config.tier == 4 && budget_config.triangle_capped) {
        const BandSegmentCounts counts = count_band_segments(file);
        const auto plan = helix::gcode::render_schedule::plan_capped_still(
            counts.shell, counts.surface, max_tris, file.layer_height_mm,
            ribbons_allowed ? counts.ribbon : 0);
        still_bands = plan.bands;
        wall_ribbons = plan.wall_ribbons;
        if (still_bands.exterior_only) {
            budget_config = banded_still_config(budget_config);
            spdlog::info("[GCode Viewer] {}: over the triangle cap, banded still with {}-layer "
                         "bands, {} walls",
                         context_tag, still_bands.band_layers, wall_ribbons ? "ribbon" : "tube");
        }
    }

    if (budget_config.tier > 3) {
        spdlog::info("[GCode Viewer] {}: tier {} — skipping 3D geometry build", context_tag,
                     budget_config.tier);
        return nullptr;
    }

    // Palette, width and layer height describe the file, so the moving mesh
    // builds with the same values as the main geometry.
    auto configure = [&file, default_rgb](helix::gcode::GeometryBuilder& b) {
        b.set_filament_rgb(default_rgb);
        if (!file.tool_color_palette.empty()) {
            b.set_tool_color_palette(file.tool_color_palette);
        }
        if (file.perimeter_extrusion_width_mm > 0.0f) {
            b.set_extrusion_width(file.perimeter_extrusion_width_mm);
        } else if (file.extrusion_width_mm > 0.0f) {
            b.set_extrusion_width(file.extrusion_width_mm);
        }
        b.set_layer_height(file.layer_height_mm);
    };

    // How far a file simplifies is only known by building it, so each rung is
    // built and kept only when its real size, with the moving mesh it brings,
    // fits the budget; otherwise the next coarser rung is tried.
    std::unique_ptr<helix::gcode::RibbonGeometry> geometry;
    auto build_rung = [&](const helix::gcode::GeometryBudgetManager::BudgetConfig& config) {
        geometry.reset();
        helix::gcode::GeometryBuilder builder;
        configure(builder);
        builder.set_budget_tube_sides(config.tube_sides);
        builder.set_budget_limit(config.budget_bytes);
        builder.set_band_layers(still_bands.band_layers, still_bands.surfaces_every_layer,
                                still_bands.exterior_only);
        // The wall shape plan_capped_still() costed the bands for.
        builder.set_wall_ribbons(wall_ribbons && still_bands.exterior_only);
        helix::gcode::SimplificationOptions opts{.tolerance_mm = config.simplification_tolerance,
                                                 .min_segment_length_mm = 0.05f,
                                                 .max_direction_change_deg =
                                                     config.triangle_capped ? 15.0f
                                                     : config.tier >= 3     ? 45.0f
                                                     : config.tier == 2     ? 30.0f
                                                                            : 15.0f};
        geometry = std::make_unique<helix::gcode::RibbonGeometry>(
            builder.build(file, opts, should_cancel));
        helix::gcode::GeometryBudgetManager::RungBuild built;
        built.cancelled = should_cancel && should_cancel();
        built.exceeded = builder.was_budget_exceeded();
        built.triangles = geometry->extrusion_triangle_count + geometry->travel_triangle_count;
        built.bytes = geometry->drawn_memory_usage();
        return built;
    };
    // The tier and band plans size the build from segment-count estimates; the
    // built triangle count is what the GPU will draw, so it is checked against
    // the cap (check_build_against_cap). A banded still over it rebuilds once
    // at the deeper band the overshoot asks for, and is 2D if it is still
    // over; a full build over it steps through the coarser tiers.
    const auto built_triangles = [&geometry] {
        return geometry->extrusion_triangle_count + geometry->travel_triangle_count;
    };
    const auto cancelled = [&should_cancel] { return should_cancel && should_cancel(); };
    budget_config = budget_mgr.settle_tier(budget_config, moving_budget, build_rung);
    bool over_cap = false;
    bool deepened = false;
    while (budget_config.tier <= 3 && !cancelled()) {
        using helix::gcode::render_schedule::CapStep;
        const auto check = helix::gcode::render_schedule::check_build_against_cap(
            built_triangles(), max_tris, still_bands.exterior_only, still_bands.band_layers,
            file.layer_height_mm);
        if (check.step == CapStep::Fits) {
            break;
        }
        spdlog::info("[GCode Viewer] {}: built {} triangles over the {} cap (tier {}, {}-layer "
                     "bands)",
                     context_tag, built_triangles(), max_tris, budget_config.tier,
                     still_bands.band_layers);
        if (check.step == CapStep::TwoD || (check.step == CapStep::DeeperBands && deepened)) {
            over_cap = true;
            break;
        }
        if (check.step == CapStep::DeeperBands) {
            deepened = true;
            still_bands.band_layers = check.band_layers;
            budget_config = budget_mgr.settle_tier(banded_still_config(budget_config),
                                                   moving_budget, build_rung);
        } else {
            budget_config = budget_mgr.settle_tier(
                helix::gcode::GeometryBudgetManager::next_tier(budget_config), moving_budget,
                build_rung);
            over_cap = budget_config.tier > 3;
        }
    }

    if (should_cancel && should_cancel()) {
        spdlog::info("[GCode Viewer] {}: build cancelled - discarding geometry", context_tag);
        return nullptr;
    }
    if (over_cap) {
        spdlog::info("[GCode Viewer] {}: built still over the triangle cap — falling back to 2D",
                     context_tag);
        return nullptr;
    }
    if (budget_config.tier > 3) {
        spdlog::warn("[GCode Viewer] {}: no tier fits the memory budget — falling back to 2D",
                     context_tag);
        return nullptr;
    }

    spdlog::info("[GCode Viewer] {}: built geometry: {} vertices, {} triangles (tier {})",
                 context_tag, geometry->vertices.size(),
                 geometry->extrusion_triangle_count + geometry->travel_triangle_count,
                 budget_config.tier);

    // Moving mesh: what a finger-down frame draws on a GPU too slow to draw the
    // whole model. It is sized to the rate an earlier 3D draw measured, so a
    // faster GPU gets a denser mesh, and one that draws the whole model in a
    // moving frame gets none. Before any measurement the seed rate stands in:
    // the weakest GPU class the app plans for.
    const size_t main_triangles =
        geometry->extrusion_triangle_count + geometry->travel_triangle_count;
    if (main_triangles > moving_budget) {
        const BandSegmentCounts counts = count_band_segments(file);
        if (counts.shell + counts.surface > 0) {
            const auto bands = helix::gcode::render_schedule::plan_bands(
                counts.shell, counts.surface, moving_budget);
            const int band_layers = bands.band_layers;
            helix::gcode::GeometryBuilder mesh_builder;
            configure(mesh_builder);
            mesh_builder.set_band_layers(band_layers, bands.surfaces_every_layer,
                                         bands.exterior_only);
            mesh_builder.set_budget_tube_sides(4);
            helix::gcode::SimplificationOptions mesh_opts{.tolerance_mm = 0.05f,
                                                          .min_segment_length_mm = 0.05f,
                                                          .max_direction_change_deg = 30.0f};
            auto mesh = std::make_unique<helix::gcode::RibbonGeometry>(
                mesh_builder.build(file, mesh_opts, should_cancel));
            const size_t mesh_triangles =
                mesh->extrusion_triangle_count + mesh->travel_triangle_count;
            if (should_cancel && should_cancel()) {
                spdlog::info("[GCode Viewer] {}: moving mesh cancelled", context_tag);
            } else if (mesh->strips.empty() || mesh_triangles == 0) {
                spdlog::info("[GCode Viewer] {}: moving mesh built empty, keeping stride fallback",
                             context_tag);
            } else if (geometry->drawn_memory_usage() + mesh->drawn_memory_usage() >
                       budget_config.budget_bytes) {
                spdlog::info("[GCode Viewer] {}: moving mesh of {}MB would take the build over "
                             "its budget, keeping stride fallback",
                             context_tag, mesh->drawn_memory_usage() / (1024 * 1024));
            } else {
                geometry->moving_mesh = std::move(mesh);
                spdlog::info("[GCode Viewer] Moving mesh: {}-layer bands, skins on {} layer, {} "
                             "triangles",
                             band_layers, bands.surfaces_every_layer ? "every" : "band",
                             mesh_triangles);
                spdlog::debug("[GCode Viewer] Moving mesh budget {} triangles at {:.0f} tris/ms{}",
                              moving_budget, measured_rate,
                              measured_rate > 0.0f ? "" : " (unmeasured, seed rate)");
            }
        }
    }

    // No GPU-format copy here: the renderer's worker expands each layer into
    // one reused buffer as it uploads, so the expanded mesh exists once, as VBOs.
    return geometry;
}
#endif

namespace helix::gcode_viewer {
namespace {

/// What a full load builds once its parse is done.
enum class LoadBuild {
    Build3D,    ///< the 3D mesh
    GpuGivenUp, ///< nothing: 3D was wanted, but the GPU gave up this session
    TwoDOnly,   ///< nothing: the view draws 2D
};

/// The one answer to "will this load build 3D?", asked when the parse is
/// planned (for its arc tolerance) and again when the build step runs.
LoadBuild decide_load_build(bool gpu_given_up, bool using_2d_mode) {
    if (using_2d_mode) {
        return LoadBuild::TwoDOnly;
    }
    return gpu_given_up ? LoadBuild::GpuGivenUp : LoadBuild::Build3D;
}

} // namespace
} // namespace helix::gcode_viewer

/// Whether a load of a @p file_size byte file streams. A screen's opt-out
/// only counts when this viewer will render 3D and the full parse fits RAM;
/// see gcode_viewer_should_stream(). @p log_override says at INFO when the
/// opt-out is set aside.
static bool load_streams(const gcode_viewer_state_t* st, uint64_t file_size, bool log_override) {
#ifdef ENABLE_3D_RENDERER
    const bool renders_3d =
        st->render_settings_allow_3d() && !(st->renderer_ && st->renderer_->render_failed());
#else
    constexpr bool renders_3d = false;
#endif
    const bool streaming_for_size = helix::should_use_gcode_streaming(file_size);
    // Only priced when it can change the answer: it reads /proc/meminfo.
    const bool weighs_full_parse = st->streaming_disabled_ && renders_3d && streaming_for_size;
    const bool full_parse_fits =
        weighs_full_parse && helix::is_gcode_3d_render_safe(static_cast<size_t>(file_size));
    const bool streams = helix::gcode_viewer_should_stream(st->streaming_disabled_, renders_3d,
                                                           full_parse_fits, streaming_for_size);
    if (log_override && st->streaming_disabled_ && streams) {
        spdlog::info("[GCode Viewer] Streaming despite the screen's full-load request: {}",
                     !renders_3d ? "this view renders 2D"
                                 : "a full parse of this file would not fit in memory");
    }
    return streams;
}

// Result structure for async geometry building
struct AsyncBuildResult {
    std::unique_ptr<helix::gcode::ParsedGCodeFile> gcode_file;
#ifdef ENABLE_3D_RENDERER
    std::unique_ptr<helix::gcode::RibbonGeometry> geometry; ///< Full detail geometry
#endif
    /// Scheduled pauses, layer marks and their axis, from the same parse pass
    /// (full-load mode).
    helix::gcode::PauseScanPtr pause_scan;
    std::string error_msg;
    bool success{true};
    bool force_2d = false; ///< Budget system forced 2D fallback
};

/// Reset existing viewer data sources and bump load generation ahead of a new
/// load or handoff adoption.
static uint64_t reset_viewer_data_for_load(gcode_viewer_state_t* st) {
    st->viewer_state = GcodeViewerState::Loading;
    st->load_skipped_for_cost = false;
    st->first_render = true;        // Reset for new file
    st->first_frame_fired_ = false; // Reset first-frame callback for new file
    st->budget_forced_2d_ = false;  // Reset budget 2D override for new file
    gcode_viewer_watchdog_restart(st);

    const uint64_t gen = st->bump_generation();

    // Destroy renderer FIRST — its background ghost thread holds a raw pointer to
    // the streaming controller; joining that thread before destroying the controller
    // prevents use-after-free crashes.
    crash_handler::breadcrumb::note("layer_renderer", "load_reset_pre");
    st->layer_renderer_2d_.reset();
    crash_handler::breadcrumb::note("layer_renderer", "load_reset_post");
    crash_handler::breadcrumb::note("layer_renderer", "stream_reset_pre");
    st->streaming_controller_.reset();
    crash_handler::breadcrumb::note("layer_renderer", "stream_reset_post");
    crash_handler::breadcrumb::note("layer_renderer", "file_reset_pre");
    // An on-demand 3D build reads the file in place; join it before freeing.
    st->cancel_build();
    st->gcode_file.reset();
    crash_handler::breadcrumb::note("layer_renderer", "file_reset_post");
#ifdef ENABLE_3D_RENDERER
    // The previous file's mesh would otherwise satisfy has_geometry() and
    // stand in for this file on a later switch to 3D.
    if (st->renderer_) {
        st->renderer_->release_geometry();
    }
#endif
    st->pause_scan.reset();
    remove_loading_ui(st);
    return gen;
}

/// Complete a streaming-mode load on the UI thread once st->streaming_controller_
/// is open (shared by async indexing completion and handoff adoption).
static void finish_streaming_load_on_ui(lv_obj_t* obj, gcode_viewer_state_t* st) {
    const auto& stats = st->streaming_controller_->get_index_stats();
    if (!st->pause_scan) {
        st->pause_scan = stats.pause_scan;
    }

    st->layer_renderer_2d_ = std::make_unique<helix::gcode::GCodeLayerRenderer>();
    st->layer_renderer_2d_->set_streaming_controller(st->streaming_controller_.get());
    st->applied_2d = {};

    // The file's color answer, classified once. A per-tool palette goes to
    // the renderer whole so each tool's segments render in its own color;
    // collapsing it to a single set_extrusion_color() would paint
    // everything in palette[initial_tool], which on a dark filament (e.g.
    // #080A0D, a near-black PLA) looks like a uniformly black model.
    const auto file_colors = helix::gcode::classify_file_colors(
        stats.filament_palette, stats.filament_color, stats.initial_tool_index);
    if (file_colors.has_palette()) {
        st->layer_renderer_2d_->set_tool_color_palette(file_colors.palette);
        spdlog::info("[GCode Viewer] Streaming 2D using tool palette "
                     "(size={}, initial_tool={})",
                     file_colors.palette.size(), file_colors.initial_tool);
    } else if (file_colors.has_single_color()) {
        uint32_t rgb = 0;
        if (helix::parse_hex_color(file_colors.single_color.c_str(), rgb)) {
            st->layer_renderer_2d_->set_extrusion_color(lv_color_hex(rgb));
            spdlog::info("[GCode Viewer] Using filament color from metadata: "
                         "{} (tool={}, palette={})",
                         file_colors.single_color, file_colors.initial_tool,
                         stats.filament_palette.size());
        } else {
            spdlog::warn("[GCode Viewer] Unusable filament color '{}' in "
                         "metadata - keeping current extrusion color",
                         file_colors.single_color);
        }
    }

    apply_view_options(st);

    lv_area_t coords;
    lv_obj_get_coords(obj, &coords);
    seed_2d_renderer_view(st, lv_area_get_width(&coords), lv_area_get_height(&coords));

    st->viewer_state = GcodeViewerState::Loaded;
    st->first_render = false;
    helix::telemetry_context::gcode_renderer_loaded.store(true, std::memory_order_relaxed);
    helix::telemetry_context::gcode_viewer_mode.store(st->is_using_2d_mode() ? 1 : 2,
                                                      std::memory_order_relaxed);

    lv_obj_invalidate(obj);

    if (st->load_callback) {
        st->load_callback(obj, st->load_callback_user_data, true);
    }
}

/// Complete a full-load install on the UI thread (shared by async parse
/// completion and handoff adoption). When @p geometry is null and 3D mode is
/// active, kicks an on-demand 3D build from the installed ParsedGCodeFile.
static void finish_full_load_on_ui(lv_obj_t* obj, gcode_viewer_state_t* st,
                                   std::shared_ptr<helix::gcode::ParsedGCodeFile> gcode_file,
                                   helix::gcode::PauseScanPtr pause_scan,
#ifdef ENABLE_3D_RENDERER
                                   std::unique_ptr<helix::gcode::RibbonGeometry> geometry,
#endif
                                   bool force_2d) {
    st->gcode_file = std::move(gcode_file);
    st->pause_scan = std::move(pause_scan);

    if (st->layer_renderer_2d_) {
        st->layer_renderer_2d_->set_gcode(st->gcode_file.get());
        apply_2d_renderer_colors(st);
        st->layer_renderer_2d_->auto_fit();
    }

    if (force_2d) {
        apply_budget_forced_2d(st, obj);
    }

#ifdef ENABLE_3D_RENDERER
    if (geometry) {
        install_3d_geometry(st, std::move(geometry));
    } else if (!st->is_using_2d_mode()) {
        // The mode went to 3D after this parse passed its own build step, or
        // parsed data arrived via handoff without 3D geometry.
        start_on_demand_3d_build(st, obj);
    }
#endif

    st->camera_->fit_to_bounds(st->gcode_file->global_bounding_box);
    st->viewer_state = GcodeViewerState::Loaded;
    spdlog::debug("[GCode Viewer] State set to LOADED");

    const auto file_colors = helix::gcode::classify_file_colors(st->gcode_file->tool_color_palette,
                                                                st->gcode_file->filament_color_hex);
    if (file_colors.has_single_color()) {
        uint32_t rgb = 0;
        if (helix::parse_hex_color(file_colors.single_color.c_str(), rgb)) {
            const lv_color_t color = lv_color_hex(rgb);
#ifdef ENABLE_3D_RENDERER
            st->renderer_->set_extrusion_color(color);
#endif
            if (st->layer_renderer_2d_) {
                st->layer_renderer_2d_->set_extrusion_color(color);
            }
            spdlog::debug("[GCode Viewer] Applied filament color: {}", file_colors.single_color);
        } else {
            spdlog::warn("[GCode Viewer] Unusable filament color '{}' - "
                         "keeping current extrusion color",
                         file_colors.single_color);
        }
    }

    st->first_render = false;
    lv_obj_invalidate(obj);

    spdlog::info("[GCode Viewer] Async load completed successfully");

    if (st->load_callback) {
        spdlog::debug("[GCode Viewer] Invoking load callback");
        st->load_callback(obj, st->load_callback_user_data, true);
    }

    // Re-invalidate after load callback — the callback may have changed
    // visibility (e.g. show_gcode_viewer), and the earlier invalidate would
    // have been ignored while hidden.
    lv_obj_invalidate(obj);
}

/**
 * @brief Asynchronously load and build G-code geometry in background thread
 *
 * Shows loading spinner while parsing and building geometry. Uses background
 * thread to avoid blocking the UI thread. Geometry building is thread-safe
 * (no OpenGL calls, pure CPU work).
 */
static void ui_gcode_viewer_load_file_async(lv_obj_t* obj, const char* file_path) {
    gcode_viewer_state_t* st = get_state(obj);
    if (!st || !file_path) {
        return;
    }

    spdlog::info("[GCode Viewer] Loading file async: {}", file_path);
    const uint64_t gen = reset_viewer_data_for_load(st);

    // =========================================================================
    // PHASE 0: Streaming Mode Detection
    // Determine whether to use streaming (layer-by-layer) or full-load mode
    // based on file size and available memory.
    // =========================================================================
    auto file_size_or = helix::text_io::file_size(file_path);
    if (!file_size_or) {
        spdlog::warn("[GCode Viewer] Cannot get file size for {}: {}", file_path,
                     std::strerror(errno));
    }
    const auto file_size = file_size_or.value_or(0); // stat failure falls through to full-load

    // A sidecar belongs to this load whichever path it takes.
    const std::string layer_index_sidecar = std::move(st->layer_index_sidecar_);
    st->layer_index_sidecar_.clear();
    const bool use_streaming = load_streams(st, file_size, /*log_override=*/true);
    spdlog::info("[GCode Viewer] File size: {}KB, streaming mode: {}", file_size / 1024,
                 use_streaming ? "ON" : "OFF");

    // =========================================================================
    // STREAMING MODE PATH
    // Uses GCodeStreamingController for on-demand layer loading.
    // Ideal for large files on memory-constrained devices.
    // =========================================================================
    if (use_streaming) {
        create_loading_ui(st, obj, lv_tr("Indexing G-code..."));

        // Create streaming controller
        st->streaming_controller_ = std::make_unique<helix::gcode::GCodeStreamingController>();
        st->streaming_controller_->set_layer_index_sidecar(layer_index_sidecar);
        // With no learned rate the preview gate could not judge this file, so the
        // scan judges itself from its first slice. Auto only, like the gate; the
        // print state is read here because the guard runs on the scanning thread.
        if (helix::ui::preview_mode_is_auto()) {
            const bool printing =
                job_holds_machine(get_printer_state().print_state().get_print_lifecycle());
            st->streaming_controller_->set_index_cost_guard(
                [printing](float fraction, double cpu_s) {
                    return helix::gcode::judge_index_progress(fraction, cpu_s, printing) !=
                           helix::gcode::PreviewVerdict::TooExpensive;
                });
        }

        // Launch async index building with completion callback
        // The callback can run on a background thread; queue_update marshals it to the UI thread
        std::string path_copy = file_path;
        st->streaming_controller_->open_file_async(path_copy, [obj = helix::ui::WeakWidget(obj),
                                                               path_copy, gen](bool success) {
            // Marshal completion to UI thread
            struct StreamingResult {
                bool success;
                std::string path;
            };
            auto result = std::make_unique<StreamingResult>();
            result->success = success;
            result->path = path_copy;

            helix::ui::queue_update<StreamingResult>(
                obj, std::move(result), [gen](lv_obj_t* obj, StreamingResult* r) {
                    gcode_viewer_state_t* st = get_state(obj);
                    if (!st) {
                        return;
                    }

                    // Reject stale callbacks from superseded loads
                    if (st->load_generation() != gen) {
                        spdlog::debug(
                            "[GCode Viewer] Stale streaming callback (gen {} vs current {}), "
                            "skipping",
                            gen, st->load_generation());
                        return;
                    }

                    // Clean up loading UI — deferred to next frame to avoid deleting
                    // the spinner while its animation timer events may be in-flight
                    remove_loading_ui(st);

                    if (r->success && st->streaming_controller_ &&
                        st->streaming_controller_->is_open()) {
                        spdlog::info("[GCode Viewer] Streaming mode: indexed {} layers",
                                     st->streaming_controller_->get_layer_count());
                        helix::ui::record_preview_rate(
                            st->streaming_controller_->index_throughput_mb_per_cpu_s());
                        finish_streaming_load_on_ui(obj, st);
                    } else if (st->streaming_controller_ &&
                               st->streaming_controller_->index_abandoned_for_cost()) {
                        // Not a failure: the preview would cost this board more CPU
                        // than it is worth right now. The thumbnail stands in, quietly.
                        spdlog::info("[GCode Viewer] Streaming mode: preview of {} would cost too "
                                     "much CPU on this board - using thumbnail",
                                     r->path);
                        // The partial scan measured the board: the next file is
                        // judged before it downloads instead of probed again.
                        helix::ui::record_preview_rate(
                            st->streaming_controller_->index_throughput_mb_per_cpu_s());
                        st->viewer_state = GcodeViewerState::Error;
                        st->load_skipped_for_cost = true;
                        st->streaming_controller_.reset();
                        if (st->load_callback) {
                            st->load_callback(obj, st->load_callback_user_data, false);
                        }
                    } else {
                        spdlog::error("[GCode Viewer] Streaming mode: failed to index {}", r->path);
                        st->viewer_state = GcodeViewerState::Error;
                        st->streaming_controller_.reset();

                        ToastManager::instance().show(ToastSeverity::ERROR,
                                                      lv_tr("Failed to load G-code preview"));
                        TelemetryManager::instance().record_error("gcode_viewer",
                                                                  "streaming_load_failed", r->path);

                        if (st->load_callback) {
                            st->load_callback(obj, st->load_callback_user_data, false);
                        }
                    }
                });
        });

        return; // Streaming path handles everything asynchronously
    }

    // =========================================================================
    // FULL-LOAD MODE PATH (existing implementation)
    // Parses entire file into memory. Used for smaller files.
    // =========================================================================

    // Create loading UI only when the widget is visible. When the parent hides
    // the viewer (e.g., detail panel uses XML-based loading overlay), creating an
    // LVGL spinner child causes crashes during deletion — the spinner's animation
    // timer events corrupt the event list during safe_delete in the async callback.
    if (!lv_obj_is_hidden(obj)) {
        create_loading_ui(st, obj, lv_tr("Loading G-code..."));
    }

    // Launch worker thread via RAII-managed start_build()
    // Automatically cancels any existing build and joins the thread
    const uint32_t default_rgb = default_3d_extrusion_rgb();
    const float measured_rate = planning_render_rate();
#ifdef ENABLE_3D_RENDERER
    // A renderer that gave up on the GPU this session draws nothing more, so
    // building 3D geometry for it only holds memory beside the 2D renderer.
    const bool gpu_given_up = st->renderer_ && st->renderer_->render_failed();
#else
    const bool gpu_given_up = true;
#endif
    // Only a parse the 2D preview alone draws takes the coarser arc chords.
    const float arc_tolerance_mm =
        helix::gcode_viewer::decide_load_build(gpu_given_up, st->is_using_2d_mode()) ==
                helix::gcode_viewer::LoadBuild::Build3D
            ? helix::gcode::kArcChordTolerance3DMm
            : helix::gcode::kArcChordTolerance2DMm;
    st->start_build([st, obj = helix::ui::WeakWidget(obj), path = std::string(file_path), gen,
                     default_rgb, measured_rate, gpu_given_up, arc_tolerance_mm]() {
        auto result = std::make_unique<AsyncBuildResult>();

        try {
            // PHASE 1: Parse G-code file (fast, ~100ms)
            helix::text_io::LineReader file(path);
            if (!file) {
                result->success = false;
                result->error_msg = "Failed to open file: " + path;
            } else {
                helix::gcode::GCodeParser parser(arc_tolerance_mm);
                std::string line;

                // Poll cancellation while parsing, not just after it.
                // cancel_build() joins this thread FROM THE MAIN THREAD, so with
                // the check only at the end, switching files blocked the LVGL
                // loop for an entire parse — seconds for a multi-megabyte file
                // on a 2-core board. Checked every kCancelPollLines lines so the
                // atomic load costs nothing next to the parse itself.
                bool cancelled_mid_parse = false;
                size_t lines_since_cancel_check = 0;

                // Same pass, second collector: scheduled pauses and the M73
                // running state (see gcode_pause_scan.h). Offsets follow
                // getline framing (line length + 1). current_layer() wraps to
                // SIZE_MAX before the first layer; narrowing that to int32_t
                // lands on -1, the scan's prologue sentinel.
                helix::gcode::PauseScan pause_scan;
                pause_scan.begin(static_cast<size_t>(helix::text_io::file_size(path).value_or(0)));
                uint64_t line_offset = 0;

                while (file.next(line)) {
                    parser.parse_line(line);
                    pause_scan.feed_line(line, line_offset,
                                         static_cast<int32_t>(parser.current_layer()));
                    line_offset += line.length() + 1;

                    if (++lines_since_cancel_check >= kCancelPollLines) {
                        lines_since_cancel_check = 0;
                        if (st->is_cancelled()) {
                            cancelled_mid_parse = true;
                            break;
                        }
                    }
                }

                result->pause_scan = pause_scan.take_shared();

                if (cancelled_mid_parse) {
                    spdlog::debug("[GCode Viewer] Build cancelled mid-parse, discarding");
                    return;
                }

                result->gcode_file = std::make_unique<helix::gcode::ParsedGCodeFile>(
                    parser.finalize(/*whole_file=*/true));
                result->gcode_file->filename = path;

                spdlog::debug("[GCode Viewer] Parsed {} layers, {} segments",
                              result->gcode_file->layers.size(),
                              result->gcode_file->total_segments);

#ifdef ENABLE_3D_RENDERER
                // PHASE 2: Budget-aware 3D geometry build.
                // Built at load time only when 3D is the active render mode. The 2D path
                // skips this (saves CPU + memory); if the user later switches to 3D the
                // build runs on demand from helix::ui::gcode_viewer_set_render_mode().
                // Segments are deliberately retained even after the build so the 2D
                // renderer can walk them when the user switches back.
                using helix::gcode_viewer::LoadBuild;
                switch (
                    helix::gcode_viewer::decide_load_build(gpu_given_up, st->is_using_2d_mode())) {
                case LoadBuild::GpuGivenUp:
                    spdlog::debug("[GCode Viewer] GPU path given up this session - 2D");
                    result->force_2d = true;
                    break;
                case LoadBuild::Build3D:
                    result->geometry = build_3d_geometry_in_budget(
                        *result->gcode_file, "Initial load", default_rgb, measured_rate,
                        [st]() { return st->is_cancelled(); });
                    if (!result->geometry) {
                        result->force_2d = true;
                    }
                    break;
                case LoadBuild::TwoDOnly:
                    spdlog::debug("[GCode Viewer] 2D mode - skipping 3D geometry build");
                    break;
                }
#else
                (void)default_rgb;
                (void)measured_rate;
                (void)gpu_given_up;
                spdlog::debug("[GCode Viewer] 2D renderer - skipping geometry build");
#endif
            }
        } catch (const std::exception& ex) {
            result->success = false;
            result->error_msg = std::string("Exception: ") + ex.what();
        }

        // Check cancellation before dispatching to UI - if cancelled, widget may be destroyed
        if (st->is_cancelled()) {
            spdlog::debug("[GCode Viewer] Build cancelled, discarding result");
            return;
        }

        // PHASE 3: Marshal result back to UI thread (SAFE)
        // Capture generation so the callback can detect if a newer load superseded us
        helix::ui::queue_update<AsyncBuildResult>(
            obj, std::move(result), [gen](lv_obj_t* obj, AsyncBuildResult* r) {
                gcode_viewer_state_t* st = get_state(obj);
                if (!st) {
                    return;
                }

                // Reject stale callbacks from superseded builds — a newer
                // load_file_async() has already set up its own loading UI
                if (st->load_generation() != gen) {
                    spdlog::debug("[GCode Viewer] Stale async callback (gen {} vs current {}), "
                                  "skipping",
                                  gen, st->load_generation());
                    return;
                }

                // Clean up loading UI — deferred to next frame to avoid deleting
                // the spinner while its animation timer events may be in-flight
                remove_loading_ui(st);

                if (r->success) {
                    spdlog::debug("[GCode Viewer] Async callback - setting up geometry");
                    finish_full_load_on_ui(obj, st, std::move(r->gcode_file),
                                           std::move(r->pause_scan),
#ifdef ENABLE_3D_RENDERER
                                           std::move(r->geometry),
#endif
                                           r->force_2d);
                } else {
                    spdlog::error("[GCode Viewer] Async load failed: {}", r->error_msg);
                    st->viewer_state = GcodeViewerState::Error;
                    st->gcode_file.reset();

                    // Invoke load callback with error status if registered
                    if (st->load_callback) {
                        spdlog::debug("[GCode Viewer] Invoking load callback (error)");
                        st->load_callback(obj, st->load_callback_user_data, false);
                    }
                }
            });
    });
}

void helix::ui::gcode_viewer_load_file(lv_obj_t* obj, const char* file_path) {
    // Use async version by default
    ui_gcode_viewer_load_file_async(obj, file_path);
}

bool helix::ui::gcode_viewer_would_stream(lv_obj_t* obj, const std::string& file_path) {
    const gcode_viewer_state_t* st = get_state(obj);
    if (st == nullptr) {
        return false;
    }
    return load_streams(st, helix::text_io::file_size(file_path).value_or(0),
                        /*log_override=*/false);
}

void helix::ui::gcode_viewer_set_layer_index_sidecar(lv_obj_t* obj, std::string sidecar) {
    if (gcode_viewer_state_t* st = get_state(obj)) {
        st->layer_index_sidecar_ = std::move(sidecar);
    }
}

// ============================================================================
// One-shot parsed data handoff (DetailView -> PrintStatus)
// ============================================================================

namespace {

constexpr uint32_t kHandoffExpiryMs = 15000;

struct ParkedGcodeHandoff {
    std::string file_key;
    std::shared_ptr<helix::gcode::ParsedGCodeFile> gcode_file;
    helix::gcode::PauseScanPtr pause_scan;
    std::unique_ptr<helix::gcode::GCodeStreamingController> streaming_controller;
    helix::gcode::PreviewCacheLease file_lease;
    uint64_t source_file_bytes = 0;
    lv_timer_t* expiry_timer = nullptr;
    bool active = false;

    void cancel_expiry_timer() {
        if (expiry_timer) {
            helix::ui::lv_timer_cancel_safe(expiry_timer);
            expiry_timer = nullptr;
        }
    }

    ~ParkedGcodeHandoff() {
        cancel_expiry_timer();
    }
};

ParkedGcodeHandoff& handoff_slot() {
    static ParkedGcodeHandoff slot;
    return slot;
}

void arm_handoff_slot(ParkedGcodeHandoff& slot, const std::string& file_key,
                      const std::string& local_path) {
    // Register unconditionally: register_deinit() replaces in place for the
    // same name, and this stays valid even after a ProcessExit teardown in tests.
    StaticSubjectRegistry::instance().register_deinit(
        "GcodeViewerHandoff", []() { helix::ui::gcode_viewer_discard_handoff(); },
        StaticSubjectRegistry::Lifetime::ProcessRunOnSwitch);

    slot.file_key = file_key;
    slot.file_lease.reset(local_path);
    slot.active = true;

    if (lv_is_initialized()) {
        slot.expiry_timer = lv_timer_create(
            [](lv_timer_t* timer) {
                auto& s = handoff_slot();
                if (s.expiry_timer == timer) {
                    s.expiry_timer = nullptr; // auto-deleted after one-shot
                }
                spdlog::debug("[GCode Viewer] Parked handoff expired after {}ms", kHandoffExpiryMs);
                helix::ui::gcode_viewer_discard_handoff();
            },
            kHandoffExpiryMs, nullptr);
        if (slot.expiry_timer) {
            lv_timer_set_repeat_count(slot.expiry_timer, 1);
        }
    }
}

} // namespace

void helix::ui::gcode_viewer_discard_handoff() {
    auto& slot = handoff_slot();
    slot.cancel_expiry_timer();
    if (!slot.active) {
        return;
    }
    spdlog::debug("[GCode Viewer] Discarding parked handoff for '{}'", slot.file_key);
    slot.active = false;
    slot.file_key.clear();
    slot.gcode_file.reset();
    slot.pause_scan.reset();
    slot.streaming_controller.reset();
    slot.source_file_bytes = 0;
    if (!slot.file_lease.empty()) {
        const std::string path = slot.file_lease.path();
        if (helix::ui::is_reclaimable_download(path, get_helix_cache_dir("gcode_temp"))) {
            slot.file_lease.release_and_try_remove();
        } else {
            slot.file_lease.reset();
        }
    }
}

bool helix::ui::gcode_viewer_park_handoff(lv_obj_t* source_viewer, const std::string& file_key,
                                          const std::string& local_path) {
    gcode_viewer_state_t* st = get_state(source_viewer);
    if (!st || file_key.empty() || st->viewer_state != GcodeViewerState::Loaded) {
        return false;
    }
    const bool has_full = st->gcode_file != nullptr;
    const bool has_stream = st->streaming_controller_ && st->streaming_controller_->is_open();
    if (!has_full && !has_stream) {
        return false;
    }

    // Measure the backing file before moving gcode_file out so adopt_handoff()
    // can honor the destination viewer's streaming threshold.
    uint64_t file_bytes = 0;
    if (!local_path.empty()) {
        file_bytes = helix::text_io::file_size(local_path).value_or(0);
    } else if (has_full && !st->gcode_file->filename.empty()) {
        file_bytes = helix::text_io::file_size(st->gcode_file->filename).value_or(0);
    }

    // Drop any previous parked entry before extracting the new one.
    gcode_viewer_discard_handoff();

    // Destroy 2D renderer before moving streaming_controller_ (ghost thread
    // holds a raw pointer), and join any build thread before moving gcode_file.
    crash_handler::breadcrumb::note("layer_renderer", "handoff_park_pre");
    st->layer_renderer_2d_.reset();
    crash_handler::breadcrumb::note("layer_renderer", "handoff_park_post");
    st->cancel_build();

    auto& slot = handoff_slot();
    slot.gcode_file = std::move(st->gcode_file);
    slot.pause_scan = std::move(st->pause_scan);
    slot.streaming_controller = std::move(st->streaming_controller_);
    slot.source_file_bytes = file_bytes;
    arm_handoff_slot(slot, file_key, local_path);

    // Delegate the rest of the source viewer cleanup to gcode_viewer_clear().
    helix::ui::gcode_viewer_clear(source_viewer);

    spdlog::info("[GCode Viewer] Parked {} handoff for '{}'",
                 slot.gcode_file ? "parsed" : "streaming", file_key);
    return true;
}

bool helix::ui::gcode_viewer_park_file_handoff(const std::string& file_key,
                                               const std::string& local_path) {
    if (file_key.empty() || local_path.empty()) {
        return false;
    }
    gcode_viewer_discard_handoff();
    auto& slot = handoff_slot();
    slot.source_file_bytes = helix::text_io::file_size(local_path).value_or(0);
    arm_handoff_slot(slot, file_key, local_path);
    spdlog::debug("[GCode Viewer] Parked file-only handoff for '{}'", file_key);
    return true;
}

bool helix::ui::gcode_viewer_has_handoff() {
    return handoff_slot().active;
}

bool helix::ui::gcode_viewer_has_handoff_for(const std::string& file_key) {
    const auto& slot = handoff_slot();
    return slot.active && !file_key.empty() && slot.file_key == file_key;
}

bool helix::ui::gcode_viewer_adopt_handoff(lv_obj_t* dest_viewer, const std::string& file_key,
                                           std::string* adopted_local_path) {
    auto& slot = handoff_slot();
    if (!slot.active) {
        return false;
    }
    if (file_key.empty() || slot.file_key != file_key) {
        spdlog::debug("[GCode Viewer] Handoff key mismatch (parked='{}', wanted='{}') - discarding",
                      slot.file_key, file_key);
        gcode_viewer_discard_handoff();
        return false;
    }

    gcode_viewer_state_t* st = get_state(dest_viewer);
    if (!st) {
        gcode_viewer_discard_handoff();
        return false;
    }

    const bool has_stream = slot.streaming_controller && slot.streaming_controller->is_open();
    const bool has_full = slot.gcode_file != nullptr;
    if (!has_stream && !has_full) {
        // File-only slot: leave the lease parked for GcodePreviewFetcher's cache
        // lookup (bounded by the 15s expiry / discard rules).
        return false;
    }

    // Honor the destination viewer's streaming policy: DetailView opts out of
    // streaming on 3D builds, so a full parse of a large file — or one whose
    // backing size is unknown (0) — must not force PrintStatus off streaming.
    if (!has_stream && has_full &&
        (slot.source_file_bytes == 0 || load_streams(st, slot.source_file_bytes, false))) {
        spdlog::info("[GCode Viewer] Declining full-parse handoff for '{}' (destination viewer "
                     "streams {}KB); keeping file lease for streaming load",
                     file_key, slot.source_file_bytes / 1024);
        slot.gcode_file.reset();
        slot.pause_scan.reset();
        if (slot.file_lease.empty()) {
            gcode_viewer_discard_handoff();
        }
        return false;
    }

    // Consume the parked slot into locals before mutating dest_viewer.
    slot.cancel_expiry_timer();
    slot.active = false;
    slot.file_key.clear();
    slot.source_file_bytes = 0;
    auto gcode_file = std::move(slot.gcode_file);
    auto pause_scan = std::move(slot.pause_scan);
    auto streaming_controller = std::move(slot.streaming_controller);
    const std::string local_path = slot.file_lease.path();
    slot.file_lease.reset(); // Release without unlinking; caller adopts ownership.

    if (adopted_local_path) {
        *adopted_local_path = local_path;
    }

    reset_viewer_data_for_load(st);

    if (has_stream) {
        st->streaming_controller_ = std::move(streaming_controller);
        st->pause_scan = std::move(pause_scan);
        spdlog::info("[GCode Viewer] Adopted streaming handoff for '{}' ({} layers)", file_key,
                     st->streaming_controller_->get_layer_count());
        finish_streaming_load_on_ui(dest_viewer, st);
        return true;
    }

#ifdef ENABLE_3D_RENDERER
    const bool gpu_given_up = st->renderer_ && st->renderer_->render_failed();
#else
    const bool gpu_given_up = true;
#endif
    const bool force_2d = gpu_given_up && !st->is_using_2d_mode();
    spdlog::info("[GCode Viewer] Adopted parsed handoff for '{}' ({} layers, {} segments)",
                 file_key, gcode_file->layers.size(), gcode_file->total_segments);
    finish_full_load_on_ui(dest_viewer, st, std::move(gcode_file), std::move(pause_scan),
#ifdef ENABLE_3D_RENDERER
                           nullptr,
#endif
                           force_2d);
    return true;
}

#ifdef ENABLE_3D_RENDERER
/// Build 3D geometry for the file already loaded, on the viewer's build thread.
/// The result lands through the UpdateQueue: the geometry, or, when the budget
/// refuses, the same per-file 2D fallback a refused initial load takes.
void helix::gcode_viewer::start_on_demand_3d_build(gcode_viewer_state_t* st, lv_obj_t* obj) {
    const uint64_t gen = st->load_generation();
    const helix::gcode::ParsedGCodeFile* file = st->gcode_file.get();
    const uint32_t default_rgb = default_3d_extrusion_rgb();
    const float measured_rate = planning_render_rate();
    // The file was parsed for the 2D preview; its coarser arc chords are kept
    // rather than reading the file again.
    if (file && file->arc_chord_tolerance_mm != helix::gcode::kArcChordTolerance3DMm) {
        spdlog::debug("[GCode Viewer] On-demand 3D build from a 2D parse ({} mm arc chords)",
                      file->arc_chord_tolerance_mm);
    }

    struct OnDemandBuild {
        std::unique_ptr<helix::gcode::RibbonGeometry> geometry;
    };

    // The 3D view has no mesh to draw until the result lands.
    if (!st->loading_container && !lv_obj_is_hidden(obj)) {
        create_loading_ui(st, obj, lv_tr("Loading G-code..."));
    }

    // Every path that frees st->gcode_file joins this thread first
    // (cancel_build), so `file` outlives the build.
    st->start_build([st, obj = helix::ui::WeakWidget(obj), file, gen, default_rgb,
                     measured_rate]() {
        auto result = std::make_unique<OnDemandBuild>();
        result->geometry =
            build_3d_geometry_in_budget(*file, "On-demand 3D switch", default_rgb, measured_rate,
                                        [st]() { return st->is_cancelled(); });
        if (st->is_cancelled()) {
            return;
        }
        helix::ui::queue_update<OnDemandBuild>(
            obj, std::move(result), [gen, file](lv_obj_t* viewer, OnDemandBuild* r) {
                gcode_viewer_state_t* state = get_state(viewer);
                if (!state || state->load_generation() != gen || state->gcode_file.get() != file) {
                    return;
                }
                remove_loading_ui(state);
                if (r->geometry) {
                    install_3d_geometry(state, std::move(r->geometry));
                    if (state->camera_) {
                        state->camera_->fit_to_bounds(file->global_bounding_box);
                    }
                    lv_obj_invalidate(viewer);
                } else {
                    spdlog::warn("[GCode Viewer] 3D switch refused by memory budget; this file "
                                 "renders in 2D");
                    apply_budget_forced_2d(state, viewer);
                }
            });
    });
}
#endif

#endif // HELIX_HAS_GCODE_VIEWER
