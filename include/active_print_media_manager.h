// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "async_lifetime_guard.h"
#include "core/observer_guard.h"
#include "core/timer_guard.h"
#include "i_moonraker_api.h"
#include "printer_print_state.h"
#include "thumbnail_cache.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace helix {
class PrinterState;
} // namespace helix

namespace helix {

/**
 * @brief Where the currently published print thumbnail path came from
 *
 * "A path is present" and "there is nothing left to fetch" are different
 * questions, and conflating them is what turns a wrong thumbnail into a
 * permanent one: the recovery ladder (backoff retries, notify_filelist_changed,
 * notify_klippy_ready) all key off "are we done".
 *
 * - None:    nothing published for the current file yet.
 * - PreSet:  an externally supplied path (USB / embedded G-code, via
 *            PrintStartController). Skips the thumbnail FETCH — never disarms
 *            RECOVERY.
 * - Fetched: this manager completed a load for the current file. The only
 *            state that disarms recovery.
 */
enum class ThumbnailOrigin { None, PreSet, Fetched };

/**
 * @brief Manages display info for the active print (thumbnail, display filename)
 *
 * Decouples shared print media from PrintStatusPanel so that:
 * 1. HomePanel always has current data (regardless of which panels are open)
 * 2. Thread-safe LVGL updates via helix::ui::queue_update()
 * 3. Single point of truth for filename resolution and thumbnail loading
 *
 * Thread Safety:
 * - set_api() must be called from main thread only
 * - Observer callbacks from PrinterState trigger on main thread (LVGL observer)
 * - All lv_subject updates are deferred to main thread via helix::ui::queue_update()
 *
 * Initialization order: PrinterState -> ActivePrintMediaManager -> Panels
 */
class ActivePrintMediaManager {
  public:
    explicit ActivePrintMediaManager(PrinterState& printer_state);
    ~ActivePrintMediaManager();

    /**
     * @brief Path published when the current file has no thumbnail
     *
     * This manager is the sole writer of print_thumbnail_path, and it never
     * publishes the empty string — "there is no thumbnail" is said with an
     * explicit image. See PrinterPrintState::no_thumbnail_placeholder() for why
     * the empty string is not merely untidy but unsafe to hand a consumer.
     */
    static const char* no_thumbnail_placeholder() {
        return PrinterPrintState::no_thumbnail_placeholder();
    }

    // Non-copyable
    ActivePrintMediaManager(const ActivePrintMediaManager&) = delete;
    ActivePrintMediaManager& operator=(const ActivePrintMediaManager&) = delete;

    /**
     * @brief Set the IMoonrakerAPI instance for thumbnail downloads
     *
     * Must be called before thumbnail loading will work. Also registers the
     * persistent Moonraker method callbacks (notify_filelist_changed /
     * notify_klippy_ready) used to re-trigger thumbnail loads that failed
     * because Moonraker hadn't finished scanning the file yet.
     *
     * @param api Pointer to IMoonrakerAPI (can be nullptr to disable)
     */
    void set_api(IMoonrakerAPI* api);

    /**
     * @brief Set the thumbnail path directly (bypasses Moonraker API lookup)
     *
     * Call this when starting a print with a pre-extracted thumbnail
     * (e.g., from USB drive or embedded in G-code). This sets the thumbnail
     * path subject directly without going through the Moonraker metadata API.
     *
     * The caller must supply the identity: this runs at print-start-confirmed
     * time, which can precede the Moonraker print_stats update, so the manager
     * has no reliable filename of its own to attribute the path to. Pass the
     * print's full path, the original name when a rewritten temp file is printed.
     *
     * @param for_file Gcode filename this thumbnail is for (e.g., "usb/model.gcode")
     * @param path Path to the thumbnail file (e.g., "/tmp/helix/thumbnails/extracted.png")
     */
    void set_thumbnail_path(const std::string& for_file, const std::string& path);

  private:
    /// The ONLY place this manager writes print_thumbnail_path. Every publish
    /// routes through here so the "never empty" invariant has a single
    /// enforcement point rather than one guard per consumer.
    void publish_thumbnail(const std::string& for_file, const std::string& path);

    void process_filename(const char* raw_filename);
    /// Show a print whose file has no name yet: no display name, the placeholder.
    void publish_unknown_identity();
    void load_thumbnail_for_file(const std::string& filename);

    /**
     * @brief Drop the current print's identity without touching the subjects
     *
     * Resets the override, the idempotence key and thumbnail_origin_ - a stale
     * ThumbnailOrigin::PreSet skips the thumbnail fetch (#526). Leaves the
     * published subjects alone so an incoming filename repopulates them without
     * a blank flash.
     */
    void release_identity();

    // Bounded thumbnail retry (metadata/thumbnail fetch failures)
    // Moonraker may not have finished scanning a just-uploaded file when the
    // print starts (OrcaSlicer upload-and-print), so the first metadata query
    // can fail or return no thumbnails. Each failure schedules a one-shot
    // lv_timer retry with backoff (2s, 5s, 10s, 20s, then 30s) up to
    // kMaxThumbnailAttempts total attempts per filename. If the print ends
    // (empty filename) while a retry is pending, last_effective_filename_ is
    // intentionally preserved (see process_filename), so the retry may still
    // late-fill the preserved display info — intended, and bounded by the cap.

    /// Backoff delay for the given retry number (1-based: first retry = 1).
    static uint32_t retry_delay_ms(int retry_number);
    /// Schedule a retry for @p filename (main thread only). No-ops if the
    /// filename is no longer current, a retry is already pending, or
    /// @p max_retries retries have already been scheduled.
    void schedule_thumbnail_retry(const std::string& filename,
                                  int max_retries = kMaxThumbnailAttempts - 1);
    /// Cancel any pending retry timer and clear retry bookkeeping filename.
    void cancel_thumbnail_retry();

    /**
     * @brief Give the media load a fresh retry budget when the print starts
     *
     * The commit-time attempt can run before Moonraker has scanned the file.
     * Its failures consume the bounded retry ladder, and no other path refunds
     * it, so without this a job whose pre-start block outlasts the ladder shows
     * layers 0/0 for its entire duration.
     */
    void rearm_media_if_incomplete();
    /// The archive plate printing (printing_archive_plate()) is not the one the
    /// last load described the active .3mf job from.
    [[nodiscard]] bool printing_plate_changed() const;
    /// Load the active job's media again, for the plate now known to print.
    void reload_for_printing_plate();
    /// Start the active job's media load over with a fresh retry budget.
    void restart_media_load();
    /// Body of the retry timer: re-validates filename + generation, then reloads.
    void on_retry_timer_fired();
    static void retry_timer_cb(lv_timer_t* timer);

    // External re-trigger (Moonraker notifications)
    void register_moonraker_listeners();
    void unregister_moonraker_listeners();
    /// Main-thread handler for notify_filelist_changed (fields pre-parsed on
    /// the WebSocket thread into plain strings).
    void handle_filelist_changed(const std::string& action, const std::string& item_path,
                                 const std::string& source_path);
    /// Reset retry state and reload the thumbnail for the current filename
    /// if one is set and the thumbnail hasn't successfully loaded yet.
    void retrigger_thumbnail_load(const char* reason);

    /// True when the published thumbnail path was produced for @p filename and
    /// is non-empty — i.e. the fetch for that file can be skipped. Reads the
    /// identity PrinterState stores alongside the path, so a leftover from a
    /// different print never counts. Main thread only.
    [[nodiscard]] bool has_thumbnail_for(const std::string& filename);

    /// Success callback shared by every path that completes a thumbnail load
    /// for @p filename — the metadata fetch and the gcode-header self-serve
    /// sites: publishes on the main thread and marks the load Fetched, which
    /// is the only state that disarms the retry ladder and the Moonraker
    /// re-triggers. Build on the main thread, hand to a marshalling fetch.
    ThumbnailCache::SuccessCallback fetched_thumbnail_callback(const std::string& filename,
                                                               ThumbnailLoadContext ctx);

    /// Error callback for one step of a thumbnail load: warns that @p what failed
    /// and schedules a retry, unless a newer load has superseded @p ctx. Runs
    /// @p before_retry, when given, between the two. Build on the main thread, hand
    /// to any worker: the callback copies the message and marshals itself.
    std::function<void(const std::string&)>
    retry_after_error(const char* tag, const std::string& filename, ThumbnailLoadContext ctx,
                      std::string what, std::function<void()> before_retry = nullptr);

    /// Self-serve the active print's thumbnail from the gcode header — the
    /// one route for every metadata failure shape (error response, record
    /// with no thumbnails, retry ladder exhausted). A failed extraction is
    /// remembered in a one-entry negative cache so retries, the give-up path,
    /// and re-arms never re-download the header for a file that has nothing
    /// embedded. Main thread only.
    void self_serve_from_gcode(const std::string& filename, const std::string& gcode_path,
                               const ThumbnailLoadContext& ctx);

    /// The plate of @p archive (the active job's file) that is printing, by
    /// print_3mf::printing_plate(); nullopt when the printer picked it.
    [[nodiscard]] std::optional<int> printing_archive_plate(const std::string& archive) const;

    /// Describe the active job from plate @p plate of @p archive instead of the
    /// printer's metadata, which describes the plate the printer picks by
    /// default: the plate's predicted time, materials and, unless
    /// @p skip_thumbnail, its render. A failed read retries like a failed
    /// metadata fetch. Main thread only.
    void describe_archive_plate(const std::string& filename, const std::string& archive, int plate,
                                const ThumbnailLoadContext& ctx, bool skip_thumbnail);

    /// Tell the per-material Z offset which material the print's start macro is
    /// given, reading it from the file's start call where that is the only
    /// source. @p metadata is null when Moonraker could not give it. Main
    /// thread only.
    void note_start_material(const std::string& gcode_path, const FileMetadata* metadata);

    /// One read of the part of a file that holds its print start call.
    struct StartMaterialRead {
        std::string gcode_path;
        /// Stands in when the file has no start call; unset when unknown.
        std::optional<std::string> first_filament;
        uint64_t offset = 0;
        size_t length = 0;
        /// The window is placed on the file's first commands, so a start call
        /// missing from it is missing from the file.
        bool covers_start = false;
        int retries_left = 1;
        uint32_t generation = 0;
    };
    /// A read that keeps failing, or that may have stopped short of the start
    /// call, leaves the material unknown rather than guessed.
    void read_start_material(const StartMaterialRead& read);
    /// The load the current read belongs to. Its own counter: the thumbnail
    /// ladder moves thumbnail_load_generation_ within one file's load.
    uint32_t start_material_generation_ = 0;

    PrinterState& printer_state_;
    IMoonrakerAPI* api_ = nullptr;
    ObserverGuard print_filename_observer_;
    ObserverGuard preparing_epoch_observer_;
    ObserverGuard print_identity_observer_;
    /// The last identity acted on was a printer-announced start's unknown one.
    bool identity_unknown_ = false;
    std::string last_effective_filename_;
    /// The filename print_stats last reported, before identity resolution: a
    /// plate extracted from a .3mf names its plate only there.
    std::string last_raw_filename_;
    std::string last_loaded_thumbnail_filename_;
    /// The archive plate the last load described the job from; nullopt: the metadata.
    std::optional<int> described_plate_;
    bool last_was_empty_ = false; ///< Prevents repeated "empty filename" log spam

    /// Max total metadata/thumbnail load attempts per filename (1 initial + 9 retries).
    static constexpr int kMaxThumbnailAttempts = 10;

    /// Lower retry cap for the success-with-empty-thumbnails leg: a metadata
    /// record can briefly lack thumbnails mid-scan, but the common cause is a
    /// file sliced WITHOUT thumbnails — a permanent condition where the full
    /// ladder would just burn RPCs. Late-scan cases beyond this are covered by
    /// the notify_filelist_changed / notify_klippy_ready re-triggers.
    static constexpr int kMaxEmptyThumbnailRetries = 2;
    /// Retries after a fetched thumbnail failed to decode (ESP32 PSRAM shortage).
    /// On retry_delay_ms()'s ladder they land about 2, 7, 17, 37 and 67s after
    /// the first failure, by which point boot has settled and PSRAM freed up.
    static constexpr int kMaxDecodeRetries = 5;

    helix::ui::LvglTimerGuard retry_timer_; ///< Pending one-shot retry (empty when none)
    int thumbnail_retry_count_ = 0;         ///< Retries scheduled for the current filename
    std::string retry_filename_;            ///< Filename the pending retry is for
    uint32_t retry_generation_ = 0;         ///< Load generation the pending retry belongs to

    /// Provenance of the published thumbnail path for the current filename.
    /// Only ThumbnailOrigin::Fetched disarms the retry ladder and the Moonraker
    /// re-triggers; a PreSet path skips the fetch with recovery still armed.
    ThumbnailOrigin thumbnail_origin_ = ThumbnailOrigin::None;

    /// Filename whose gcode-header extraction already failed PERMANENTLY
    /// (header read, nothing embedded — see kGcodeThumbnailNoneEmbedded).
    /// Transient failures never populate this: on a broken-metadata fork the
    /// extracted header is the only thumbnail source, so a WiFi blip must not
    /// park the print on the placeholder. One entry is enough — there is one
    /// active file. A stale entry for a previous file never matches, any
    /// completed load clears it, and a new print clears it (the file may have
    /// been re-sliced with thumbnails).
    std::string self_serve_failed_for_;

    /// Filename with a gcode-header extraction currently in flight. The flag
    /// suppresses SAME-TURN duplicates: the error body's serve followed by
    /// the give-up branch's serve, and reload re-entry while one is live.
    /// A retry firing mid-download deliberately REPLACES the in-flight
    /// download (load_thumbnail_for_file clears this on entry): the older
    /// extraction's success would be dropped as stale regardless, and the
    /// cache drops superseded successes without invoking either callback, so
    /// a flag that survived its generation would strand. Ceiling, accepted:
    /// one replacement header download per rung, bounded by the ladder
    /// length, and only when a download outlasts the retry backoff.
    std::string self_serve_pending_for_;

    IMoonrakerAPI* listener_api_ = nullptr; ///< API the method callbacks are registered on
    std::string filelist_handler_name_;
    std::string klippy_ready_handler_name_;

    /// Generation counter for stale-callback detection. Owned by the
    /// ThumbnailLoadContext that load_thumbnail_for_file() creates per load:
    /// creating the context bumps this on the main thread, and every deferred
    /// apply asks that context whether it is still current instead of comparing
    /// by hand. Atomic because the context is captured by background-thread
    /// callbacks (the check itself always runs on the main thread via tok.defer).
    /// Distinct from retry_generation_, which pins a scheduled retry to the load
    /// that asked for it rather than gating an in-flight callback.
    std::atomic<uint32_t> thumbnail_load_generation_{0};

    /// Async callback safety guard. Invalidated on destruction, so any in-flight
    /// background-thread callback that marshals back via tok.defer() no-ops if the
    /// manager has been torn down (soft restart / reconnect).
    helix::AsyncLifetimeGuard lifetime_;

    friend class ActivePrintMediaManagerTestAccess;
};

/**
 * @brief Initialize the global ActivePrintMediaManager singleton
 *
 * Must be called after init_printer_state_subjects() and before panels
 * that depend on print_display_filename/print_thumbnail_path subjects.
 */
void init_active_print_media_manager();

/**
 * @brief Destroy the ActivePrintMediaManager singleton for soft restart
 *
 * Releases the observer guard and destroys the instance. Must be called
 * BEFORE PrinterState::deinit_subjects() to avoid dangling observer pointers.
 */
void deinit_active_print_media_manager();

/**
 * @brief Get the global ActivePrintMediaManager instance
 *
 * @return Reference to the singleton instance
 * @throws std::runtime_error if called before init_active_print_media_manager()
 */
ActivePrintMediaManager& get_active_print_media_manager();

} // namespace helix
