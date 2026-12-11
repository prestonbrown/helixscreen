// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "async_lifetime_guard.h"
#include "core/observer_guard.h"
#include "printer_image_filament.h"

#include <cstddef>
#include <functional>
#include <lvgl.h>
#include <optional>
#include <string>

namespace helix::ui {

/// An exact-size cached copy of the printer picture, so no redraw scales the
/// full-resolution decode. One instance per image surface (the home widget,
/// the print status printer tile). Cache entries are keyed (source, w, h) by
/// prerendered_images and pruned there.
///
/// Main thread only. A cache miss generates the copy on HttpExecutor::fast(),
/// once per cache path however many instances ask for it; the result returns
/// to each asker on the main thread through its lifetime guard, so a destroyed
/// owner or a cancel() drops it.
class ExactSizeImage {
  public:
    /// The image widget as the owner's tree has it now; nullptr when it has none.
    /// Looked up again when a generation lands, since a rebuild can replace it.
    using ImageLookup = std::function<lv_obj_t*()>;
    /// Points the image at `lvgl_path`. The home widget sets the src directly;
    /// the print status tile publishes it through its bound subject.
    using SetSource = std::function<void(lv_obj_t* img, const std::string& lvgl_path)>;

    ExactSizeImage(const char* log_tag, ImageLookup image, SetSource set_src,
                   std::function<void()> request_refresh = {});
    ~ExactSizeImage();
    ExactSizeImage(const ExactSizeImage&) = delete;
    ExactSizeImage& operator=(const ExactSizeImage&) = delete;

    /// Shows the cached copy of `source` for the image's declared size, when one
    /// is on disk. False when the image has no size yet or nothing is cached.
    bool show_cached(const std::string& source);
    /// Shows `source` itself, CONTAIN-scaled into the image.
    void show_scaled(const std::string& source);
    /// Starts generating the copy for the declared size when none is cached;
    /// the scaled source stays on screen until it lands, so nothing blanks.
    void generate_if_missing(const std::string& source);
    /// show_cached(), else show_scaled() and generate_if_missing(). Repeated
    /// for the same source and size, it touches neither the disk nor the widget.
    /// True when the exact copy is on screen.
    bool apply(const std::string& source);

    /// The image was rewritten under the same path or the tree was rebuilt:
    /// the next call shows and checks again.
    void forget_displayed();
    /// Drops the in-flight generation's result (owner teardown, tree destroyed).
    /// The worker still finishes and writes its entry for the next attach, and
    /// a request refused while it ran is generated too, with no result.
    void cancel();

    /// How many generations this process has started.
    static size_t generations_started();

  private:
    friend class ExactSizeImageTestAccess;
    void show_exact(lv_obj_t* img, const std::string& lvgl_path);
    void on_generated(const std::string& source, const std::string& cache_path,
                      const PrinterImageFilamentPalette& palette, int gen_w, int gen_h,
                      bool generated);
    void watch_filament();
    void refresh_filament();
    void update_filament_palette(const PrinterImageFilamentPalette& next);
    /// Prunes the cache, keeping every file an instance shows or a worker writes.
    static void prune_cache();

    const char* log_tag_;
    ImageLookup image_;
    SetSource set_src_;
    std::function<void()> request_refresh_;
    /// The source the owner asked for last; a generation for another is stale.
    std::string source_;
    /// What the image was last pointed at, so a repeat does not invalidate it.
    std::string displayed_path_;
    std::string displayed_source_;
    /// The cache file the image points at, kept until show_scaled() replaces
    /// it; forget_displayed() leaves it, since the widget still shows it.
    std::string shown_cache_file_;
    bool palette_refresh_pending_ = false;
    /// The (source, size) apply() last resolved, and whether that was a hit.
    std::string applied_source_;
    int32_t applied_w_ = 0;
    int32_t applied_h_ = 0;
    bool applied_exact_ = false;
    PrinterImageFilamentPalette applied_palette_{};
    /// One generation at a time: every relayout or navigation back asks again.
    bool inflight_ = false;
    ObserverGuard filament_observer_;
    bool starting_filament_watch_ = false;
    PrinterImageFilamentPalette palette_{};
    /// The latest request refused while a generation ran. The running one's
    /// result asks again, or cancel() hands it to the worker.
    struct Deferred {
        std::string source;
        std::string cache_path;
        int w = 0;
        int h = 0;
        PrinterImageFilamentPalette palette{};
    };
    std::optional<Deferred> deferred_;
    helix::AsyncLifetimeGuard lifetime_;
};

} // namespace helix::ui
