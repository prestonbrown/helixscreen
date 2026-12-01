// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "belt_tension_types.h"

#include <optional>
#include <string>
#include <vector>

/**
 * @file belt_capture.h
 * @brief Writes raw pluck events to disk so the reference machine can hand
 *        over real fixtures
 *
 * The pluck engine's thresholds were set on a small capture set, so checking
 * them against that same set is circular. This is the instrument that collects
 * more: every resolved event (accepted or rejected) written to disk in the
 * same format tests/fixtures/belt_plucks/ already uses, so a capture drops
 * straight in as a fixture with no conversion step.
 *
 * Gated entirely on HELIX_BELT_CAPTURE_DIR (see belt_capture_dir()) - unset
 * means BeltCaptureWriter::enabled() is false and every method is a no-op.
 */

namespace helix::calibration {

/// Why a strike was not measured. The distinction is user-facing: "pluck
/// harder" is the wrong instruction for someone who plucked firmly and had a
/// fan swamp it, and following it just makes the reading worse.
///
/// Lives here rather than in belt_listen_session.h (its more obvious home,
/// and where PluckEvent - the other type that carries it - still is)
/// because CaptureVerdict below needs it too, and belt_capture.h has no
/// reason to depend back on the session header.
enum class PluckReject {
    NONE,        ///< accepted
    TOO_SOFT,    ///< a tone, but F and 2F not clear enough of the noise to trust
    NOT_A_PLUCK, ///< no belt's tone in it
    KNOCK,       ///< a tone that died fast with no belt's pull at twice it
    CUT_SHORT,   ///< the next onset came before the window was complete
};

/// Which buffer a rendered file holds. The event and the window read from it are
/// different buffers, so a rendered file always says which one it is.
enum class CaptureBufferKind {
    EVENT,    ///< from before the onset to the end of the window: the onset's evidence
    RINGDOWN, ///< the window read_pluck read, past the strike
    QUIET,    ///< the buffer the background was learned from
};

/// The numbers behind a verdict, plus the estimate and the running median at the
/// moment the event resolved. A field left at nullopt was never evaluated on this
/// event's path (a window cut short is never read) and renders as `n/a` rather
/// than a misleading 0.
struct CaptureVerdict {
    bool accepted = false;
    PluckReject reject = PluckReject::NONE;
    std::optional<float> tone_db;  ///< F over the noise
    std::optional<float> twice_db; ///< 2F over the noise
    float estimate_hz = 0.0f;
    float median_hz = 0.0f;

    /// "ACCEPTED" or the reject reason's name - what the verdict= field in the
    /// rendered header carries.
    [[nodiscard]] const char* verdict_string() const;
};

/// Render one buffer to the exact format tests/fixtures/belt_plucks/ uses:
/// three `#` comment lines, a `#time,accel_x,accel_y,accel_z` header, then
/// the data rows - parsed unchanged by parse_accel_csv(). Pure: no
/// filesystem, so a test can assert on the returned string directly.
///
/// The verdict fields ride on the third comment line, extending the existing
/// `sample_rate_hz=` / `rms_over_noise_floor=` pair rather than inventing a
/// second header line - an old and a new capture still parse identically "by
/// eye". Only rendered for EVENT and RINGDOWN; a QUIET buffer has
/// no verdict, so its third line carries just the sample rate.
std::string render_capture(const std::vector<AccelSample>& samples, float sample_rate_hz,
                           CaptureBufferKind kind, const CaptureVerdict& verdict, float target_hz);

/// Read `sample_rate_hz=` back out of a capture (or fixture) header, for a
/// replay path that only has the file, not the session that wrote it.
/// Returns 0.0f if the key is missing or malformed - the same "no data"
/// convention parse_accel_csv() uses, so a caller already has to handle it.
float parse_capture_sample_rate(const std::string& csv_text);

/// HELIX_BELT_CAPTURE_DIR, or empty if unset. A plain getenv() wrapper, same
/// as every other env accessor in the tree - cheap enough that callers are
/// not expected to cache it themselves.
std::string belt_capture_dir();

/**
 * @brief Writes every resolved pluck event to a directory, if one was configured
 *
 * One instance per BeltListenSession, constructed with belt_capture_dir()'s
 * result. Disabled (every method a no-op, nothing allocated) whenever that
 * directory is empty - which is the default, since this is a diagnostic tool
 * for the reference machine, not a feature a normal user run should ever
 * write files for.
 *
 * Filenames carry an incrementing sequence number so two events landing in
 * the same wall-clock second cannot collide and a directory listing sorts in
 * capture order. The event and, when one was read, the
 * ring-down are written as separate files per event - the format holds one
 * buffer per file, and conflating the two under a shared name is exactly the
 * mistake this whole tool exists to avoid.
 */
class BeltCaptureWriter {
  public:
    /// @param dir Destination directory. Created on first write if missing.
    ///        Empty disables the writer entirely.
    /// @param target_hz Forwarded into every rendered header.
    BeltCaptureWriter(std::string dir, float target_hz);

    [[nodiscard]] bool enabled() const {
        return !dir_.empty();
    }

    /// Write the event - and the window read from it, when one was read - for a
    /// single resolved event. No-op if disabled.
    void write_event(const std::vector<AccelSample>& event,
                     const std::vector<AccelSample>* ringdown, float sample_rate_hz,
                     const CaptureVerdict& verdict);

    /// Write the quiet buffer a session learned its background from. No-op if
    /// disabled. Called once per session, from BeltListenSession::learn_background().
    void write_quiet(const std::vector<AccelSample>& quiet, float sample_rate_hz);

  private:
    void write_file(const std::string& stem, const std::vector<AccelSample>& samples,
                    float sample_rate_hz, CaptureBufferKind kind, const CaptureVerdict& verdict);

    std::string dir_;
    float target_hz_;
    int sequence_ = 0;
};

} // namespace helix::calibration
