// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

/**
 * @file printer_dashboard_model.h
 * @brief What the multi-printer dashboard shows for each printer, as pure logic.
 *
 * A PeerStatus is what one printer's watch connection has heard so far; the
 * functions below turn it into a tile: its state, the order tiles go in, how
 * many fit on screen and how much detail each tile carries. No LVGL, no
 * Config, no threads.
 */

#include "json_fwd.h"
#include "print_job_state.h"

#include <cstddef>
#include <string>
#include <vector>

namespace helix::dashboard {

/// Whether the dashboard can hear a printer.
enum class Reach {
    Connecting, ///< First connection not settled yet
    Online,     ///< The watch connection is up
    Offline,    ///< The connection failed or dropped
};

/// What a tile says a printer is doing. Values are the tile's state subject.
enum class TileState {
    Connecting = 0,
    Offline = 1,
    Idle = 2,
    Printing = 3,
    Paused = 4,
    Complete = 5,
    Canceled = 6,
    Error = 7,       ///< The job failed
    Unavailable = 8, ///< Klipper is not ready: shutdown, error or still starting
};

/// Everything a printer's watch connection has reported. Fields keep their
/// last value until a frame changes them, as Moonraker sends only changes.
struct PeerStatus {
    Reach reach = Reach::Connecting;

    /// webhooks.state: ready, startup, shutdown, error. Empty until reported.
    std::string klippy_state;
    std::string klippy_message;

    // RAW_PRINT_STATE_OK: a watched printer's own print_stats.state; it has no lifecycle.
    PrintJobState job = PrintJobState::STANDBY;
    bool job_known = false;
    std::string filename;
    /// display_status.progress (the slicer's M73 when it sends one), 0..1, or
    /// negative until reported.
    double display_progress = -1.0;
    /// virtual_sdcard.progress: the byte position, 0..1, or negative.
    double file_progress = -1.0;
    /// print_stats.print_duration: seconds of printing, pauses left out.
    int print_duration_s = 0;
    int current_layer = -1;
    int total_layer = -1;

    double extruder_temp = 0.0;
    double extruder_target = 0.0;
    double bed_temp = 0.0;
    double bed_target = 0.0;

    /// The slicer's estimate for `metadata_for`, from the file's metadata.
    int slicer_estimate_s = 0;
    std::string metadata_for;

    /// Wall-clock (epoch seconds) the last job ended, from print history; 0 unknown.
    double job_end_time = 0.0;
};

/// Applies one status object map (a printer.objects.query result's `status`,
/// or the first element of a notify_status_update's params) to @p status.
/// Objects and fields the frame leaves out keep their values. The heater
/// objects are named by the caller (`extruder`, `heater_bed` on most printers).
/// @return true when anything a tile shows changed.
bool apply_status(PeerStatus& status, const nlohmann::json& objects,
                  const std::string& extruder = "extruder", const std::string& bed = "heater_bed");

/// The tile state for @p status.
[[nodiscard]] TileState classify(const PeerStatus& status);

/// True when the printer has reported, over its own connection, that it has no
/// job (idle, complete or canceled). Unknown, offline, a job or Klipper down is false.
[[nodiscard]] bool idle_proven(const PeerStatus& status);

/// A state someone should go and look at: a paused or failed job, or Klipper
/// down. Such tiles sort to the front.
[[nodiscard]] constexpr bool needs_attention(TileState state) {
    return state == TileState::Paused || state == TileState::Error ||
           state == TileState::Unavailable;
}

/// Job progress 0..1 for the progress bar and percent: the slicer's M73 when
/// reported, else the byte position. Negative when neither is known.
[[nodiscard]] double job_progress(const PeerStatus& status);

/// Tile order: indexes into @p states. Tiles that need attention come first;
/// otherwise the order given (the user's) is kept. Stable.
[[nodiscard]] std::vector<size_t> tile_order(const std::vector<TileState>& states);

/// How the dashboard lays its tiles out in a box.
struct DashboardGrid {
    int cols = 1;
    int tile_w = 0;
    int tile_h = 0;
    /// Rows of tiles in all. More rows than fit the box means the grid scrolls.
    int rows = 1;
    /// Even one tile per screen would be below the minimum: show rows instead.
    bool use_rows = false;
};

/**
 * @brief Columns and tile size for @p count tiles in a @p box_w x @p box_h box.
 *
 * Every tile shows when all of them fit at or above the minimum tile size.
 * Otherwise the largest count that does fit sets the shape and tile size, and
 * the rest continue in further rows below, scrolled to.
 */
[[nodiscard]] DashboardGrid fit_dashboard_grid(int count, int box_w, int box_h, int gap,
                                               int min_tile_w, int min_tile_h, int max_cols = 6);

/// How much a tile has room for. Values are the tile's detail subject.
enum class TileDetail {
    Small = 0,  ///< Name with a state dot, the headline
    Medium = 1, ///< Adds the state pill, the job and its percent, and the progress bar
    Large = 2,  ///< Adds the layer and the heaters
};

/// The detail level for a tile of @p tile_w x @p tile_h, measured in lines of
/// body text (@p line_h px each, the current breakpoint's), so the same tile
/// size reads the same at every UI scale. The text sits over the bottom of the
/// camera frame and never takes more than about half the tile.
[[nodiscard]] TileDetail detail_for_tile(int tile_w, int tile_h, int line_h);

/// The words on one tile. Progress is a percent, or -1 for no bar.
struct TileText {
    std::string headline;
    std::string detail;
    std::string extra;
    int progress = -1;
};

/**
 * @brief What a tile in @p state says about @p status.
 *
 * headline: time left while printing or paused (the percent when no estimate
 * exists yet; the tile's pill says which), else the state in a word. detail: the job and its
 * percent, or the heaters while idle. extra: layer and heaters, for the tiles with room for a third
 * line.
 *
 * @param time_left_s Seconds left, or negative when unknown
 * @param now_epoch_s Wall clock, for how long ago a job ended or the printer answered
 * @param last_seen_epoch_s When an offline printer last answered; 0 for never
 */
[[nodiscard]] TileText tile_text(const PeerStatus& status, TileState state, int time_left_s,
                                 double now_epoch_s, double last_seen_epoch_s = 0.0);

} // namespace helix::dashboard
