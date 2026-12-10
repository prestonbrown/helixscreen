// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#ifdef ENABLE_GLES_3D

#include "gcode_camera.h"
#include "gcode_color_palette.h"
#include "gcode_draw_batch.h"
#include "gcode_geometry_builder.h"
#include "gcode_ghost_mode.h"
#include "gcode_parser.h"
#include "gcode_render_memory.h"
#include "gcode_render_worker.h"
#include "gcode_selection_state.h"
#include "gcode_selection_style.h"

#include <lvgl/lvgl.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <functional>
#include <glm/glm.hpp>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

namespace helix {
namespace gcode {

// ====== Named Constants (rendering parameters) ======

// Specular material defaults (plastic-like sheen)
constexpr float kDefaultSpecularIntensity = 0.25f;
constexpr float kDefaultSpecularShininess = 48.0f;

// Specular clamp ranges
constexpr float kMinSpecularIntensity = 0.0f;
constexpr float kMaxSpecularIntensity = 1.0f;
constexpr float kMinSpecularShininess = 1.0f;
constexpr float kMaxSpecularShininess = 128.0f;

// Lighting intensities
constexpr float kCameraLightIntensity = 0.6f;
constexpr float kFillLightIntensity = 0.2f;
constexpr float kAmbientIntensity = 0.25f;

// Dark-filament shading: a low lift keeps a black part's faces dark, and the
// rim light on its outer walls outlines it against the backdrop. The 2D
// renderer does the same per segment (depth_shading in gcode_projection.h),
// with a wider rim because a whole line takes one shade there. The rim's
// strength is its brightness at a silhouette; its power is how tightly it hugs
// one (higher = thinner).
constexpr float kLiftStrength = 0.12f;
constexpr float kOuterWallRimStrength = 0.45f;
constexpr float kOuterWallRimPower = 5.0f;

/// The lit pass's fragment shader sources to try, in order. With highp in the
/// fragment stage the first carries the per-layer band shading
/// (HELIX_FS_HIGHP); the plain source follows it, so a driver that advertises
/// highp but rejects that variant still gets a 3D preview, without the band
/// shading.
std::vector<std::string> lit_fragment_shader_sources(bool fragment_highp);

// Still and incremental frames render into an FBO this many times the widget
// size and come back down through a 2x2 box filter (read_frame); moving
// frames keep their own plan resolution.
constexpr float kStillSupersample = 2.0f;

// Default filament color (#26A69A teal)
constexpr glm::vec4 kDefaultFilamentColor{0.15f, 0.65f, 0.60f, 1.0f};

// Ghost layer default opacity (out of 255)
/// ~2% opacity: ghost layers should barely be visible. Keep it at 3 or above: a
/// ghost fragment over a solid pixel tops out near 255 - opacity, and 2 or 1
/// would land on the excluded (253) or selected (254) alpha tag.
constexpr uint8_t kDefaultGhostOpacity = 5;

// Frame-skip epsilon for float comparisons
constexpr float kAngleEpsilon = 1e-5f;
constexpr float kZoomEpsilon = 1e-3f;

/// Return type for get_options()
struct RenderingOptions {
    bool show_extrusions = true;
    bool show_travels = false;
    int layer_start = -1;
    int layer_end = -1;
    std::string highlighted_object;
};

// ====== RAII Wrappers for GL Resource Handles ======
// Prevent resource leaks by tying GL object lifetime to C++ scope.
// These are lightweight (just a GLuint), movable, non-copyable.

struct GLBufferHandle {
    unsigned int id = 0;
    GLBufferHandle() = default;
    explicit GLBufferHandle(unsigned int existing_id) : id(existing_id) {}
    ~GLBufferHandle();
    GLBufferHandle(const GLBufferHandle&) = delete;
    GLBufferHandle& operator=(const GLBufferHandle&) = delete;
    GLBufferHandle(GLBufferHandle&& o) noexcept : id(o.id) {
        o.id = 0;
    }
    GLBufferHandle& operator=(GLBufferHandle&& o) noexcept {
        std::swap(id, o.id);
        return *this;
    }
    operator unsigned int() const {
        return id;
    }
};

struct GLFramebufferHandle {
    unsigned int id = 0;
    GLFramebufferHandle() = default;
    ~GLFramebufferHandle();
    GLFramebufferHandle(const GLFramebufferHandle&) = delete;
    GLFramebufferHandle& operator=(const GLFramebufferHandle&) = delete;
    GLFramebufferHandle(GLFramebufferHandle&& o) noexcept : id(o.id) {
        o.id = 0;
    }
    GLFramebufferHandle& operator=(GLFramebufferHandle&& o) noexcept {
        std::swap(id, o.id);
        return *this;
    }
    operator unsigned int() const {
        return id;
    }
};

struct GLRenderbufferHandle {
    unsigned int id = 0;
    GLRenderbufferHandle() = default;
    ~GLRenderbufferHandle();
    GLRenderbufferHandle(const GLRenderbufferHandle&) = delete;
    GLRenderbufferHandle& operator=(const GLRenderbufferHandle&) = delete;
    GLRenderbufferHandle(GLRenderbufferHandle&& o) noexcept : id(o.id) {
        o.id = 0;
    }
    GLRenderbufferHandle& operator=(GLRenderbufferHandle&& o) noexcept {
        std::swap(id, o.id);
        return *this;
    }
    operator unsigned int() const {
        return id;
    }
};

/// GPU-accelerated G-code 3D renderer using OpenGL ES 2.0
///
/// GL comes up on the LVGL thread at the first render(); from then on every GL
/// call runs on the renderer's own GCodeRenderWorker thread, which draws into
/// an FBO and reads the pixels back into plain memory. render() only posts
/// what to draw and copies the newest finished frame into an lv_draw_buf_t.
///
/// state_mutex_ guards the scene, the geometry and every GL object; the worker
/// holds it for one step at a time (one upload chunk, one moving frame, or one
/// refinement slice plus its readback), so a setter waits at most one step.
/// Lock order: state_mutex_, then palette_mutex_.
class GCodeGLESRenderer {
  public:
    GCodeGLESRenderer();
    ~GCodeGLESRenderer();

    GCodeGLESRenderer(const GCodeGLESRenderer&) = delete;
    GCodeGLESRenderer& operator=(const GCodeGLESRenderer&) = delete;

    // ====== Main Rendering Interface ======

    /// LVGL thread. Never issues GL after the first call and never waits on a draw:
    /// it posts {camera, widget size, gcode} to the worker and draws the newest
    /// finished frame. The worker holds `gcode` for as long as it draws from it.
    void render(lv_layer_t* layer, const std::shared_ptr<const ParsedGCodeFile>& gcode,
                const GCodeCamera& camera, const lv_area_t* widget_coords);

    /// render() without the blit: bring GL up on the first call, then post
    /// {camera, size, gcode} to the worker. For a viewer nobody is drawing,
    /// whose frames another surface shows through draw_frame_scaled(). LVGL
    /// thread only. Does nothing once render_failed().
    void request_frame(const std::shared_ptr<const ParsedGCodeFile>& gcode,
                       const GCodeCamera& camera, int width, int height);

    /// Draw the shown frame cropped to @p model_box (projected through the
    /// transform the frame was drawn with) and contain-fit into @p dest, which
    /// also clips the draw. The whole frame when the box projects to nothing.
    /// Reads the draw buffer at the call and never resizes it. LVGL thread.
    /// @return false when there is no frame of the current geometry.
    bool draw_frame_scaled(lv_layer_t* layer, const lv_area_t& dest, const AABB& model_box) const;

    /// Counts frames installed in the draw buffer: equal values mean the same picture.
    uint32_t frame_version() const {
        return frame_version_;
    }

    /// Called on the worker thread after it publishes a frame, and after a
    /// fatal GL error, so the owner can schedule a redraw. Must not touch LVGL.
    void set_frame_ready_callback(std::function<void()> cb);

    /// Copy the newest finished frame into the draw buffer, if there is one.
    /// LVGL thread, outside a refresh: the frame-ready callback's hop is the
    /// place. Returns true when a frame was adopted.
    bool adopt_ready_frame();

    void set_viewport_size(int width, int height);
    void set_interaction_mode(bool interacting);
    bool is_interaction_mode() const {
        return interaction_mode_;
    }

    /// LVGL thread: render() has put a frame of the current geometry on the
    /// canvas since the geometry was last set, released or cleared.
    bool has_frame() const;

    /// True if geometry has been set via set_prebuilt_geometry(). Used by the
    /// viewer widget to decide whether a live 2D→3D switch needs an on-demand
    /// geometry build (initial load in 2D mode skips the build).
    bool has_geometry() const {
        return has_geometry_.load();
    }

    /// True once the GPU path is unusable for the rest of the session: either
    /// a fatal GL error (out-of-memory / invalid-operation) was seen during a
    /// draw batch, or GL could not be initialized at all (no GL in the video
    /// driver, no EGL device). The viewer polls this after render() and
    /// switches to the pure-CPU 2D renderer rather than risk a driver-side
    /// crash on constrained GPUs (e.g. Mali-G31 on CB1) — or draw nothing,
    /// frame after frame, where no GL exists (a --test run under the dummy
    /// video driver). Sticky: once set it stays set until the renderer is
    /// destroyed.
    bool render_failed() const {
        return gl_render_failed_ || gl_init_failed_;
    }

    /// True when render_failed() fired because moving frames stayed too slow to
    /// rotate (render_schedule::moving_too_slow), not because GL broke.
    bool too_slow() const {
        return too_slow_;
    }

    /// Which half of render_failed() fired: true when GL could not be brought
    /// up at all, false when a draw batch reported a fatal error (and when
    /// nothing has failed). The two reach the viewer through the same sticky
    /// flag but mean different things to anyone reading the log.
    bool init_failed() const {
        return gl_init_failed_;
    }

    // ====== Color / Material ======

    void set_filament_color(const std::string& hex_color);
    void set_simplification_tolerance(float tolerance_mm);
    void set_specular(float intensity, float shininess);
    void set_debug_face_colors(bool enable);

    // Color setters (lv_color_t interface used by gcode viewer widget)
    void set_extrusion_color(lv_color_t color);
    void set_tool_color_overrides(const std::vector<uint32_t>& ams_colors);

    /// Put the color palette the geometry was BUILT with back.
    ///
    /// Retraction cannot be spelled as another set_tool_color_overrides() call:
    /// that one writes into geometry_->color_palette IN PLACE, because the vertex
    /// data indexes into that array and there is nowhere else for an override to
    /// live. By the time the AMS answer goes empty the slicer's own colors are
    /// already gone from it. This restores them from the snapshot taken on the
    /// first override, and re-uploads.
    ///
    /// No-op when nothing has been overridden on the current geometry.
    void clear_tool_color_overrides();
    void set_brightness_factor(float) {}

    // ====== Rendering Options ======

    void set_show_travels(bool show);
    void set_show_extrusions(bool show);
    void set_layer_range(int start, int end);
    void set_highlighted_object(const std::string& name);
    void set_highlighted_objects(const std::unordered_set<std::string>& names);
    void set_excluded_objects(const std::unordered_set<std::string>& names);
    void set_global_opacity(lv_opa_t opacity);
    void reset_colors();
    void clear_cached_frame();
    RenderingOptions get_options() const;

    /// The selection palette this renderer resolved from the XML tokens.
    ///
    /// Read-only view of sel_palette_, so the token wiring is observable without
    /// a GL context: the outline colour reaches stroke_selection_rim() and the
    /// bracket colour reaches the wireframe uniforms from here, and both are
    /// wrong in the same silent way if the palette is never resolved.
    const selection::Palette& selection_palette() const {
        return sel_palette_;
    }

    // ====== Object Picking ======

    std::optional<std::string> pick_object(const glm::vec2& screen_pos,
                                           const ParsedGCodeFile& gcode,
                                           const GCodeCamera& camera) const;

    /// World point -> widget-local pixel in the image on screen now.
    ///
    /// That image can lag the camera: the last finished frame stays up during
    /// VBO upload and refinement, so this projects through the
    /// MVP that image was rendered with, not the live one. nullopt before any
    /// image, and behind the camera.
    std::optional<glm::vec2> project_to_shown_image(const glm::vec3& world) const;

    // ====== Ghost Layer / Print Progress ======

    void set_print_progress_layer(int current_layer);
    void set_ghost_opacity(lv_opa_t opacity);
    void set_ghost_render_mode(GhostRenderMode mode);
    void set_content_offset_y(float offset_percent);
    GhostRenderMode get_ghost_render_mode() const {
        return ghost_render_mode_;
    }
    bool is_ghost_mode_enabled() const {
        return progress_layer_ >= 0;
    }
    int get_max_layer_index() const;

    // ====== Async Geometry Loading ======

    void set_prebuilt_geometry(std::unique_ptr<RibbonGeometry> geometry,
                               const std::string& filename);
    void set_prebuilt_coarse_geometry(std::unique_ptr<RibbonGeometry> geometry);

    /// Release CPU geometry and GPU VBOs. Keeps GL context alive for future loads.
    /// The VBOs are freed by the worker's next step, inside the GL context.
    void release_geometry();

    // ====== Statistics ======

    size_t get_segments_rendered() const;
    size_t get_geometry_color_count() const;
    /// The loaded geometry's color palette, overrides included (empty with no geometry).
    std::vector<uint32_t> get_geometry_color_palette() const;
    /// Itemized heap and VRAM this renderer holds, for A/B measurement. Replaces
    /// a get_memory_usage() that returned a bare total, had no caller anywhere,
    /// and silently omitted the readback buffer.
    helix::gcode::RenderMemoryReport memory_report() const;

    /// Emit the memory report at debug level, tagged with what just happened.
    /// The caller holds state_mutex_ (the worker inside a step does).
    void log_memory_report(const char* when) const;
    size_t get_triangle_count() const;

  private:
    // ====== GL Resource Management ======

    bool init_gl();
#if !LV_USE_SDL
    bool try_egl_display(void* native_display, const char* label);
    bool create_egl_context(void* egl_display, const char* label, bool owns_display);
#endif
    bool compile_shaders();
    bool create_fbo(int width, int height);
    void destroy_fbo();
    void destroy_gl();

    // ====== Geometry Upload ======

    struct LayerVBO {
        GLBufferHandle vbo;
        size_t vertex_count = 0;
    };

    void upload_geometry(const RibbonGeometry& geom, std::vector<LayerVBO>& vbos);

    /// Fill `out` with one layer's VBO (prepared buffer, else expanded strips via `buf`).
    /// An empty layer or a GL error leaves `out` empty. Returns false on a GL error that
    /// gl_draw_error_is_fatal() calls fatal.
    bool upload_layer(const RibbonGeometry& geom, size_t layer, std::vector<uint8_t>& buf,
                      LayerVBO& out);

    /// Upload a time-budgeted batch of layers. Returns true when all layers are done.
    bool upload_geometry_chunk(const RibbonGeometry& geom, std::vector<LayerVBO>& vbos,
                               size_t& next_layer, size_t total_layers);

    void free_vbos(std::vector<LayerVBO>& vbos);
    void release_geometry_locked();

    // ====== Worker ======

    /// One worker step: takes state_mutex_ and the GL context for its duration.
    GCodeRenderWorker::StepOutcome gl_step(const RenderRequest& req, RenderFrame& back);
    GCodeRenderWorker::StepOutcome step_locked(const RenderRequest& req, RenderFrame& back);
    /// LVGL thread: copy a taken frame into draw_buf_ and latch it as the image on screen.
    void install_frame(const RenderFrame& frame);

    /// Free every uploaded VBO and fall back to 2D for the session, after a fatal GL error
    /// during the step `during` names.
    void abandon_gpu(const char* during);

    // ====== Internal Rendering ======

    /// One frame while a finger is down: draw the whole visible range at the
    /// stride and resolution plan_moving() picked for the measured GPU rate,
    /// then read it back into `out`. No selection tag (the rim is a still-frame
    /// nicety), no job. Returns true when `out` holds the frame.
    bool render_moving(const ParsedGCodeFile& gcode, const GCodeCamera& camera, int widget_w,
                       int widget_h, RenderFrame& out);
    /// Draws vertices [first, first + count) of the bound buffer as GL_TRIANGLES, split
    /// and flushed per draw_batch_.
    void draw_triangles(size_t first, size_t count);
    /// Draws layers [layer_start, layer_end] at `stride`, stopping once `max_triangles`
    /// have been submitted. Returns the next layer that was not drawn (layer_end + 1
    /// when finished).
    int draw_layers(const std::vector<LayerVBO>& vbos, int layer_start, int layer_end,
                    float color_scale, float alpha, int stride = 1,
                    size_t max_triangles = std::numeric_limits<size_t>::max());
    /// Worker: read the FBO back, stroke the selection rim and exclusion hatch,
    /// and convert to a widget-sized ARGB8888 frame in `out`.
    /// @param overlays_drawn False for a moving frame, which skips the overlay passes.
    bool read_frame(int widget_w, int widget_h, bool overlays_drawn, RenderFrame& out);
    void draw_cached_to_lvgl(lv_layer_t* layer, const lv_area_t* widget_coords);

    /// Crash-loop breaker (Layer 2). arm_gpu_guard() writes a persistent guard
    /// file immediately before the first real GPU draw; clear_gpu_guard()
    /// removes it after the first successful frame. If the process dies inside
    /// the driver mid-draw the file survives, and the next startup promotes it
    /// to a persistent /display/gpu_3d_blocked. Each is a one-shot per session.
    void arm_gpu_guard();
    void clear_gpu_guard();

    /// Build the model-view-projection matrix the GLES geometry pass applies:
    /// -90° model rotation about Z plus the optional vertical content offset.
    /// Shared by setup_frame and pick_object so they can't drift; drift
    /// caused #22 (clicks landing on the wrong object).
    glm::mat4 build_mvp(const GCodeCamera& camera) const;
    /// Lazily compile/link the simple line shader used for selection brackets.
    bool init_line_program();
    /// Draw 3D corner brackets around highlighted objects into the FBO, at the
    /// end of a frame, so brackets become part of the rendered image that gets
    /// blitted to LVGL. Matches the deleted TinyGL impl.
    void render_brackets_3d(const ParsedGCodeFile& gcode, const glm::mat4& mvp);

    /// Lazily compile/link the tag program used by the selection silhouette.
    bool init_shell_program();

    /**
     * @brief Mark the highlighted objects' visible pixels in the framebuffer alpha.
     *
     * The silhouette has to follow the real toolpath: an object's bounding box is
     * a box, and EXCLUDE_OBJECT_DEFINE POLYGON= is the slicer's CONVEX HULL (a cat
     * is described as an octagon), so neither can trace a concave shape. The mesh
     * is the only thing that carries the true contour, and
     * RibbonGeometry::object_runs is what makes a per-object subset of it drawable.
     *
     * This does NOT draw the rim. It re-draws the object's own triangles at the
     * depth the lit pass already established, with the color mask set to alpha
     * only, so every pixel where the object is VISIBLE ends up holding
     * kSelectedAlpha. stroke_selection_rim() derives the white contour from that
     * after readback, exactly as the software renderer does.
     *
     * The predecessor was an inverted hull: push the mesh out along its normals,
     * cull front faces, let the lit pass overpaint the middle. That is
     * dilate-and-overpaint, and it needs a watertight mesh to work. A toolpath is
     * a stack of separate tubes, so on a sloped wall the pushed shell of one ring
     * shows through the gap above it and keeps showing through - a test cone was
     * mostly white by layer 130. Deriving the contour from the rendered pixels has
     * no such failure mode, and it costs one depth-only draw instead of a full
     * second rasterization of the object.
     *
     * @param mvp_dequant The lit pass's u_mvp — MVP with dequantization folded in.
     * @param layer_start,layer_end Solid layer range only; ghost layers are faded
     *        context and a full-strength rim there would read as a solid object.
     */
    void render_selection_tag(const ParsedGCodeFile& gcode, const glm::mat4& mvp_dequant,
                              int layer_start, int layer_end);

    /**
     * @brief Grey out the excluded objects and tag them for the red hatch.
     *
     * Re-draws each excluded object's runs with the lit program in flat grey
     * (LEQUAL, so only where it is frontmost), then writes kExcludedAlpha over
     * the solid range for stroke_exclusion_hatch() to find in the readback. The
     * ghost is left alone: re-blending its ~2% layers doubles their density and
     * whitens whatever they cover. Runs before
     * render_selection_tag(), whose tag wins on an object that is both.
     */
    void render_excluded(const ParsedGCodeFile& gcode, const glm::mat4& mvp_dequant,
                         int solid_start, int solid_end);

    /// Interned-index lookup of `names` in `gcode`; empty when none of them is in it.
    static std::vector<bool> object_mask(const ParsedGCodeFile& gcode,
                                         const std::unordered_set<std::string>& names);

    /// Draw every object run in [layer_start, layer_end] whose object is set in
    /// `mask`, with the currently bound program. `a_normal` < 0 binds position only.
    size_t draw_object_runs(const std::vector<bool>& mask, int layer_start, int layer_end,
                            int a_position, int a_normal);

    /// Overwrite the alpha byte of `mask`'s visible pixels with `tag`.
    void write_alpha_tag(const std::vector<bool>& mask, const glm::mat4& mvp_dequant,
                         int layer_start, int layer_end, uint8_t tag);

    /// One glGetError() for an overlay pass; on a fatal error, fall back to 2D.
    bool check_overlay_error(const char* pass);

    // ====== Frame Skip ======

    struct CachedRenderState {
        float azimuth = -999.0f;
        float elevation = -999.0f;
        float distance = -999.0f;
        float zoom_level = -999.0f;
        glm::vec3 target{-999.0f};
        int progress_layer = -2;
        int layer_start = -2;
        int layer_end = -2;
        size_t highlight_count = 0;
        size_t highlight_set_hash = 0; // distinguishes different single-object selections
        size_t exclude_count = 0;
        glm::vec4 filament_color{-1.0f};
        uint8_t ghost_opacity = 0;
        float content_offset_y = 0.0f;
        int viewport_width = -2;
        int viewport_height = -2;
        /// Equality minus progress_layer: everything that describes the scene
        /// itself. decide_job treats a progress-only change as continuation,
        /// not as a new scene.
        bool same_scene(const CachedRenderState& o) const;
        bool operator==(const CachedRenderState& o) const;
        bool operator!=(const CachedRenderState& o) const {
            return !(*this == o);
        }
    };

    // ====== GL Backend State ======

#if LV_USE_SDL
    // SDL GL backend (desktop)
    void* sdl_gl_window_ = nullptr;  // SDL_Window*
    void* sdl_gl_context_ = nullptr; // SDL_GLContext
#else
    // EGL backend (Pi/embedded)
    void* egl_display_ = nullptr; // EGLDisplay
    void* egl_context_ = nullptr; // EGLContext
    void* egl_surface_ = nullptr; // EGLSurface (PBuffer for non-surfaceless drivers)
    // False when egl_display_ is the display backend's own EGLDisplay: the renderer
    // only adds a context to it, and terminating it would take the screen with it.
    bool owns_egl_display_ = true;
    void* gbm_device_ = nullptr; // struct gbm_device*
    int drm_fd_ = -1;            // DRM file descriptor (owned by us)
#endif
    // The counted SDL video reference init_gl() takes for its hidden window (SDL
    // builds only), released with the window.
    bool sdl_video_held_ = false;
    void release_sdl_video();
    bool gl_initialized_ = false;             // LVGL thread; fixed while the worker runs
    std::atomic<bool> gl_init_failed_{false}; // Prevents repeated init attempts
    std::atomic<bool> too_slow_{false};
    int slow_moving_streak_ = 0;       ///< under the state mutex
    int moving_frames_in_gesture_ = 0; ///< under the state mutex
    std::atomic<bool> gl_render_failed_{
        false}; // Set on a fatal GL draw error; sticky for the session

    // ====== GPU crash fallback (issues #966 / #1084 / #1085) ======
    bool gpu_checked_ = false;       // GL_RENDERER denylist evaluated once per session
    BoundedDrawBatch draw_batch_;    // Worker thread: draws split at kMaxDrawVertices, flushed by
                                     // kFlushEveryVertices
    bool gpu_guard_armed_ = false;   // Crash-loop guard file written before first GPU draw
    bool gpu_guard_cleared_ = false; // Guard file removed after first successful frame

    // ====== Shader State ======

    unsigned int program_ = 0; // GLuint
    // Unlit line program for selection-bracket overlays.
    unsigned int line_program_ = 0;
    int line_u_mvp_ = -1;
    int line_u_color_ = -1;
    int line_a_position_ = -1;
    unsigned int line_vbo_ = 0;
    // Flat-color shell program for the selection silhouette. Consumes the same
    // packed vertex layout as the lit program, so it draws straight from the
    // layer VBOs with no extra buffer.
    unsigned int shell_program_ = 0;
    int shell_u_mvp_ = -1;
    int shell_u_color_ = -1;
    int shell_a_position_ = -1;
    // Uniform locations
    int u_mvp_ = -1;
    int u_normal_matrix_ = -1;
    int u_light_dir_ = -1;
    int u_light_color_ = -1;
    int u_ambient_ = -1;
    int u_base_color_ = -1;
    int u_specular_intensity_ = -1;
    int u_specular_shininess_ = -1;
    int u_model_view_ = -1;
    int u_base_alpha_ = -1;
    int u_lift_strength_ = -1;
    int u_rim_strength_ = -1;
    int u_rim_power_ = -1;
    int u_band_layer_tilt_ = -1;
    int u_up_view_ = -1;
    int u_layer_coord_ = -1;
    // Attribute locations
    int a_position_ = -1;
    int a_normal_ = -1;
    int a_color_ = -1;
    int u_use_vertex_color_ = -1;
    int u_color_scale_ = -1;

    // ====== FBO State ======

    GLFramebufferHandle fbo_;
    GLRenderbufferHandle color_rbo_;
    GLRenderbufferHandle depth_rbo_;
    int fbo_width_ = 0;
    int fbo_height_ = 0;

    // ====== Output Buffer (LVGL thread only) ======

    lv_draw_buf_t* draw_buf_ = nullptr;
    int draw_buf_width_ = 0;
    int draw_buf_height_ = 0;
    /// draw_buf_'s pixel bytes, for memory_report() from either thread.
    std::atomic<size_t> draw_buf_bytes_{0};
    /// The frame last taken from the worker; its buffer goes back on the next take.
    RenderFrame taken_frame_;
    /// scene_gen_ of the frame in draw_buf_.
    uint64_t shown_gen_ = 0;
    /// Bumped by install_frame(); read through frame_version().
    uint32_t frame_version_ = 0;

    // ====== Viewport ======

    int viewport_width_ = 800;
    int viewport_height_ = 480;
    bool interaction_mode_ = false;
    /// The scene and frame the last moving render drew, so the other draw
    /// events of the same refresh blit it instead of drawing it again.
    CachedRenderState moving_state_;
    uint64_t moving_epoch_ = 0;
    bool moving_frame_valid_ = false;
    /// Half resolution, once a gesture's frame needed it, for the rest of the gesture.
    bool moving_half_res_held_ = false;

    // ====== Geometry ======

    std::unique_ptr<RibbonGeometry> geometry_;
    std::atomic<bool> has_geometry_{false}; ///< geometry_ != nullptr, readable without the lock
    const RibbonGeometry* active_geometry_ = nullptr;
    std::string current_filename_;

    std::vector<LayerVBO> layer_vbos_;
    /// geometry_->moving_mesh uploaded whole once the main upload finishes.
    /// Indexed by the same layer numbers as layer_vbos_ (the mesh keeps the
    /// original layer indices), so pass_ranges addresses both identically.
    std::vector<LayerVBO> moving_vbos_;
    std::atomic<bool> geometry_uploaded_{false};
    /// VBOs of released geometry, freed by the worker's next step inside the GL context.
    std::vector<LayerVBO> retired_vbos_;
    size_t upload_next_layer_ = 0;   ///< Next layer to upload (incremental)
    size_t upload_total_layers_ = 0; ///< Total layers needing upload

    /// Reads the upload flag and selection sets without a GL context.
    friend class GCodeGLESRendererTestAccess;

    /// LVGL thread: draw_buf_ holds a finished frame drawn with `mvp`, and it
    /// is what the widget shows until the next one.
    void latch_shown_image(const glm::mat4& mvp, int width, int height);
    glm::mat4 frame_mvp_{1.0f}; ///< MVP of the last setup_frame()
    // The image on screen: LVGL thread only.
    glm::mat4 shown_mvp_{1.0f};
    int shown_width_ = 0;
    int shown_height_ = 0;
    bool has_shown_image_ = false;

    // ====== Configuration ======

    GCodeColorPalette palette_; ///< Tool color palette for per-vertex coloring

    /// geometry_->color_palette exactly as the builder produced it, captured the
    /// first time set_tool_color_overrides() writes into it. Empty means "no
    /// override has been applied to the CURRENT geometry", so it is reset
    /// whenever the geometry is replaced or released - it describes that
    /// palette and no other. Guarded by palette_mutex_.
    std::vector<uint32_t> baked_color_palette_;

    /// moving_mesh->color_palette as the builder produced it, under the same
    /// lifecycle as baked_color_palette_. The mesh's palette is its own (only
    /// exterior features built it), so the slicer colors sit at different
    /// indices than the main geometry's and it cannot share the snapshot.
    /// Guarded by palette_mutex_.
    std::vector<uint32_t> mesh_baked_palette_;

    /// Selection colors from ui_xml/gcode_tokens.xml, refreshed in reset_colors().
    /// The defaults cover a frame drawn before that first refresh, and the
    /// headless tests, which register no tokens.
    selection::Palette sel_palette_;
    mutable std::mutex palette_mutex_; ///< Guards geometry color palette reads/writes
    glm::vec4 filament_color_{kDefaultFilamentColor};
    float specular_intensity_ = kDefaultSpecularIntensity;
    float specular_shininess_ = kDefaultSpecularShininess;
    bool debug_face_colors_ = false;
    bool show_travels_ = false;
    bool show_extrusions_ = true;
    int layer_start_ = -1;
    int layer_end_ = -1;
    std::string highlighted_object_;
    /// Excluded + highlighted names and the memoized order-independent highlight
    /// hash the frame-skip comparator reads. See gcode_selection_state.h.
    SelectionState selection_;
    lv_opa_t global_opacity_ = LV_OPA_COVER;

    // ====== Ghost / Progress ======

    int progress_layer_ = -1;
    lv_opa_t ghost_opacity_ = kDefaultGhostOpacity;
    GhostRenderMode ghost_render_mode_ = kDefaultGhostRenderMode;
    float content_offset_y_percent_ = 0.0f;

    // ====== Frame Skip ======

    bool frame_dirty_ = true;
    /// Bumped with every mark_frame_dirty(): frame_dirty_ is consumed by the
    /// still path, so the moving path compares epochs instead.
    uint64_t scene_epoch_ = 0;
    void mark_frame_dirty();

    /// Per-vertex palette colors (true) or one filament color for the whole
    /// model (false). Tools drawn from different palette entries always win:
    /// the single color is then only the color of tools the file named none
    /// for, and the builder baked a fallback for those into the palette.
    bool draws_vertex_colors(const RibbonGeometry* geometry) const;
    /// Bumped (under state_mutex_) whenever the geometry is set or released or
    /// the cached frame is cleared: a frame stamped with an older value
    /// describes a scene that is gone and is never shown.
    std::atomic<uint64_t> scene_gen_{0};
    /// Folds one measured submission into the smoothed rate. With `publish`, the
    /// rate also sizes the next file's moving mesh: only still slices publish,
    /// since a half-resolution moving frame overstates a full-resolution one.
    void record_rate(size_t triangles, float elapsed_ms, bool publish);
    size_t triangles_rendered_ = 0;

    // ====== Time-sliced refinement ======

    enum class JobPhase { Solid, Ghost, Overlays, Done };
    struct RefineJob {
        bool active = false;
        bool incremental = false;
        bool first_slice = true;
        JobPhase phase = JobPhase::Done;
        int next_layer = 0;
        int solid_start = 0;
        int solid_end = -1; ///< inclusive
        int ghost_start = 0;
        int ghost_end = -1; ///< inclusive
        int progress_layer = -1;
        int solid_end_limit = -1; ///< an Extend never runs past the job's last drawn layer
        int slices = 0;
        float max_slice_ms = 0.0f;
        size_t flushes_at_start = 0; ///< draw_batch_.flushes() when the job started
        std::chrono::steady_clock::time_point started;
    };
    RefineJob job_;
    CachedRenderState job_scene_;       ///< scene the running or last finished job was drawn for
    bool have_complete_image_ = false;  ///< draw_buf_ holds a finished still image of job_scene_
    float gpu_rate_tris_per_ms_ = 0.0f; ///< smoothed measured throughput; 0 = unmeasured
    size_t uploaded_triangles_ = 0;     ///< sum of layer_vbos_ triangles
    size_t mesh_triangles_ = 0;         ///< sum of moving_vbos_ triangles; 0 = no mesh

    CachedRenderState snapshot_state(const GCodeCamera& camera) const;
    bool setup_frame(const GCodeCamera& camera, float scale, bool clear, glm::mat4& mvp,
                     glm::mat4& mvp_dequant, const RibbonGeometry& geom);
    /// Upload geometry_->moving_mesh into moving_vbos_ and free its CPU
    /// buffers. No-op when no mesh was built.
    void upload_moving_mesh();
    void pass_ranges(int& draw_start, int& draw_end, int& solid_end, int& ghost_start,
                     bool& ghosting) const;
    void start_job(bool incremental, const CachedRenderState& scene);
    bool run_slice(const ParsedGCodeFile& gcode, const GCodeCamera& camera);
    void cancel_job();

    // ====== Readback Buffer (persistent to avoid per-frame allocation) ======

    std::vector<uint8_t> readback_buf_;

    helix::gcode::RenderMemoryReport memory_report_locked() const;

    mutable std::mutex state_mutex_;
    /// Declared last: destroyed first, but the destructor stops it explicitly
    /// before tearing GL down.
    GCodeRenderWorker worker_;
};

} // namespace gcode
} // namespace helix

#endif // ENABLE_GLES_3D
