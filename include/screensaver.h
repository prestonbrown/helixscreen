// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "screensaver_registry.h"

#if HELIX_ENABLE_SCREENSAVER

#include "screensaver_clock_reading.h"
#include "screensaver_cpu_clock.h"
#include "screensaver_gate.h"
#include "screensaver_level_store.h"
#include "screensaver_overlay.h"
#include "screensaver_print_latch.h"
#include "screensaver_usage.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <lvgl.h>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <vector>

namespace helix::ui {

/**
 * @brief Row pitch in bytes lv_canvas_set_buffer() uses for a w-wide canvas in format cf
 *
 * lv_canvas_set_buffer() does not take the caller's word for packing: it
 * derives an LV_DRAW_BUF_STRIDE_ALIGN-rounded stride and sizes the canvas
 * extent from it, so a buffer allocated at w * h * bytes-per-pixel under-runs
 * the extent whenever the stride exceeds w * bytes-per-pixel
 * (prestonbrown/helixscreen#1591). The canvas screensavers size their
 * allocations and direct pixel writes from this pitch so they cannot disagree
 * with what LVGL steps rows by.
 */
inline uint32_t screensaver_canvas_stride_bytes(int32_t w, lv_color_format_t cf) {
    return lv_draw_buf_width_to_stride(static_cast<uint32_t>(w), cf);
}

class SaverBase;
class ClockInputSink;
struct BoardFacts;

} // namespace helix::ui

namespace helix {
struct PlatformCapabilities;
class ScreensaverManagerTestAccess;
} // namespace helix

/**
 * @brief Interface the manager drives every screensaver through
 */
class Screensaver {
  public:
    virtual ~Screensaver() = default;

    /** @brief Create overlay and begin rendering */
    virtual void start() = 0;

    /** @brief Stop rendering and destroy overlay */
    virtual void stop() = 0;

    /** @brief Check if this screensaver is currently running */
    virtual bool is_active() const = 0;

    /** @brief Return the type identifier for this screensaver */
    virtual ScreensaverType type() const = 0;

    /** @brief Where the saver reads the time and the print; nullptr for one that reads neither */
    virtual helix::ui::ClockInputSink* clock_input_sink() {
        return nullptr;
    }
};

namespace helix::ui {

/// What the screensaver gate needs from the app.
struct SaverHost {
    /// True while a print job holds the machine; unset reads as not printing.
    std::function<bool()> is_printing;
    /// Running display path for the board fingerprint: "sdl", "fbdev", "drm" or "egl".
    std::string display_backend;
    /// The print's phase, time left and progress; unset reads as no print.
    std::function<ClockPrint()> print_status;
    /// Changes on a reconnect or a switch to another printer; unset never changes.
    std::function<uint64_t()> printer_epoch;
    /// Milliseconds since the last user input; unset reads as 0 (input just now).
    std::function<uint32_t()> inactive_ms;
    /// The "Show Print Progress" setting; unset reads as on.
    std::function<bool()> show_print_progress;
    /// True when the clock may spell a print's state in English letters (the UI is in
    /// English); unset reads as true.
    std::function<bool()> spell_states;
};

} // namespace helix::ui

/**
 * @brief Map a HELIX_SCREENSAVER_NOW value onto a screensaver type
 *
 * A name selects that screensaver. Anything else — "1" included — means the
 * configured one, falling back to flying toasters when nothing is configured.
 *
 * @param value      The environment variable's value
 * @param configured The type from settings, used when @p value names none
 */
namespace helix {
ScreensaverType screensaver_type_from_env(const std::string& value, ScreensaverType configured);
} // namespace helix

/**
 * @brief Owns the screensavers, starts the configured one, and keeps it within its CPU budget
 */
class ScreensaverManager {
  public:
    /** @brief Must not be called before LVGL initialization */
    static ScreensaverManager& instance();

    ScreensaverManager(const ScreensaverManager&) = delete;
    ScreensaverManager& operator=(const ScreensaverManager&) = delete;

    /// Samples closer together than this are skipped by on_idle_check_tick().
    static constexpr uint64_t kSampleIntervalNs = 250000000ULL;

    /**
     * @brief Start the specified screensaver type
     *
     * Stops any currently active screensaver first. OFF stops and starts nothing.
     *
     * The saver starts at the level stored for it on this board and app version, or at level 0
     * (HELIX_SCREENSAVER_LEVEL forces a level and turns the gate off for the run). A saver
     * stored as too heavy gives way to runnable_type(type); with every saver too heavy, a
     * static black screen shows instead.
     *
     * While a saver runs, the active screen is hidden beneath its overlay
     * (helix::ScreenHideHold), and it stays hidden across a switch between types.
     * For the same span the display refreshes at the running saver's frame period,
     * following its level; level 0 runs at HELIX_SCREENSAVER_REFR_PERIOD_MS when one is
     * configured (helix::RefreshPeriodHold). The black screen does not take that hold.
     * A saver that fails to start leaves the manager inactive, and the screen and
     * refresh period as they were before any saver ran.
     *
     * A run counts in usage() unless `preview` says it is the settings Test button's.
     */
    void start(ScreensaverType type, bool preview = false);

    /**
     * @brief Registry savers this build can draw but has no instance for
     *
     * Which savers a colour depth can draw is stated in four places that agree only by
     * convention: SCREENSAVERS::depths, the Makefile's source filter, and this file's include
     * and registration guards. When they disagree the type is selectable and starts nothing,
     * which looks to a user like the screen simply never blanking. Empty in a correct build.
     */
    std::vector<const char*> savers_missing_for_build_depth() const;

    /**
     * @brief The saver start(configured) runs on this board and app version
     *
     * `configured`, or when it is too heavy here the fallback helix::ui::runnable_screensaver
     * picks. The stored setting is left alone.
     */
    ScreensaverType runnable_type(ScreensaverType configured);

    /**
     * @brief Whether this board cannot run `type`
     *
     * True when its stored entry for this board and app version is marked too heavy, or the
     * build has no instance of a registered saver. False for OFF, for a value the registry does
     * not know, and for a saver HELIX_SCREENSAVER_LEVEL runs at a forced level with the gate off.
     */
    bool too_heavy_here(ScreensaverType type);

    /**
     * @brief Where `type` stands on this board and app version, as start() would read it
     *
     * The stored level (clamped to the saver's ladder) and too-heavy mark when the entry was
     * written on this board by this version; the level HELIX_SCREENSAVER_LEVEL forces; nullopt
     * when `type` was never measured here or the build has no instance of it. Callers that reuse
     * a saver's painting (the home clock's faces) read what the board can afford here.
     */
    std::optional<helix::ui::SaverLevelEntry> standing_here(ScreensaverType type);

    /// What the settings dropdown lists and selects on this board with `configured` stored
    /// (helix::ui::screensaver_dropdown).
    static helix::ui::ScreensaverDropdown settings_dropdown(ScreensaverType configured);

    /**
     * @brief Lets the gate judge `type` again on this board and app version
     *
     * Clears its too-heavy mark, keeping its lowest level, so its next run starts there and
     * the gate measures it again. RANDOM clears every saver's mark, since a Random run draws
     * from all of them. False when nothing carried a mark here.
     */
    bool retry_too_heavy(ScreensaverType type);

    /**
     * @brief Tells the user about a saver the gate marked too heavy, once
     *
     * Call when the screen wakes: a notice names the saver and what shows in its place. Each
     * mark is announced by one call at most; a later retry_too_heavy() of it cancels the notice.
     */
    void announce_too_heavy();

    /** @brief Stop whatever screensaver or black screen is active; `how` is what usage() records */
    void stop(helix::SaverRunEnd how = helix::SaverRunEnd::OTHER);

    /// Seconds shown, starts and run endings per saver for telemetry; previews are left out.
    helix::SaverUsage& usage() {
        return usage_;
    }

    /** @brief True while a screensaver or its black screen is up */
    bool is_active() const;
    /// True while a saver is up that shows how a print ended; false for the black screen, which
    /// shows nothing, and when no saver runs.
    bool shows_print_end() const;

    /// The saver running now, the type its black screen stands in for, or OFF. Never RANDOM:
    /// a Random run reports the saver it drew.
    ScreensaverType running_type() const;

    /** @brief Read configured screensaver type from DisplaySettingsManager, clamped */
    static ScreensaverType configured_type();

    /// Gives the gate and the savers the app's print state, input time and display path.
    void set_host(helix::ui::SaverHost host);

    /**
     * @brief Samples the process CPU clock for the gate
     *
     * Call on the display manager's idle-check tick. While no saver runs, samples feed the idle
     * baseline. While one runs they close the gate's windows: over budget steps the saver down
     * one level and stores that level; over budget at the lowest level stores the board as too
     * heavy and replaces the saver with its fallback (runnable_type), or a static black screen
     * when every saver is too heavy.
     */
    void on_idle_check_tick();

  private:
    friend class helix::ScreensaverManagerTestAccess;

    struct StartPlan {
        size_t level = 0;
        bool too_heavy = false;
        bool gated = true;
    };

    ScreensaverManager();
    ~ScreensaverManager();

    /** @brief Find screensaver instance by type, or nullptr */
    helix::ui::SaverBase* find(ScreensaverType type) const;

    /// Level, too-heavy mark and gating a run of `saver` starts with, for the identity
    /// refresh_identity() last read.
    /// `threads` is what the run starts with: a level earned with more starts a rung lower.
    StartPlan plan_start(const helix::ui::SaverBase& saver, const helix::ui::ScreensaverInfo& info,
                         size_t threads);

    /// The threads and budget for `saver` on the identity refresh_identity() last read.
    helix::ui::SaverCpuPlan cpu_plan(const helix::ui::SaverBase& saver, bool printing) const;

    /// Reads the core count, app version and board fingerprint the level store is keyed by.
    void refresh_identity();

    /// Whether `type` runs, is marked too heavy, or is not built, against the identity
    /// refresh_identity() last read. OFF, an unknown value and a saver HELIX_SCREENSAVER_LEVEL
    /// forces run.
    helix::ui::SaverFit fit_for_identity(ScreensaverType type) const;

    /// too_heavy_here() against the identity refresh_identity() last read.
    bool too_heavy_for_identity(ScreensaverType type) const;

    /// runnable_type() against the identity refresh_identity() last read.
    ScreensaverType runnable_type_for_identity(ScreensaverType configured) const;

    /// Starts `type`, already resolved by runnable_type(), keeping the screen hold out. A saver
    /// stored as too heavy shows the black screen.
    void launch(ScreensaverType type);

    helix::ui::BoardFacts board_facts(const helix::PlatformCapabilities& caps) const;

    /// Starts measuring the saver that just started.
    void begin_gate(const StartPlan& plan);

    /// Stops the running saver or black screen without giving back the holds.
    void end_current(helix::SaverRunEnd how);

    /// Records in usage_ that a run of `name` started, unless this one is a preview.
    void count_run_start(const char* name);

    /// Records in usage_ that the counted run ended, at `level` (none for the black screen).
    void count_run_end(helix::SaverRunEnd how, std::optional<size_t> level);

    /// Shows the static black overlay in place of `type`.
    void show_black_screen(ScreensaverType type);

    /// Runs the black screen in place of `type`: no held refresh period, counted, screen held.
    void run_black_screen(ScreensaverType type);

    /// Stores `level` and `too_heavy` for the running saver on this board and version.
    void record_level(size_t level, bool too_heavy);

    /** @brief Take the active-screen hide hold, once however many savers run in turn */
    void hold_screen();

    /** @brief Give back the hold taken by hold_screen(), if one is out */
    void release_screen();

    /** @brief Take the refresh period hold, once however many savers run in turn */
    void hold_refresh_period();

    /** @brief Give back the hold taken by hold_refresh_period(), if one is out */
    void release_refresh_period();

    /// The local time, date and the host's print as the latch shows it, for every saver.
    helix::ui::ClockInput clock_input();
    /// Steps print_latch_ from the host; returns the print as the savers show it.
    helix::ui::ClockPrint step_print_latch();

    std::vector<std::unique_ptr<helix::ui::SaverBase>> screensavers_;
    helix::ui::SaverBase* active_ = nullptr;
    const helix::ui::ScreensaverInfo* active_info_ = nullptr;
    helix::ui::SaverOverlay black_screen_;
    ScreensaverType black_screen_type_ = ScreensaverType::OFF;
    /// Draws a Random run's saver; last_random_ is the one it drew before.
    std::minstd_rand random_;
    ScreensaverType last_random_ = ScreensaverType::OFF;
    /// The first saver the gate marked too heavy since the screen last woke, and the saver
    /// that shows in its place now (OFF for the black screen), until announce_too_heavy()
    /// tells the user.
    struct TooHeavyNotice {
        ScreensaverType gated = ScreensaverType::OFF;
        ScreensaverType shown = ScreensaverType::OFF;
    };
    std::optional<TooHeavyNotice> too_heavy_notice_;
    bool holds_screen_ = false;
    bool holds_refresh_period_ = false;

    helix::ui::SaverHost host_;
    /// How long an ended print stays on the savers; stepped on every sampled idle-check tick.
    helix::ui::PrintEndLatch print_latch_;
    helix::ui::CpuClockFn cpu_clock_;
    /// Checked before cpu_clock_ on every idle-check tick: reading the process CPU
    /// clock is a system call, and the tick runs on every main-loop pass.
    helix::ui::WallClockFn wall_clock_;
    helix::ui::IdleBaseline baseline_;
    helix::ui::SaverGateSession session_;
    /// Over-budget windows in a row at this level.
    int over_windows_ = 0;
    helix::ui::SaverComfortStreak comfort_;
    bool gate_enabled_ = false;
    std::optional<double> budget_override_;
    int cores_ = 0;
    bool efficiency_cores_only_ = false;
    int fast_cores_ = 0; ///< saver_fast_cores for this board
    /// The board refresh_identity() reads; the fast cores here are the ones a saver pins to.
    std::function<helix::PlatformCapabilities()> caps_;
    /// The threads the running saver was last given.
    size_t planned_threads_ = 1;
    size_t gated_level_ = 0;
    size_t requested_level_ = 0;
    /// The highest rung a raise may reach this run: a rung that stepped down stays closed.
    size_t level_ceiling_ = 0;
    uint64_t last_sample_ns_ = 0;
    bool sampled_ = false;
    std::string version_;
    std::string board_;

    helix::SaverUsage usage_;
    /// False while the running saver is a preview, which usage_ leaves out.
    bool counting_ = false;
};

#endif // HELIX_ENABLE_SCREENSAVER
