// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_overlay_timelapse_videos.h"

#include "helix_plugin_installer.h"
#include "host_identity.h"

#if HELIX_HAS_TIMELAPSE_VIEWER

#include "ui_callback_helpers.h"
#include "ui_error_reporting.h"
#include "ui_format_utils.h"
#include "ui_gradient_canvas.h"
#include "ui_info_qr_modal.h"
#include "ui_modal.h"
#include "ui_notification.h"
#include "ui_utils.h"

#include "app_globals.h"
#include "display_manager.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/parsers/lv_xml_responsive_grid_parser.h"
#include "http_executor.h"
#include "lv_draw_buf_guard.h"
#include "lvgl/src/others/translation/lv_translation.h"
#include "printer_state.h"
#include "static_panel_registry.h"
#include "system/process_runner.h"
#include "system/run_capture.h"
#include "theme_manager.h"
#include "thumbnail_cache.h"
#include "thumbnail_processor.h"
#include "thumbnail_rules.h"
#include "timelapse_state.h"
#include "timelapse_thumbnailer.h"
#include "ui/ui_widget_helpers.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

// Where a same-host Moonraker keeps its videos when server.files.roots has not
// answered yet (or names no timelapse root): the stock data_path layout.
static constexpr const char* kTimelapseDataSubpath = "printer_data/timelapse/";

// A player still running this long after launch has opened its window.
static constexpr int kPlayerWatchMs = 2000;
static constexpr uint32_t kPlayerWatchPollMs = 100;
// One frame from a local file; a run this long is a stuck ffmpeg.
static constexpr int kFrameExtractTimeoutSec = 10;

static std::string default_timelapse_dir() {
    const char* home = getenv("HOME");
    return std::string(home ? home : "/root") + "/" + kTimelapseDataSubpath;
}

// ============================================================================
// GLOBAL INSTANCE
// ============================================================================

TimelapseVideosOverlay& get_global_timelapse_videos() {
    auto* instance = helix::lazy_global_if_exists<TimelapseVideosOverlay>();
    if (!instance) {
        spdlog::error(
            "[Timelapse Videos] get_global_timelapse_videos() called before initialization!");
        throw std::runtime_error("TimelapseVideosOverlay not initialized");
    }
    return *instance;
}

void init_global_timelapse_videos(helix::IMoonrakerAPI* api) {
    helix::lazy_global<TimelapseVideosOverlay>("TimelapseVideosOverlay", api);
    spdlog::trace("[Timelapse Videos] TimelapseVideosOverlay initialized");
}

/// True when the overlay was pushed.
static bool show_timelapse_videos() {
    spdlog::debug("[Timelapse Videos] Opening timelapse videos overlay");
    return get_global_timelapse_videos().show(lv_display_get_screen_active(nullptr));
}

void open_timelapse_videos() {
    show_timelapse_videos();
}

void helix::ui::open_timelapse_video(const std::string& filename) {
    if (!show_timelapse_videos()) {
        return;
    }
    get_global_timelapse_videos().open_video(filename);
}

bool helix::ui::timelapse_viewer_available() {
    return true;
}

// ============================================================================
// CONSTRUCTOR
// ============================================================================

TimelapseVideosOverlay::TimelapseVideosOverlay(helix::IMoonrakerAPI* api) : api_(api) {}

// ============================================================================
// LIFECYCLE
// ============================================================================

void TimelapseVideosOverlay::register_callbacks() {
    register_xml_callbacks({
        {"on_timelapse_render_now",
         [](lv_event_t*) {
             auto& self = get_global_timelapse_videos();
             if (!self.api_) {
                 spdlog::warn("[{}] Render requested but no API available", self.get_name());
                 return;
             }
             spdlog::info("[{}] Rendering timelapse...", self.get_name());
             self.api_->timelapse().render_timelapse(
                 []() { spdlog::info("[Timelapse Videos] Render started successfully"); },
                 [](const MoonrakerError& error) {
                     spdlog::error("[Timelapse Videos] Render failed: {}", error.message);
                 });
         }},
    });
}

lv_obj_t* TimelapseVideosOverlay::create(lv_obj_t* parent) {
    if (!OverlayBase::create(parent)) {
        return nullptr;
    }

    video_grid_container_ =
        helix::ui::find_required(overlay_root_, "video_grid_container", get_name());
    video_grid_empty_ = helix::ui::find_required(overlay_root_, "video_grid_empty", get_name());

    return overlay_root_;
}

void TimelapseVideosOverlay::on_activate() {
    OverlayBase::on_activate();
    spdlog::debug("[{}] on_activate() - fetching video list", get_name());
    detect_playback_capability();
    fetch_timelapse_root();
    fetch_frame_info();
    fetch_video_list();

    // Register render-complete callback to auto-refresh the video list
    // when a new timelapse render finishes (picks up new video + companion thumbnail)
    auto tok = lifetime_.token();
    helix::TimelapseState::instance().set_on_render_complete(
        [this, tok](const std::string& filename) {
            spdlog::info("[Timelapse Videos] Render complete for '{}', refreshing list", filename);
            tok.defer([this]() { fetch_video_list(); });
        });
}

void TimelapseVideosOverlay::on_deactivating(DeactivateReason) {
    clear_video_grid();

    // Unregister render-complete callback to avoid dangling references
    helix::TimelapseState::instance().set_on_render_complete(nullptr);

    spdlog::debug("[{}] on_deactivating()", get_name());
}

void TimelapseVideosOverlay::cleanup() {
    // The grid's cards composited this gradient in the last refresh; drain
    // before freeing.
    helix::safe_draw_buf_destroy(cached_gradient_, "tl_grad");
    cached_gradient_w_ = 0;
    cached_gradient_h_ = 0;
    spdlog::debug("[{}] cleanup()", get_name());
    OverlayBase::cleanup();
}

void TimelapseVideosOverlay::ensure_gradient_cache(int32_t card_width, int32_t card_height) {
    bool dark = theme_manager_is_dark_mode();
    if (cached_gradient_ && cached_gradient_w_ == card_width && cached_gradient_h_ == card_height &&
        cached_gradient_dark_ == dark) {
        return;
    }
    // clear_video_grid() has already removed the cards that referenced the old
    // gradient; an in-flight blend of it may remain on the render thread.
    helix::safe_draw_buf_destroy(cached_gradient_, "tl_grad");
    cached_gradient_ = ui_gradient_canvas_create_buf(card_width, card_height, dark, 0);
    cached_gradient_w_ = card_width;
    cached_gradient_h_ = card_height;
    cached_gradient_dark_ = dark;
}

// ============================================================================
// VIDEO LIST FETCHING
// ============================================================================

void TimelapseVideosOverlay::fetch_frame_info() {
    if (!api_)
        return;

    auto tok = lifetime_.token();
    api_->timelapse().get_last_frame_info(
        [tok](const LastFrameInfo& info) {
            tok.defer("TimelapseVideosOverlay::fetch_frame_info", [info]() {
                auto& tl = helix::TimelapseState::instance();
                lv_subject_set_int(tl.get_frame_count_subject(), info.frame_count);
                spdlog::debug("[Timelapse Videos] Frame info: {} frames", info.frame_count);
            });
        },
        [](const MoonrakerError& err) {
            spdlog::warn("[Timelapse Videos] Failed to get frame info: {}", err.message);
        });
}

void TimelapseVideosOverlay::fetch_video_list() {
    if (!api_) {
        spdlog::debug("[{}] No API available", get_name());
        return;
    }

    auto tok = lifetime_.token();

    api_->files().list_files(
        "timelapse", "", false,
        [this, tok](const std::vector<FileInfo>& files) {
            tok.defer([this, files]() { populate_video_grid(files); });
        },
        [tok](const MoonrakerError& error) {
            spdlog::error("[Timelapse Videos] Failed to fetch video list: {}", error.message);
            // A printer with no timelapse folder answers with an error, which stays quiet.
            if (error.type == MoonrakerErrorType::TIMEOUT) {
                tok.defer("TimelapseVideosOverlay::list_timed_out",
                          []() { NOTIFY_ERROR(lv_tr("Failed to refresh file list")); });
            }
        });
}

// ============================================================================
// VIDEO GRID MANAGEMENT
// ============================================================================

static constexpr int kCardDefaultHeight = 220;

TimelapseCardDimensions TimelapseVideosOverlay::calculate_card_dimensions() {
    TimelapseCardDimensions dims{0, kCardDefaultHeight};

    if (!video_grid_container_ || !overlay_root_) {
        spdlog::debug("[{}] Cannot calculate dimensions: container or root is null", get_name());
        return dims;
    }

    // Force layout so dimensions are computed
    lv_obj_update_layout(overlay_root_);

    // Get overlay total height
    lv_coord_t overlay_height = lv_obj_get_height(overlay_root_);

    // Get header height (first child of overlay_root, from overlay_panel)
    lv_obj_t* header = lv_obj_get_child(overlay_root_, 0);
    lv_coord_t header_height = header ? lv_obj_get_height(header) : 56;

    // Get overlay_content padding
    lv_obj_t* content = helix::ui::find_required(overlay_root_, "overlay_content", get_name());
    lv_coord_t content_pad_top = content ? lv_obj_get_style_pad_top(content, LV_PART_MAIN) : 0;
    lv_coord_t content_pad_bottom =
        content ? lv_obj_get_style_pad_bottom(content, LV_PART_MAIN) : 0;

    // Check if render section is visible and get its height
    lv_obj_t* render_section =
        helix::ui::find_required(overlay_root_, "render_section", get_name());
    lv_coord_t render_height = 0;
    if (render_section && !lv_obj_has_flag(render_section, LV_OBJ_FLAG_HIDDEN)) {
        render_height = lv_obj_get_height(render_section);
    }

    // Grid container top padding
    lv_coord_t grid_pad_top = lv_obj_get_style_pad_top(video_grid_container_, LV_PART_MAIN);

    // Content row gap (between render section and grid)
    lv_coord_t content_gap = content ? lv_obj_get_style_pad_row(content, LV_PART_MAIN) : 0;

    // Available height for video grid
    lv_coord_t available_height = overlay_height - header_height - content_pad_top -
                                  content_pad_bottom - render_height - grid_pad_top - content_gap;

    // Card gap from grid container
    int card_gap = lv_obj_get_style_pad_row(video_grid_container_, LV_PART_MAIN);

    // Calculate card height for 2 rows
    int bottom_margin = card_gap / 2;
    int row_height = (available_height - bottom_margin) / 2;
    dims.card_height = row_height - card_gap;

    // Clamp to reasonable range
    dims.card_height = std::max(dims.card_height, 120);
    dims.card_height = std::min(dims.card_height, 280);

    spdlog::debug("[{}] Height calc: overlay={} - header={} - content_pad({}+{}) - "
                  "render={} - grid_pad={} - gap={} = available={}, card_height={}",
                  get_name(), overlay_height, header_height, content_pad_top, content_pad_bottom,
                  render_height, grid_pad_top, content_gap, available_height, dims.card_height);

    // The grid's columns decide the width; the gradient buffer is sized per cell.
    dims.card_width = lv_xml_responsive_grid_get_fit(video_grid_container_).col_w;
    spdlog::debug("[{}] Card layout: card={}x{}", get_name(), dims.card_width, dims.card_height);
    return dims;
}

void TimelapseVideosOverlay::populate_video_grid(const std::vector<FileInfo>& files) {
    clear_video_grid();
    videos_.clear();

    // Filter to video files only and build entries
    for (const auto& file : files) {
        if (!helix::timelapse::is_video_file(file.filename)) {
            continue;
        }
        VideoEntry entry;
        entry.filename = file.filename;
        entry.size = file.size;
        entry.modified = file.modified;
        entry.file_info = helix::ui::format_file_size(static_cast<size_t>(file.size)) +
                          " \xC2\xB7 " +
                          helix::ui::format_short_date(static_cast<time_t>(file.modified));
        videos_.push_back(std::move(entry));
    }

    // Sort newest first
    std::sort(videos_.begin(), videos_.end(),
              [](const VideoEntry& a, const VideoEntry& b) { return a.modified > b.modified; });

    spdlog::info("[{}] Found {} timelapse videos", get_name(), videos_.size());

    if (videos_.empty()) {
        // Show empty state, hide grid
        if (video_grid_container_) {
            lv_obj_add_flag(video_grid_container_, LV_OBJ_FLAG_HIDDEN);
        }
        if (video_grid_empty_) {
            lv_obj_remove_flag(video_grid_empty_, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }

    // Show grid, hide empty state
    if (video_grid_container_) {
        lv_obj_remove_flag(video_grid_container_, LV_OBJ_FLAG_HIDDEN);
    }
    if (video_grid_empty_) {
        lv_obj_add_flag(video_grid_empty_, LV_OBJ_FLAG_HIDDEN);
    }

    if (!video_grid_container_)
        return;

    // Calculate responsive card dimensions to fit 2 rows on screen
    lv_obj_update_layout(overlay_root_);
    auto dims = calculate_card_dimensions();

    // Build set of available files for companion thumbnail lookup
    std::set<std::string> available_files;
    for (const auto& file : files) {
        available_files.insert(file.filename);
    }

    // Invalidate stale thumbnail callbacks from previous grid population
    thumb_lifetime_.invalidate();

    for (auto& video : videos_) {
        // The badge says what a tap does: play here, or hand the video to a phone.
        const auto action =
            helix::timelapse::choose_video_open_action(can_play_, phone_url_for(video.filename));
        const char* badge_icon =
            action == helix::timelapse::VideoOpenAction::Play ? "play" : "qrcode_scan";
        const char* badge_hidden =
            action == helix::timelapse::VideoOpenAction::NoPlayerToast ? "true" : "false";
        const char* attrs[] = {"filename",     video.filename.c_str(),
                               "file_info",    video.file_info.c_str(),
                               "badge_icon",   badge_icon,
                               "badge_hidden", badge_hidden,
                               nullptr};

        lv_obj_t* card = static_cast<lv_obj_t*>(
            lv_xml_create(video_grid_container_, "timelapse_video_card", attrs));

        if (!card) {
            spdlog::warn("[{}] Failed to create card for '{}'", get_name(), video.filename);
            continue;
        }

        lv_obj_set_height(card, dims.card_height);

        // Apply shared gradient buffer to card
        ensure_gradient_cache(dims.card_width, dims.card_height);
        lv_obj_t* gradient_bg = helix::ui::find_required(card, "gradient_bg", get_name());
        if (gradient_bg && cached_gradient_) {
            lv_image_set_src(gradient_bg, cached_gradient_);
        }

        // Store filename in user_data for click handler (owned copy, freed on
        // LV_EVENT_DELETE by the helper). L069: the card root is a ui_card, i.e.
        // a plain lv_obj_create'd object — the XML engine never touches
        // user_data — so the slot is ours. On allocation failure the card simply
        // carries no filename and its handlers no-op, instead of crashing.
        if (!helix::ui::set_owned_user_string(card, video.filename)) {
            spdlog::warn("[{}] Could not attach filename to card for '{}'", get_name(),
                         video.filename);
        }

        // NOTE: lv_obj_add_event_cb used here (not XML event_cb) because each dynamically
        // created card needs per-instance user_data (filename) that XML bindings can't provide.
        lv_obj_add_event_cb(card, on_card_clicked, LV_EVENT_CLICKED, this);
        lv_obj_add_event_cb(card, on_card_long_pressed, LV_EVENT_LONG_PRESSED, this);

        // Load thumbnail (companion image) or show placeholder
        load_thumbnail_for_card(card, video, available_files);
    }
}

void TimelapseVideosOverlay::load_thumbnail_for_card(lv_obj_t* card, VideoEntry& video,
                                                     const std::set<std::string>& available_files) {
    const std::string& filename = video.filename;
    lv_obj_t* thumbnail = helix::ui::find_required(card, "thumbnail", get_name());
    lv_obj_t* no_thumb_icon = helix::ui::find_required(card, "no_thumbnail_icon", get_name());

    // The preview beside the video in the "timelapse" root, as Moonraker lists it.
    const std::string companion =
        helix::timelapse::find_companion_thumbnail(filename, available_files);
    if (companion.empty()) {
        spdlog::debug("[{}] No companion thumbnail for '{}'", get_name(), filename);
        if (no_thumb_icon) {
            lv_obj_remove_flag(no_thumb_icon, LV_OBJ_FLAG_HIDDEN);
        }
        if (thumbnail) {
            lv_obj_add_flag(thumbnail, LV_OBJ_FLAG_HIDDEN);
        }
        video.needs_frame = true;
        load_extracted_thumbnail(card, video);
        return;
    }

    // Build the relative path for Moonraker download: "timelapse/<companion>"
    // ThumbnailCache's fetch goes through api->download_thumbnail, which expects
    // a relative path under ".thumbnails/". For timelapse files, we use the
    // transfers API directly since these aren't gcode thumbnails.

    auto target = helix::ThumbnailProcessor::get_target_for_display(helix::ThumbnailSize::Card);

    // Check if already cached (synchronous, fast path). The request-shaped
    // lookup is the same query as get_if_optimized(key, target) — timelapse
    // companions have no Moonraker mtime to validate against, so
    // source_modified stays 0.
    ThumbnailRequest req;
    req.key = filename;
    req.source = helix::ThumbnailSource::Timelapse;
    req.target = target;

    auto& cache = get_thumbnail_cache();
    std::string cached = cache.get_if_cached(req);
    if (!cached.empty()) {
        spdlog::debug("[{}] Thumbnail cache hit for '{}'", get_name(), filename);
        if (thumbnail) {
            lv_image_set_src(thumbnail, cached.c_str());
            lv_obj_remove_flag(thumbnail, LV_OBJ_FLAG_HIDDEN);
        }
        if (no_thumb_icon) {
            lv_obj_add_flag(no_thumb_icon, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }

    // Not cached -- download the companion file, pre-scale, and update
    if (!api_) {
        if (no_thumb_icon) {
            lv_obj_remove_flag(no_thumb_icon, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }

    // Show placeholder while loading
    if (no_thumb_icon) {
        lv_obj_remove_flag(no_thumb_icon, LV_OBJ_FLAG_HIDDEN);
    }

    std::string filename_copy = filename;

    // Download the companion thumbnail via the timelapse file root, keyed by
    // the Timelapse cache id so the pre-scaled .bin lands where req looks.
    // The companion .jpg is accessible at "timelapse/<companion>" via Moonraker's
    // file download endpoint. The cache's own fetch cannot be used here: it goes
    // through download_thumbnail, which prefixes ".thumbnails/". For timelapse
    // companions we need a direct download approach.

    // Download companion to a temp location, then save to cache and pre-scale
    std::string dest_path = app_get_runtime_dir() + "/helix_timelapse_thumb_" + companion;
    auto tok = lifetime_.token();
    auto thumb_tok = thumb_lifetime_.token();
    const std::string cache_key = helix::thumbnail_cache_id(req.source, req.key);

    api_->transfers().download_file_to_path(
        "timelapse", companion, dest_path,
        [this, tok, thumb_tok, dest_path, cache_key, target,
         filename_copy](const std::string& /*path*/) {
            // L081_OK: skips the file read for a dead overlay; only locals until the defer.
            if (tok.expired_no_lvgl() || thumb_tok.expired_no_lvgl())
                return;

            // Read the downloaded file into memory for ThumbnailProcessor
            FILE* f = fopen(dest_path.c_str(), "rb");
            if (!f) {
                spdlog::warn("[Timelapse Videos] Failed to open downloaded thumbnail: {}",
                             dest_path);
                return;
            }

            fseek(f, 0, SEEK_END);
            auto fsize = ftell(f);
            fseek(f, 0, SEEK_SET);

            if (fsize <= 0 || fsize > 10 * 1024 * 1024) {
                fclose(f);
                unlink(dest_path.c_str());
                return;
            }

            std::vector<uint8_t> data(static_cast<size_t>(fsize));
            size_t read = fread(data.data(), 1, data.size(), f);
            fclose(f);
            unlink(dest_path.c_str());

            if (read != data.size())
                return;

            // Pre-scale via ThumbnailProcessor (runs on worker thread)
            helix::ThumbnailProcessor::instance().process_async(
                data, cache_key, target,
                [this, tok, thumb_tok, filename_copy](const std::string& lvbin_path) {
                    thumb_tok.defer([this, tok, filename_copy, lvbin_path]() {
                        if (tok.expired() || !video_grid_container_)
                            return;

                        show_card_thumbnail(find_card(filename_copy), lvbin_path);
                    });
                },
                [filename_copy](const std::string& error) {
                    spdlog::warn("[Timelapse Videos] Failed to process thumbnail for '{}': {}",
                                 filename_copy, error);
                });
        },
        [companion](const MoonrakerError& error) {
            spdlog::debug("[Timelapse Videos] Failed to download companion '{}': {}", companion,
                          error.message);
        });
}

void TimelapseVideosOverlay::clear_video_grid() {
    // Queued thumbnails find their card by filename among the live children,
    // so none reaches a card cleared here.
    if (video_grid_container_) {
        helix::ui::safe_clean_children(video_grid_container_);
    }
    videos_.clear();
    for (const auto& job : extract_queue_) {
        extract_pending_.erase(job.key);
    }
    extract_queue_.clear();
}

lv_obj_t* TimelapseVideosOverlay::find_card(const std::string& filename) const {
    if (!video_grid_container_) {
        return nullptr;
    }
    uint32_t count = lv_obj_get_child_count(video_grid_container_);
    for (uint32_t i = 0; i < count; i++) {
        lv_obj_t* child = lv_obj_get_child(video_grid_container_, static_cast<int32_t>(i));
        const char* stored_name = helix::ui::get_owned_user_string(child);
        if (stored_name && filename == stored_name) {
            return child;
        }
    }
    return nullptr;
}

void TimelapseVideosOverlay::show_card_thumbnail(lv_obj_t* card, const std::string& lvbin_path) {
    if (!card) {
        return;
    }
    lv_obj_t* thumb = helix::ui::find_required(card, "thumbnail", get_name());
    lv_obj_t* icon = helix::ui::find_required(card, "no_thumbnail_icon", get_name());
    if (thumb) {
        lv_image_set_src(thumb, lvbin_path.c_str());
        lv_obj_remove_flag(thumb, LV_OBJ_FLAG_HIDDEN);
    }
    if (icon) {
        lv_obj_add_flag(icon, LV_OBJ_FLAG_HIDDEN);
    }
}

// ============================================================================
// THUMBNAILS EXTRACTED FROM THE VIDEO
// ============================================================================

void TimelapseVideosOverlay::load_extracted_thumbnail(lv_obj_t* card, const VideoEntry& video) {
    ThumbnailRequest req;
    req.key = helix::timelapse::extracted_thumbnail_key(video.filename, video.size, video.modified);
    req.source = helix::ThumbnailSource::Timelapse;
    req.target = helix::ThumbnailProcessor::get_target_for_display(helix::ThumbnailSize::Card);

    std::string cached = get_thumbnail_cache().get_if_cached(req);
    if (!cached.empty()) {
        show_card_thumbnail(card, cached);
        return;
    }

    helix::timelapse::ThumbnailExtractInputs in;
    in.has_companion = false;
    in.ffmpeg_available = has_ffmpeg_;
    in.moonraker_local = is_local_moonraker_;
    in.print_active =
        lv_subject_get_int(get_printer_state().print_state().get_print_active_subject()) != 0;
    in.already_failed = extract_failed_.count(req.key) != 0;
    if (!helix::timelapse::should_extract_thumbnail(in) || extract_pending_.count(req.key) != 0) {
        return;
    }
    extract_pending_.insert(req.key);
    extract_queue_.push_back({video.filename, req.key});
    run_next_extraction();
}

/// One frame of @p input as a JPEG at @p output: the last, else the first.
/// BLOCKING: runs ffmpeg, so only on a worker.
static bool extract_video_frame(const std::string& input, const std::string& output) {
    for (auto frame :
         {helix::timelapse::ExtractFrame::Last, helix::timelapse::ExtractFrame::First}) {
        unlink(output.c_str());
        helix::CommandResult result = helix::run_process(
            helix::timelapse::ffmpeg_extract_args(input, output, frame), kFrameExtractTimeoutSec);
        struct stat st {};
        if (result.succeeded() && stat(output.c_str(), &st) == 0 && st.st_size > 0) {
            return true;
        }
    }
    unlink(output.c_str());
    return false;
}

void TimelapseVideosOverlay::run_next_extraction() {
    // One ffmpeg at a time: the printer's few cores also run Klipper.
    if (extract_busy_ || extract_queue_.empty()) {
        return;
    }
    ExtractJob job = extract_queue_.front();
    extract_queue_.pop_front();
    extract_busy_ = true;
    job.root_known = timelapse_root_known_;

    const std::string input = local_video_path(job.filename);
    // Its own file: a job that outlives the view cannot overwrite the next one's frame.
    const std::string output =
        app_get_runtime_dir() + "/helix_timelapse_frame_" + std::to_string(++extract_seq_) + ".jpg";
    const std::string cache_key =
        helix::thumbnail_cache_id(helix::ThumbnailSource::Timelapse, job.key);
    const auto target =
        helix::ThumbnailProcessor::get_target_for_display(helix::ThumbnailSize::Card);
    // The object's lifetime, not the view's: leaving the overlay mid-job must
    // still deliver the finish, or extract_busy_ never clears.
    auto tok = object_lifetime_.token();
    spdlog::debug("[{}] Extracting a thumbnail from {}", get_name(), input);

    helix::http::HttpExecutor::fast().submit([this, tok, job, input, output, cache_key, target]() {
        if (!extract_video_frame(input, output)) {
            tok.defer("TimelapseVideosOverlay::extract_failed",
                      [this, job]() { finish_extraction(job, {}); });
            return;
        }
        helix::ThumbnailProcessor::instance().process_file_async(
            output, cache_key, target,
            [this, tok, job, output](const std::string& lvbin_path) {
                unlink(output.c_str());
                tok.defer("TimelapseVideosOverlay::extract_done",
                          [this, job, lvbin_path]() { finish_extraction(job, lvbin_path); });
            },
            [this, tok, job, output](const std::string&) {
                unlink(output.c_str());
                tok.defer("TimelapseVideosOverlay::extract_failed",
                          [this, job]() { finish_extraction(job, {}); });
            });
    });
}

void TimelapseVideosOverlay::finish_extraction(const ExtractJob& job,
                                               const std::string& lvbin_path) {
    extract_busy_ = false;
    extract_pending_.erase(job.key);
    if (lvbin_path.empty()) {
        // Before Moonraker names its timelapse root the path is the stock
        // layout's guess; that miss is retried once the root is known.
        if (!job.root_known) {
            spdlog::debug("[{}] No frame from {} at the default path; retrying once the "
                          "timelapse root is known",
                          get_name(), job.filename);
        } else if (extract_failed_.insert(job.key).second) {
            spdlog::debug("[{}] No thumbnail could be extracted from {}", get_name(), job.filename);
        }
    } else {
        spdlog::debug("[{}] Extracted thumbnail for {}", get_name(), job.filename);
        show_card_thumbnail(find_card(job.filename), lvbin_path);
    }
    run_next_extraction();
}

// ============================================================================
// PLAYBACK CAPABILITY
// ============================================================================

void TimelapseVideosOverlay::detect_playback_capability() {
    // Cache detection results: player availability doesn't change at runtime
    static bool detected = false;
    static bool cached_can_play = false;
    static bool cached_has_ffmpeg = false;
    static std::string cached_player;

    if (!detected) {
        detected = true;
        auto on_path = [](const char* program) {
            int exit_code = -1;
            return !helix::run_capture(std::string("which ") + program + " 2>/dev/null", exit_code)
                        .empty();
        };

        // Check for available players (only once per process)
        for (const char* player : {"mpv", "ffplay"}) {
            if (on_path(player)) {
                cached_player = player;
                break;
            }
        }
        const DisplayManager* dm = DisplayManager::instance();
        const DisplayBackend* backend = dm ? dm->backend() : nullptr;
        cached_can_play = helix::timelapse::external_player_can_show(
            !cached_player.empty(),
            backend && helix::ui::display_hosts_other_windows(backend->type()));
        cached_has_ffmpeg = on_path("ffmpeg");
    }

    can_play_ = cached_can_play;
    has_ffmpeg_ = cached_has_ffmpeg;
    player_command_ = cached_player;

    // Remote vs same-host playback path follows the live connection verdict
    // (moonraker_is_remote subject).
    is_local_moonraker_ = !get_printer_state().is_moonraker_remote();
    lan_ipv4_ = helix::select_lan_ipv4(helix::local_interface_ips());

    spdlog::info("[{}] Playback capability: can_play={} player='{}' ffmpeg={} local={} "
                 "lan_ip='{}'",
                 get_name(), can_play_, player_command_, has_ffmpeg_, is_local_moonraker_,
                 lan_ipv4_);
}

// ============================================================================
// VIDEO PLAYBACK
// ============================================================================

void TimelapseVideosOverlay::fetch_timelapse_root() {
    // Only same-host playback opens the file by path; a remote host streams it.
    if (!api_ || !is_local_moonraker_) {
        return;
    }
    auto tok = lifetime_.token();
    api_->files().get_file_roots(
        [this, tok](const std::vector<FileRoot>& roots) {
            tok.defer([this, roots]() { apply_timelapse_root(roots); });
        },
        [this, tok](const MoonrakerError& error) {
            spdlog::debug("[Timelapse Videos] server.files.roots unavailable: {}", error.message);
            tok.defer([this]() { settle_timelapse_root(); });
        });
}

void TimelapseVideosOverlay::apply_timelapse_root(const std::vector<FileRoot>& roots) {
    std::string path = helix::readable_root_path(roots, "timelapse");
    if (path.empty()) {
        spdlog::debug("[{}] No timelapse root reported; using {}", get_name(),
                      default_timelapse_dir());
    } else {
        timelapse_root_ = path;
        spdlog::debug("[{}] Timelapse root: {}", get_name(), timelapse_root_);
    }
    settle_timelapse_root();
}

void TimelapseVideosOverlay::settle_timelapse_root() {
    if (timelapse_root_known_) {
        return;
    }
    timelapse_root_known_ = true;
    // A frame missed at the guessed default path gets another try at the real one.
    for (const auto& video : videos_) {
        if (video.needs_frame) {
            if (lv_obj_t* card = find_card(video.filename)) {
                load_extracted_thumbnail(card, video);
            }
        }
    }
}

std::string TimelapseVideosOverlay::local_video_path(const std::string& filename) const {
    std::string dir = timelapse_root_.empty() ? default_timelapse_dir() : timelapse_root_;
    if (dir.back() != '/') {
        dir += '/';
    }
    return dir + filename;
}

std::string TimelapseVideosOverlay::phone_url_for(const std::string& filename) const {
    if (!api_) {
        return {};
    }
    return helix::timelapse::phone_video_url(api_->get_http_base_url(), filename, lan_ipv4_);
}

void TimelapseVideosOverlay::open_video(const std::string& filename) {
    const std::string url = phone_url_for(filename);
    switch (helix::timelapse::choose_video_open_action(can_play_, url)) {
    case helix::timelapse::VideoOpenAction::Play:
        play_video(filename);
        return;
    case helix::timelapse::VideoOpenAction::PhoneQr:
        spdlog::info("[{}] No video player on this host; offering {} to a phone", get_name(),
                     filename);
        show_phone_fallback(filename,
                            lv_tr("This printer has no video player. Scan the code with your "
                                  "phone to watch the timelapse."),
                            lv_tr("No video player on this printer"));
        return;
    case helix::timelapse::VideoOpenAction::NoPlayerToast:
        spdlog::warn("[{}] No video player on this host and no LAN address for a phone; "
                     "cannot open {}",
                     get_name(), filename);
        ui_notification_warning(lv_tr("No video player on this printer"));
        return;
    }
}

void TimelapseVideosOverlay::show_phone_fallback(const std::string& filename,
                                                 const std::string& message,
                                                 const std::string& no_url_toast) {
    const std::string url = phone_url_for(filename);
    if (url.empty()) {
        ui_notification_warning(no_url_toast.c_str());
        return;
    }
    helix::ui::InfoQrModal::Config config;
    config.icon = "qrcode_scan";
    config.title = lv_tr("Watch on Your Phone");
    config.message = message;
    config.url = url;
    config.url_text = url;
    if (!helix::ui::InfoQrModal::show_owned(std::move(config))) {
        spdlog::warn("[{}] QR modal failed to open for {}", get_name(), filename);
        ui_notification_warning(no_url_toast.c_str());
    }
}

void TimelapseVideosOverlay::launch_player(const std::vector<std::string>& args,
                                           const std::string& filename) {
    auto watch = helix::timelapse::spawn_watched_player(args, kPlayerWatchMs);
    if (!watch) {
        spdlog::error("[{}] Could not start {}: {}", get_name(), args.front(), strerror(errno));
        ui_notification_warning(lv_tr("Video player failed to start"));
        return;
    }
    player_watches_.push_back({*watch, filename});
    if (!player_watch_timer_.get()) {
        player_watch_timer_.reset(lv_timer_create(
            [](lv_timer_t* t) {
                static_cast<TimelapseVideosOverlay*>(lv_timer_get_user_data(t))
                    ->poll_player_watches();
            },
            kPlayerWatchPollMs, this));
    }
}

void TimelapseVideosOverlay::poll_player_watches() {
    for (auto it = player_watches_.begin(); it != player_watches_.end();) {
        const auto poll = helix::timelapse::poll_player_watch(it->watch);
        if (poll.state == helix::timelapse::PlayerWatchState::Pending) {
            ++it;
            continue;
        }
        if (poll.state == helix::timelapse::PlayerWatchState::Exited &&
            helix::timelapse::player_exit_failed(poll.wait_status)) {
            const std::string how = helix::timelapse::describe_wait_status(poll.wait_status);
            spdlog::warn("[{}] Video player for {} quit right after launch ({})", get_name(),
                         it->filename, how);
            show_phone_fallback(
                it->filename,
                fmt::format(lv_tr("The video player could not start on this printer ({}). Scan "
                                  "the code with your phone to watch the timelapse."),
                            how),
                fmt::format(lv_tr("Video player failed to start ({})"), how));
        }
        it = player_watches_.erase(it);
    }
    if (player_watches_.empty()) {
        player_watch_timer_.reset();
    }
}

void TimelapseVideosOverlay::play_video(const std::string& filename) {
    if (!can_play_ || player_command_.empty()) {
        spdlog::warn("[{}] No video player available", get_name());
        return;
    }

    if (is_local_moonraker_) {
        // Local: the file is on this filesystem, under Moonraker's own root
        // when it told us where that is.
        std::string path = local_video_path(filename);
        auto args = helix::timelapse::build_player_args(player_command_, path);
        spdlog::info("[{}] Playing local video: {} {}", get_name(), args[0], path);
        launch_player(args, filename);
    } else {
        // Remote: download to /tmp then play
        if (!api_)
            return;

        // Ensure temp directory exists
        std::string timelapse_dir = app_get_runtime_dir() + "/helix_timelapse";
        mkdir(timelapse_dir.c_str(), 0755);

        auto tok = lifetime_.token();
        std::string player = player_command_;

        spdlog::info("[{}] Downloading remote video '{}' for playback", get_name(), filename);

        std::string dest_path = timelapse_dir + "/" + filename;

        api_->transfers().download_file_to_path(
            "timelapse", filename, dest_path,
            [this, tok, dest_path, player, filename](const std::string& /*path*/) {
                tok.defer([this, dest_path, player, filename]() {
                    auto args = helix::timelapse::build_player_args(player, dest_path);
                    spdlog::info("[{}] Playing downloaded video: {} {}", get_name(), args[0],
                                 dest_path);
                    launch_player(args, filename);
                });
            },
            [](const MoonrakerError& error) {
                spdlog::error("[Timelapse Videos] Failed to download video: {}", error.message);
            });
    }
}

// ============================================================================
// DELETE CONFIRMATION
// ============================================================================

void TimelapseVideosOverlay::confirm_delete(const std::string& filename) {
    pending_delete_filename_ = filename;

    std::string message = fmt::format(lv_tr("Delete {}?"), filename);

    // The modal closes itself on a button press and deletes itself after any
    // close, so every path here nulls the stored handle rather than hiding the
    // dialog; cancel and dismissal also clear the staged filename so it cannot
    // leak into a later delete.
    auto drop_staged = [this] {
        delete_confirmation_dialog_ = nullptr;
        pending_delete_filename_.clear();
    };
    helix::ui::ConfirmOptions opts;
    opts.on_cancel = drop_staged;
    opts.on_dismiss = drop_staged;
    opts.owner_token = lifetime_.token();
    delete_confirmation_dialog_ = helix::ui::modal_confirm(
        lv_tr("Delete Video"), message.c_str(), ModalSeverity::Warning, lv_tr("Delete"),
        [this] {
            delete_confirmation_dialog_ = nullptr;
            if (!helix::lazy_global_if_exists<TimelapseVideosOverlay>() || !api_ ||
                pending_delete_filename_.empty()) {
                pending_delete_filename_.clear();
                return;
            }

            std::string full_path = "timelapse/" + pending_delete_filename_;
            auto tok = lifetime_.token();

            spdlog::info("[Timelapse Videos] Deleting video: {}", pending_delete_filename_);

            api_->files().delete_file(
                full_path,
                [this, tok]() {
                    tok.defer([this]() {
                        spdlog::info("[Timelapse Videos] Video deleted, refreshing list");
                        fetch_video_list();
                    });
                },
                [](const MoonrakerError& error) {
                    spdlog::error("[Timelapse Videos] Failed to delete video: {}", error.message);
                });

            pending_delete_filename_.clear();
        },
        opts);
}

// ============================================================================
// STATIC EVENT HANDLERS
// ============================================================================

void TimelapseVideosOverlay::on_card_clicked(lv_event_t* e) {
    auto* self = static_cast<TimelapseVideosOverlay*>(lv_event_get_user_data(e));
    if (!self)
        return;

    lv_obj_t* target = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
    const char* filename = helix::ui::get_owned_user_string(target);
    if (!filename)
        return;

    spdlog::debug("[Timelapse Videos] Card clicked: {}", filename);
    self->open_video(filename);
}

void TimelapseVideosOverlay::on_card_long_pressed(lv_event_t* e) {
    auto* self = static_cast<TimelapseVideosOverlay*>(lv_event_get_user_data(e));
    if (!self)
        return;

    lv_obj_t* target = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
    const char* filename = helix::ui::get_owned_user_string(target);
    if (!filename)
        return;

    spdlog::debug("[Timelapse Videos] Card long-pressed: {}", filename);
    // The hold acts, so its release is not also a tap that plays the video.
    helix::ui::end_press(e);
    self->confirm_delete(filename);
}

#else // !HELIX_HAS_TIMELAPSE_VIEWER

// Compiled-out build (HELIX_HAS_TIMELAPSE_VIEWER=0): no video list/download/
// playback UI on this target — capture-control (settings, render, save-frames)
// stays available via ITimelapseAPI, only the viewing overlay is stubbed.
// Player-process spawning (fork/exec) and HTTP video transfer code are absent.

#include "static_panel_registry.h"

#include <spdlog/spdlog.h>

#include <memory>

TimelapseVideosOverlay& get_global_timelapse_videos() {
    return *helix::lazy_global_if_exists<TimelapseVideosOverlay>();
}

void init_global_timelapse_videos(IMoonrakerAPI* api) {
    helix::lazy_global<TimelapseVideosOverlay>("TimelapseVideosOverlay", api);
    spdlog::debug("[Timelapse Videos] Compiled out (HELIX_HAS_TIMELAPSE_VIEWER=0)");
}

void open_timelapse_videos() {
    spdlog::debug("[Timelapse Videos] Compiled out (HELIX_HAS_TIMELAPSE_VIEWER=0); ignoring");
}

void helix::ui::open_timelapse_video(const std::string& filename) {
    spdlog::debug("[Timelapse Videos] Compiled out (HELIX_HAS_TIMELAPSE_VIEWER=0); ignoring {}",
                  filename);
}

bool helix::ui::timelapse_viewer_available() {
    return false;
}

TimelapseVideosOverlay::TimelapseVideosOverlay(IMoonrakerAPI* api) : api_(api) {}

lv_obj_t* TimelapseVideosOverlay::create(lv_obj_t*) {
    return nullptr;
}

void TimelapseVideosOverlay::on_activate() {
    OverlayBase::on_activate();
}

void TimelapseVideosOverlay::on_deactivating(DeactivateReason) {}

void TimelapseVideosOverlay::cleanup() {
    OverlayBase::cleanup();
}

void TimelapseVideosOverlay::play_video(const std::string&) {}

void TimelapseVideosOverlay::apply_timelapse_root(const std::vector<FileRoot>&) {}

std::string TimelapseVideosOverlay::local_video_path(const std::string& filename) const {
    return filename;
}

#endif // HELIX_HAS_TIMELAPSE_VIEWER
