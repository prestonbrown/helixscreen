// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_widget_ref.h"

#include "async_lifetime_guard.h"
#include "core/subject.h"
#include "core/timer_guard.h"
#include "i_moonraker_api.h"
#include "lvgl.h"
#include "moonraker_types.h"
#include "overlay_base.h"
#include "subject_managed_panel.h"
#include "thumbnail_cache.h"
#include "timelapse_playback.h"
#include "timelapse_thumbnailer.h"

#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace helix::timelapse {
class LanVideoShare;
}

class TimelapseVideosOverlay : public OverlayBase {
  public:
    explicit TimelapseVideosOverlay(helix::IMoonrakerAPI* api);
    ~TimelapseVideosOverlay() override;

    void init_subjects() override;
    lv_obj_t* create(lv_obj_t* parent) override;
    void register_callbacks() override;

    [[nodiscard]] const char* get_name() const override {
        return "Timelapse Videos";
    }
    [[nodiscard]] const char* xml_component() const override {
        return "timelapse_videos_overlay";
    }
    bool destroy_on_close() const override {
        return true;
    }

    void on_activate() override;
    void on_deactivating(DeactivateReason reason) override;
    void cleanup() override;

    void set_api(helix::IMoonrakerAPI* api) {
        api_ = api;
    }

    /**
     * @brief What a tap on a video does: play it, or offer it to a phone
     *
     * Follows helix::timelapse::choose_video_open_action(): the in-app player
     * when ffmpeg is installed and the board can decode, else a QR code of the
     * video's URL, else a toast saying there is neither. Every entry point that
     * opens a video comes through here.
     */
    void open_video(const std::string& filename);

    /// Play one video in the in-app player, downloading it first when
    /// Moonraker is on another host.
    void play_video(const std::string& filename);

  protected:
    void before_show() override;

  private:
    struct VideoEntry {
        std::string filename;
        std::string file_info; // "12.4 MB · Mar 12"
        uint64_t size = 0;
        double modified = 0.0;
        bool needs_frame = false; ///< no companion preview; a frame is extracted instead
    };

    void fetch_frame_info();
    void fetch_timelapse_root();
    void fetch_video_list();
    void populate_video_grid(const std::vector<FileInfo>& files);
    /// The cover-fit target for @p card's image area, after a layout pass.
    helix::ThumbnailTarget measure_thumbnail_target(lv_obj_t* card);
    void load_thumbnail_for_card(lv_obj_t* card, VideoEntry& video,
                                 const std::set<std::string>& available_files);
    void clear_video_grid();
    /// The live card showing @p filename, or nullptr once the grid has moved on.
    [[nodiscard]] lv_obj_t* find_card(const std::string& filename) const;
    void show_card_thumbnail(lv_obj_t* card, const std::string& lvbin_path);

    /// A video with no companion preview: its cached extracted frame, or queue
    /// an ffmpeg extraction when helix::timelapse::should_extract_thumbnail() allows.
    void load_extracted_thumbnail(lv_obj_t* card, const VideoEntry& video);
    struct ExtractJob {
        std::string filename;
        std::string key;         ///< helix::timelapse::extracted_thumbnail_key()
        bool root_known = false; ///< the path came from Moonraker's root, not the default
    };
    void run_next_extraction();
    void finish_extraction(const ExtractJob& job, const std::string& lvbin_path);

    void detect_playback_capability();
    /// What choose_video_open_action() decides on for @p filename on this host.
    [[nodiscard]] helix::timelapse::VideoOpenInputs open_inputs(const std::string& filename) const;
    /// Adopt Moonraker's "timelapse" root from a server.files.roots answer.
    void apply_timelapse_root(const std::vector<FileRoot>& roots);
    /// Moonraker has answered (or failed to answer) where its timelapse root is:
    /// local paths are final, so frames missed at the default path are retried.
    void settle_timelapse_root();
    /// Where a same-host player opens `filename`: under the reported root,
    /// or the stock data_path layout until one is reported.
    [[nodiscard]] std::string local_video_path(const std::string& filename) const;

    void confirm_delete(const std::string& filename);

    /// Play remote @p filename read by range from the printer; download it
    /// instead when it cannot be streamed.
    void stream_video(const std::string& filename);

    /// The player could not stream @p filename from the printer at @p base_url:
    /// download it, now when the library shows, else as soon as it shows again,
    /// unless the printer is no longer that one.
    void download_after_stream(const std::string& base_url, const std::string& filename);

    /// True while the connected printer is the one at @p base_url.
    [[nodiscard]] bool still_on_printer(const std::string& base_url) const;

    /// A new range reader on @p filename, or null once the printer is no
    /// longer the one at @p base_url.
    std::unique_ptr<helix::IFileRangeReader> reopen_range_reader(const std::string& base_url,
                                                                 const std::string& filename);

    /// Where remote videos are copied before they play.
    [[nodiscard]] static std::string download_dir();
    /// Copy @p filename from the remote Moonraker to @p dest_path, showing
    /// progress and a Cancel, then play the copy.
    void start_download(const std::string& filename, const std::string& dest_path,
                        uint64_t listed_size);
    /// Stops the running download, if any, and hides its progress row.
    void cancel_download();
    /// Clears the progress row; the download it showed is over.
    void end_download();

    /// Moonraker's own URL for @p filename as a phone on the LAN would reach
    /// it; "" when there is none. A phone Moonraker does not trust gets a 401 there.
    [[nodiscard]] std::string phone_url_for(const std::string& filename) const;
    /// The URL to hand a phone for @p filename: this screen relaying it when it
    /// can, which needs no trust from Moonraker, else phone_url_for().
    std::string phone_share_url(const std::string& filename);
    /// The QR modal for @p filename saying @p message, or @p no_url_toast when
    /// no URL can be built.
    void show_phone_fallback(const std::string& filename, const std::string& message,
                             const std::string& no_url_toast);

    static void on_card_clicked(lv_event_t* e);
    static void on_card_long_pressed(lv_event_t* e);

    friend struct TimelapseVideosOverlayTestAccess;

    helix::IMoonrakerAPI* api_;
    std::vector<VideoEntry> videos_;
    bool has_ffmpeg_ = false;        ///< thumbnails can be extracted from videos
    bool decoder_available_ = false; ///< the in-app player can decode here
    bool stream_available_ = false;  ///< the in-app player can decode a stream here
    /// A video the player handed back, for on_activate(): the printer's base URL and the file.
    std::optional<std::pair<std::string, std::string>> pending_download_;
    bool board_can_decode_ = false;
    bool is_local_moonraker_ = false;
    std::string timelapse_root_; ///< Moonraker's "timelapse" root on disk, when reported
    std::string lan_ipv4_;       ///< This machine's LAN address, read at each activation
    /// The video last offered to a phone, relayed until it sits idle or
    /// another takes its place; and the printer it came from.
    std::unique_ptr<helix::timelapse::LanVideoShare> phone_share_;
    std::string phone_share_base_url_;

    std::deque<ExtractJob> extract_queue_;
    bool extract_busy_ = false;
    std::set<std::string> extract_pending_; ///< keys queued or running; never queued twice
    uint64_t extract_seq_ = 0;              ///< numbers each job's temporary frame file
    bool timelapse_root_known_ = false;     ///< see settle_timelapse_root()            ///< an
                                            ///< extraction is running; the next waits for it
    std::set<std::string> extract_failed_;  ///< keys that gave no frame; not retried this run

    helix::AsyncLifetimeGuard thumb_lifetime_;

    lv_obj_t* video_grid_container_ = nullptr;

    SubjectManager subjects_;
    /// 1 = the listing came back with no video: the empty state replaces the grid
    helix::Subject videos_empty_subject_{};
    /// What each card's badge shows: 0 none, 1 play here, 2 watch on a phone
    helix::Subject tap_badge_subject_{};
    /// 1 while a remote video downloads: shows the progress row
    helix::Subject download_active_subject_{};
    /// 0-100 of the running download
    helix::Subject download_progress_subject_{};
    helix::Subject download_status_subject_{};
    char download_status_buf_[96] = {};

    /// The running download's cancel flag; null when none runs. A completion
    /// whose flag is no longer this one belongs to a download already ended.
    std::shared_ptr<std::atomic<bool>> download_cancel_;

    void on_ui_destroyed() override {
        thumb_lifetime_.invalidate();
        video_grid_container_ = nullptr;
    }

    std::string pending_delete_filename_;
    helix::ui::WidgetRef delete_confirmation_dialog_;

    /// Every card's thumbnail size: its image area, measured when the grid is built.
    helix::ThumbnailTarget card_thumb_target_;
};

TimelapseVideosOverlay& get_global_timelapse_videos();
void init_global_timelapse_videos(helix::IMoonrakerAPI* api);
void open_timelapse_videos();

namespace helix::ui {

/**
 * @brief Open the timelapse browser on a specific video and play it
 *
 * The browser is pushed first so the user lands on the library either way;
 * playback then starts when a player exists, and a toast says so when none
 * does. A no-op (with a log line) on builds without the viewer.
 */
void open_timelapse_video(const std::string& filename);

/// False on builds compiled without the viewer (HELIX_HAS_TIMELAPSE_VIEWER=0),
/// where every open_* entry point is inert.
bool timelapse_viewer_available();

} // namespace helix::ui
