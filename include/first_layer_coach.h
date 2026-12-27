// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// First-Layer Coach: Z offset tuning by eye and by touch, during a test print.
//
// HelixScreen prints a row of flat two-layer strips and drives the Z offset
// itself: as each strip begins it sends SET_GCODE_OFFSET Z_ADJUST for that
// strip, highest offset first, so the riskiest strip is always the last one
// and the file carries no offsets at all. The user watches, can back off at
// once, and afterwards picks the best strip by feel. The run is the shared
// banded session (banded_tuning.h) with strips as its positions and the Z
// offset, in mm, as its value.
//
// Strip markers. The file announces each strip with a RESPOND line, which
// Klipper's [respond] echoes into the G-code response stream:
//
//   RESPOND MSG=helix_coach:strip=<n>/<count>   strip n (1-based) is next:
//                                                send its offset now
//   RESPOND MSG=helix_coach:print=<n>/<count>   strip n starts extruding
//   RESPOND MSG=helix_coach:done                 the last strip is finished
//
// arriving as "echo: helix_coach:strip=2/6" and "echo: helix_coach:done".
// Klipper reads the file about 2 s ahead of the nozzle, so each marker follows
// an M400: its echo means the strip before it has finished printing. After the
// strip marker come a lift, the travel to the strip, a kSettleMs dwell and
// another M400, so the offset HelixScreen sends on seeing the marker is in
// effect before the strip's first extrusion. The print marker follows that
// M400, so its echo means strip n has begun: until it arrives, the strip
// printing is still n-1, and a back-off counts against it.
//
// Everything here is pure: no LVGL, no network. The caller feeds it events
// and sends the adjustments it asks for.

#include "banded_tuning.h"
#include "state/part_shape.h"
#include "tuning_test_print.h"

#include <climits>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace helix::coach {

/// How the user's first layer looks today: the one question before a run.
enum class Answer : int {
    AboutRight = 0, ///< fine pass around the current offset
    TooHigh = 1,    ///< round lines, not sticking: coarse, downward
    TooLow = 2,     ///< scraped, see-through: coarse, from above
    NotSure = 3,    ///< coarse and wide, both ways
};

/// Strips in a full pass.
inline constexpr int kStripCount = 6;
/// The fine pass's step, and the finest any pass goes.
inline constexpr int kFineStepMicrons = 25;
/// No strip goes further below the run's starting offset than this.
inline constexpr int kMaxDropMicrons = 250;
/// One hand nudge of the offset while the strips print.
inline constexpr int kNudgeMicrons = 10;

/// One pass: the offsets its strips print at, relative to the offset the run
/// starts from, highest first, so the riskiest strip prints last.
struct Pass {
    /// The spacing between neighbouring strips.
    int step_microns = 0;
    std::vector<int> relative_microns;
};

/// How far below the start offset a pass for @p answer may reach, for strips
/// @p layer_height_mm tall. A strip lower than its own height under a good
/// first layer drives the nozzle into the bed, so the reach follows the layer:
/// About right and Not sure reach at most 0.75 layer; Too high, where the user
/// has said the nozzle is too high, up to kMaxDropMicrons but no more than
/// 1.25 layer; Too low never goes below the start.
int drop_limit_microns(Answer answer, float layer_height_mm);

/// The pass the starting answer asks for, at 0.2 mm layers (a 0.4 nozzle):
///   AboutRight +0.050 down to -0.075, 0.025 steps
///   TooHigh     0     down to -0.250, 0.05 steps
///   TooLow     +0.250 down to  0,     0.05 steps
///   NotSure    +0.150 down to -0.150, 0.06 steps
/// A pass whose lowest strip would reach past drop_limit_microns() is scaled
/// down whole, steps and all, until it does not: at 0.1 mm layers Not sure is
/// +0.075 to -0.075 in 0.03 steps and Too high 0 to -0.125 in 0.025 steps.
Pass pass_for(Answer answer, float layer_height_mm);

/// The printer's Z limits, expressed as the offsets a run may use. nullopt
/// where the limit is unknown.
struct OffsetLimits {
    std::optional<int> min_microns;
    std::optional<int> max_microns;
};

/// The lowest and highest offset a run starting at @p start_microns may send:
/// never more than kMaxDropMicrons below the start, never past @p limits.
struct OffsetBounds {
    int floor_microns = INT_MIN;
    int ceiling_microns = INT_MAX;
};
OffsetBounds offset_bounds(int start_microns, const OffsetLimits& limits);

/// @p pass clamped into offset_bounds(): each strip's offset is held inside
/// the bounds, and strips the clamp lands on the same offset print once. An
/// empty pass when the bounds hold no offset at all.
Pass clamp_pass(const Pass& pass, int start_microns, const OffsetLimits& limits);

/// What to offer once the user has picked a strip of @p previous.
enum class NextPass {
    None,      ///< a fine pass with an inner strip chosen: the offset is found
    Fine,      ///< a coarse pass with an inner strip chosen: 0.025 steps around it
    ShiftUp,   ///< the highest strip was best: the same steps, further up
    ShiftDown, ///< the lowest strip was best: the same steps, further down
};
struct Refinement {
    NextPass kind = NextPass::None;
    /// Relative to the chosen strip's offset, which the next run starts from.
    Pass pass;
};

/// The pass to offer after @p chosen_strip (0-based) of @p previous was picked,
/// for strips @p layer_height_mm tall. A shifted pass keeps the chosen offset
/// and one step on its far side, and spends the rest of its strips beyond it;
/// shifted down it reaches no further than drop_limit_microns() allows Too high.
///
/// @p floor_relative_microns is the offset the user backed off on, relative to
/// the chosen strip's (Session::refine_floor_microns()), or nullopt when the
/// descent ran to its end. With one, the heights below the pick were seen and
/// rejected: no shift down is offered, and no strip of the next pass is at or
/// under it. A @p descent_stopped by a back-off or a nudge did not run to the
/// planned end, so it offers no shift down either.
Refinement refine(const Pass& previous, int chosen_strip, float layer_height_mm,
                  std::optional<int> floor_relative_microns = std::nullopt,
                  bool descent_stopped = false);

// The test print

/// The print's wall-clock budget, heat-up excluded: a pass in 12 to 15 minutes.
inline constexpr int kBudgetSeconds = 13 * 60;
/// The gcode Z every travel between strips runs at.
inline constexpr float kTravelZMm = 2.0f;
/// The dwell after each strip marker, ms: the window HelixScreen has to answer
/// the marker before the strip's first extrusion.
inline constexpr int kSettleMs = 1000;

/// Everything the generator needs. Coordinates are gcode space.
struct PrintParams : tuning::MachineSetup {
    /// Where the strips and the prime line may go (tuning::printable_area()).
    tuning::PrintArea area{0.0f, 220.0f, 0.0f, 220.0f};
    int strips = kStripCount;
    float nozzle_diameter_mm = 0.4f;
    float filament_diameter_mm = 1.75f;
    /// Modest, so the 1 to 2 s Klipper has queued is a short distance.
    float first_layer_speed_mm_s = 25.0f;
    float second_layer_speed_mm_s = 40.0f;
    /// The most the hotend melts of @c material, mm³/s; 0 when unknown.
    float max_flow_mm3_s = 0.0f;
    /// The start macro already purged: no prime line of our own.
    bool skip_prime = false;
    int budget_seconds = kBudgetSeconds;
    /// The offset the run starts from, which the file puts back itself once its
    /// last strip is done, so a HelixScreen that restarts or loses the printer
    /// mid-run never leaves a strip's offset live. nullopt restores nothing.
    std::optional<int> restore_offset_microns;
};

/// Both layers' height: half the nozzle, the usual first layer.
[[nodiscard]] float layer_height_mm(const PrintParams& p);

/// Lowers both layers' speeds, in whole mm/s, until their flow fits
/// p.max_flow_mm3_s. @return true when either was lowered.
bool hold_to_flow_limit(PrintParams& p);

/// One strip, gcode space. Its lines run along X.
struct StripRect {
    float x_min = 0.0f;
    float x_max = 0.0f;
    float y_min = 0.0f;
    float y_max = 0.0f;
};

/// The strips in print order. Strip 0 is at the back, so the strip printing
/// lowest, the last, is nearest the user.
struct StripLayout {
    std::vector<StripRect> strips;
};

/// The strips across a centred square about 2/3 of the printable area's
/// narrower side, with small gaps between them, their length shortened until
/// the print fits p.budget_seconds. nullopt when the area cannot hold strips
/// wide enough to judge.
std::optional<StripLayout> fit_strips(const PrintParams& p);

/// Rough wall-clock for the print itself, heat-up excluded.
int estimate_print_seconds(const PrintParams& p, const StripLayout& layout);

/// The printer's Z axis limits as offsets: the first layer's moves stay above
/// @p axis_z_min_mm and the travels below @p axis_z_max_mm.
OffsetLimits offset_limits(const PrintParams& p, std::optional<float> axis_z_min_mm,
                           std::optional<float> axis_z_max_mm);

/// The name the test print uploads under: kFirstLayerCoachFilePrefix, so
/// tuning::is_tuner_print() keeps the ordinary completion alert out of it.
std::string upload_filename();

/// The test print: readies the machine through the shared machine lines,
/// primes, prints each strip after its marker, marks the end, puts the start
/// offset back (p.restore_offset_microns), and finishes through the shared
/// machine lines. No strip's offset is in the file: HelixScreen sends those.
std::string generate_gcode(const PrintParams& p, const StripLayout& layout);

/// The strips generate_gcode() prints, as boxes for its thumbnail: both layers.
std::vector<shape::Box> strips_shape(const PrintParams& p, const StripLayout& layout);

// Strip markers

inline constexpr const char* kMarkerTag = "helix_coach";

struct Marker {
    enum class Kind { Strip, Print, Done };
    Kind kind = Kind::Strip;
    int strip = 0; ///< 1-based; Strip and Print
    int count = 0; ///< strips in the file; Strip and Print
};

/// The RESPOND line that announces 1-based @p strip of @p count.
std::string strip_marker_gcode(int strip, int count);
/// The RESPOND line just before 1-based @p strip of @p count extrudes.
std::string print_marker_gcode(int strip, int count);
/// The RESPOND line that follows the last strip.
std::string done_marker_gcode();
/// The marker a G-code response line carries, or nullopt for any other line.
std::optional<Marker> parse_marker(std::string_view response_line);

// The run

/// Why a run may not start, or None.
enum class Refusal {
    None,
    OffsetUnknown, ///< the current Z offset cannot be read
    NoRespond,     ///< the printer has no [respond]: the strip markers would never arrive
    NoRoom,        ///< the printable area cannot hold the strips
};
Refusal start_refusal(std::optional<int> current_offset_microns, bool has_respond, bool strips_fit);

/// The coach run, on the shared banded session. The caller owns the printer.
class Session {
  public:
    using State = tuning::BandedSession::State;
    using Mode = tuning::BandedSession::Mode;

    /// One change the caller sends. While the test prints, send the delta as
    /// `SET_GCODE_OFFSET Z_ADJUST=<delta> MOVE=1`, the relative form
    /// zoffset::build_z_adjust_gcode() gives for a base equal to the live
    /// offset: the delta is computed from the offset the run last asked for,
    /// so taps faster than the printer's reports still add up. After the
    /// print, send @c target through the same builder against the displayed
    /// offset, which knows the firmwares that clear the live offset when a
    /// print ends.
    struct Adjustment {
        int delta_microns = 0;
        int target_microns = 0;
    };
    using SendAdjust = std::function<void(const Adjustment&)>;

    explicit Session(SendAdjust send);
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    /// Begin a run of @p pass (already clamp_pass()ed for the file) from
    /// @p current_offset_microns. Refuses (false, nothing changes) when the
    /// offset is unknown or the pass has no strips.
    bool start(const Pass& pass, std::optional<int> current_offset_microns,
               const OffsetLimits& limits = {}, float layer_height_mm = 0.2f);
    /// The print reached "printing".
    void on_print_started();
    /// A line from the G-code response stream. True when it was a marker.
    bool on_gcode_response(std::string_view line);
    /// 1-based strip about to print: the session sends that strip's offset.
    void on_strip(int strip);
    /// 1-based strip starting to extrude: from now on it is the strip printing.
    void on_print_marker(int strip);
    /// The last strip is finished.
    void on_done();
    /// The printer reported its gcode Z offset (gcode_move.homing_origin[2]).
    /// Before the run has sent anything, a different value is a start macro
    /// setting the offset: the run starts from it instead. After the done
    /// marker it is the file putting the start back: what the printer holds
    /// from then on, recorded against no strip. Once the last strip has
    /// started, a report of the file's restore value (the offset passed to
    /// start(), which the overlay writes as PrintParams::restore_offset_microns)
    /// that the run did not ask for ends the test the same way, whichever of
    /// the two the printer's messages bring first.
    void on_offset_reported(int microns);
    /// The print ended, by any route.
    void on_print_ended();

    /// Return to the offset of the strip before the one printing (one step
    /// above the printing strip's, when there is none on the plan) and stop
    /// descending. The strip printing is the last print marker's: between a
    /// strip marker and its print marker the previous strip still is.
    bool back_up_one_step();
    /// Return to the run's starting offset and stop descending. Never lowers
    /// the nozzle: where the start is below what is printing (a pass from
    /// above), it holds the offset in effect. With @p leaving (the screen is
    /// going away) it rejects a height only if none is rejected yet.
    bool back_to_start(bool leaving = false);

    /// Move the offset by @p delta_microns from what was last asked for, while
    /// a strip is printing, and stop descending: every later strip prints at
    /// the offset last set. Not a back-off: the strip stays pickable and is no
    /// too-low witness. The move stays inside offset_bounds() and no further
    /// under the start than drop_limit_microns() allows Too high. False
    /// (nothing sent) outside those strips or at the limit.
    bool nudge(int delta_microns);
    /// Whether nudge() would send anything.
    bool can_nudge(int delta_microns) const {
        return nudge_target(delta_microns).has_value();
    }

    /// After the print, put the starting offset back while the strips are
    /// judged: the printer keeps the last strip's offset otherwise, and the
    /// next print would start at it. A pick then sends the chosen offset from
    /// there. Nothing outside Picking.
    void restore_start();
    /// Pick 0-based @p strip as the best. False unless it is a candidate.
    bool pick_strip(int strip);
    /// Abandon the run: the starting offset goes back when the run changed it
    /// and produced no result.
    void abandon();

    struct StripResult {
        int planned_microns = 0;
        /// What the printer held while the strip printed; nullopt when it never did.
        std::optional<int> printed_microns;
        /// The user backed off while this strip printed: it is a too-low witness.
        bool backed_off = false;
        /// It may be picked: it started extruding and was not backed off on. Its
        /// offset is the last it printed at.
        bool candidate = false;
        /// It printed after the descent stopped, at the height the user set.
        bool held = false;
    };
    std::vector<StripResult> strips() const;
    /// The lowest-offset strip that may be picked (0-based): with a stopped
    /// descent, the strip before the back-off.
    std::optional<int> lowest_candidate() const;
    /// How much the strip after the one extruding changes the offset from it;
    /// nullopt once the descent stopped or on the last strip.
    std::optional<int> next_change_microns() const;

    State state() const {
        return core_.state();
    }
    Mode mode() const {
        return core_.mode();
    }
    /// 1-based strip printing now, 0 before the first.
    int strip() const {
        return core_.position();
    }
    /// 1-based strip extruding now (the last print marker), 0 before the first.
    int printing_strip() const {
        return printing_strip_;
    }
    int start_microns() const {
        return start_;
    }
    /// The offset the run last asked the printer for.
    int asked_microns() const {
        return asked_;
    }
    std::optional<int> result_microns() const;
    /// The highest offset the user backed off on, relative to the picked one:
    /// the floor refine() keeps the next pass above. nullopt without a back-off
    /// or a pick.
    std::optional<int> refine_floor_microns() const;
    /// The pass to offer after the pick (refine()); nothing before one.
    Refinement refinement() const;
    /// The first 0-based strip the user backed off on.
    std::optional<int> backed_off_strip() const {
        if (rejected_.empty()) {
            return std::nullopt;
        }
        return rejected_.begin()->first;
    }
    const Pass& pass() const {
        return pass_;
    }
    /// The offset 0-based @p strip is planned at, inside the run's bounds.
    int planned_microns(int strip) const;

  private:
    void on_send(float mm);
    bool back_off_to(int target_microns, int watching_microns, bool leaving = false);
    std::optional<int> nudge_target(int delta_microns) const;
    /// Remember the strip extruding when the user first stops the descent.
    void take_over();
    /// The offset the strip printing now is at: what the user is looking at.
    int printing_at() const;
    float clamp_mm(float mm) const;

    SendAdjust send_;
    tuning::BandedSession core_;
    Pass pass_;
    OffsetLimits limits_;
    int start_ = 0;
    int asked_ = 0;
    /// Offsets sent that the printer has not reported back yet, oldest first.
    std::vector<int> unreported_;
    /// The offset the printer last reported, the start before any report.
    int last_reported_ = 0;
    /// The lowest offset the run sent for; a pick above it has a stopped descent
    /// to respect.
    int lowest_asked_ = INT_MAX;
    float layer_height_mm_ = 0.2f;
    /// 0-based strip extruding when the user stopped the descent.
    std::optional<int> takeover_strip_;
    /// The offset rejected on each 0-based strip the user backed off on.
    std::map<int, int> rejected_;
    /// A back-off now rejects a height not yet rejected: nothing has been
    /// backed off since the last nudge or the strip's start.
    bool fresh_height_ = true;
    std::optional<int> picked_strip_;
    int printing_strip_ = 0;
    /// The offset the file writes back after its last strip: the one the run
    /// started from before any start macro rebased it.
    int file_restore_ = 0;
};

} // namespace helix::coach
