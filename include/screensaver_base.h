// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#if HELIX_ENABLE_SCREENSAVER

#include "screensaver.h"
#include "screensaver_canvas.h"
#include "screensaver_clock.h"
#include "screensaver_clock_reading.h"
#include "screensaver_frame.h"
#include "screensaver_frame_timer.h"
#include "screensaver_overlay.h"
#include "screensaver_print_card.h"
#include "screensaver_sim_contract.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <lvgl.h>
#include <optional>
#include <random>
#include <utility>
#include <vector>

namespace helix::ui {

class SaverTestAccess;

/**
 * @brief Where a saver reads the time and the print each frame
 *
 * Unset reads saver_clock_now(), the time of day with no print. The manager reaches it through
 * Screensaver::clock_input_sink() and points it at the app's print.
 */
class ClockInputSink {
  public:
    using InputSource = std::function<ClockInput()>;

    virtual ~ClockInputSink() = default;

    void set_input_source(InputSource source) {
        source_ = std::move(source);
    }

  protected:
    ClockInput read_input() const {
        return source_ ? source_() : saver_clock_now();
    }

  private:
    InputSource source_;
};

/**
 * @brief Sequences the parts every screensaver runs on
 *
 * start() creates the overlay, the canvas when the saver has one, seeds the random sequence,
 * sets the start level, calls on_start() and starts the frame timer at the level's period.
 * Each frame steps the print reading from the input source, calls on_frame() and invalidates the
 * dirty areas it returns; start() steps the reading once before on_start(), so a scene and the
 * progress card read the same print on the same frame. stop() cancels the
 * timer, hides and frees the canvas, queues the overlay for deletion and calls on_stop().
 * A saver implements the on_* hooks and its ladder, most expensive level first (a table of
 * rows with a period_ms reads through ladder_period()). A level change also moves the display
 * refresh while ScreensaverManager holds it (RefreshPeriodHold::follow). A saver that runs a
 * simulation derives from SimSaver (screensaver_sim_saver.h), which implements the hooks.
 */
class SaverBase : public Screensaver, public ClockInputSink {
  public:
    ~SaverBase() override;
    /// Every saver reads the time and the print, whether or not its scene shows them.
    ClockInputSink* clock_input_sink() override {
        return this;
    }
    void start() final;
    void stop() final;
    bool is_active() const final {
        return active_;
    }

    /// Level the saver runs at.
    size_t level() const {
        return level_;
    }
    size_t level_count() const {
        return ladder_size();
    }

    /// Frame period, in ms, of `level`, clamped to the ladder. Level 0 runs at
    /// HELIX_SCREENSAVER_REFR_PERIOD_MS (RefreshPeriodHold::period()) when one is configured.
    uint32_t level_period_ms(size_t level) const;

    /// Level the next start() runs at, clamped to the ladder.
    void set_start_level(size_t level);

    /// Asks a running saver to run at `level`, clamped to the ladder. Ignored while stopped.
    void request_level(size_t level);

    /// From the next start(), a frame that falls due before the display has refreshed the last
    /// one is held, and its time carried into the next frame that runs: a frame drawn over
    /// before it is shown costs its CPU for nothing. kMaxHeldFrames in a row at most, so a
    /// display that stops refreshing cannot stop the saver.
    void set_waits_for_refresh(bool waits) {
        waits_for_refresh_ = waits;
    }
    bool waits_for_refresh() const {
        return waits_for_refresh_;
    }
    static constexpr uint32_t kMaxHeldFrames = 4;

    /// Most threads this saver can draw a frame with; 1 draws on the LVGL thread alone.
    virtual size_t max_threads() const {
        return 1;
    }
    /// Draws with `threads` threads (clamped to [1, max_threads()]) from the next frame on.
    /// The gate sets it from saver_cpu_plan; a saver's picture is the same for every count.
    void set_threads(size_t threads);
    /// The threads the saver draws with: what set_threads() gave, as far as max_threads()
    /// still allows, which drops when the system refuses a thread.
    size_t threads() const {
        return std::min(threads_, std::max<size_t>(1, max_threads()));
    }

    /// Whether the print progress card is on screen now.
    bool print_card_shown() const {
        return card_.shown;
    }
    /// What the card shows, or would show once visible.
    const PrintCardFace& print_card_face() const {
        return card_.face;
    }
    /// The card's canvas object, or nullptr for a saver with its own print display.
    lv_obj_t* print_card_obj() const {
        return card_.canvas.obj();
    }

  protected:
    SaverBase() = default;

    /// Canvas format the saver draws in, or nullopt for a saver without a canvas.
    virtual std::optional<lv_color_format_t> canvas_format() const = 0;
    /// Sets up the scene. The overlay, the canvas, the seeded random sequence and level() are
    /// ready. Returning false refuses to start and releases everything.
    virtual bool on_start() = 0;
    /// Advances the scene by `dt_ms` and adds the canvas areas it changed to `dirty` (empty on
    /// entry).
    virtual void on_frame(uint32_t dt_ms, std::vector<DirtyRect>& dirty) = 0;
    /// Releases scene state once the timer, canvas and overlay are gone.
    virtual void on_stop() = 0;
    /// Most canvas areas a frame invalidates; LVGL draws each one as a pass of its own.
    virtual size_t max_dirty_areas() const {
        return kSaverMaxDirtyAreas;
    }
    /// Number of quality levels, at least 1.
    virtual size_t ladder_size() const = 0;
    /// Frame period, in ms, of `level` (below ladder_size()).
    virtual uint32_t ladder_period_ms(size_t level) const = 0;
    /// A level request for the running saver. The default applies it at once, which suits
    /// motion that is a function of time; a saver with a natural break calls apply_level() there.
    virtual void on_level_request(size_t level);
    /// set_threads() changed the count.
    virtual void on_threads(size_t /*threads*/) {}

    /// Runs at `level` (clamped) from now on: sets level(), the frame timer's period and, while
    /// the display refresh is held, the refresh period.
    void apply_level(size_t level);

    /// The print as every saver reads it this frame, stepped before on_start() and each
    /// on_frame(): CLOCK with no print.
    const ClockReading& print_reading() const {
        return print_.reading();
    }

    /// Raises the progress card above what the saver added to the overlay since the card was
    /// created; nothing for a saver without one.
    void keep_print_card_on_top();

    SaverOverlay& overlay() {
        return overlay_;
    }
    SaverCanvas& canvas() {
        return canvas_;
    }
    std::minstd_rand& rng() {
        return rng_;
    }
    int32_t screen_w() const {
        return screen_w_;
    }
    int32_t screen_h() const {
        return screen_h_;
    }

  private:
    friend class SaverTestAccess;

    void run_frame(uint32_t dt_ms);
    void unhook_refresh();
    static void on_refresh_ready(lv_event_t* e);
    /// Reads the input source and steps print_ by `dt_ms` with it.
    void step_print_reading(uint32_t dt_ms);
    /// Creates the progress card above the scene for a saver the registry marks CARD.
    void start_print_card();
    /// Steps the card's drift, then shows, moves or repaints it as it and print_reading()
    /// changed; `in` is the input the reading was stepped with.
    void step_print_card(uint32_t dt_ms, const ClockInput& in);
    void stop_print_card();

    /// The progress card, for savers with no print display of their own.
    struct PrintCard {
        bool enabled = false;
        bool shown = false;
        bool painted = false;
        PrintCardLayout layout;
        DirtyRect home;
        ClockDrift drift;
        PrintCardFace face;
        PrintCardPainter painter;
        SaverCanvas canvas;
    };

    bool active_ = false;
    size_t level_ = 0;
    size_t start_level_ = 0;
    int32_t screen_w_ = 0;
    int32_t screen_h_ = 0;
    SaverOverlay overlay_;
    SaverCanvas canvas_;
    SaverFrameTimer timer_;
    std::vector<DirtyRect> dirty_;
    bool waits_for_refresh_ = false;
    size_t threads_ = 1;
    // The display whose refresh a running saver waits for; null when it does not wait.
    lv_display_t* refresh_display_ = nullptr;
    // The last frame invalidated the canvas and the display has not refreshed since.
    bool awaiting_refresh_ = false;
    uint32_t held_frames_ = 0;
    uint32_t held_ms_ = 0;
    // Owned random sequence, seeded in start(); a fixed seed makes a run replay exactly.
    std::minstd_rand rng_;
    std::optional<uint32_t> fixed_seed_;
    // What the print reads, stepped from read_input() before the scene draws.
    ClockState print_;
    // The input print_ was last stepped with.
    ClockInput print_input_;
    PrintCard card_;
};

} // namespace helix::ui

#endif // HELIX_ENABLE_SCREENSAVER
