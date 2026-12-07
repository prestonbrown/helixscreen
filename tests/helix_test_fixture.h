// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <string>

struct logger_s;

namespace helix::test {

/// libhv's default logger as this binary created it before main(), while it was
/// the only thread. libhv creates that logger lazily, with no lock, on its first
/// log call, so two threads making the process's first libhv calls at once race
/// on its creation (#2177).
logger_s* libhv_logger_created_before_main();

/// Absolute path of this process's private config sandbox.
///
/// Created by a static initializer before main() and torn down at exit. The
/// same initializer points the rolling-backup tiers
/// (app_constants::update::state_dir() / backup_fallback_dir()) into it, so a
/// test binary structurally cannot write the developer's $HOME/.helixscreen/
/// or /var/lib/helixscreen/ backups.
///
/// HELIX_CONFIG_DIR is deliberately NOT redirected — it is an authoritative
/// override that replaces the directory of any path passed to Config::init(),
/// so setting it process-wide would rewrite every config.init(<temp path>) in
/// the suite to one file. See the rationale in helix_test_fixture.cpp.
/// Path-shaped isolation is done per-subsystem in reset_config_singleton().
const std::string& config_sandbox_dir();

/// Return the Config singleton to a clean, sandboxed state: path inside the
/// sandbox, empty data, no active printer, not read-only, and no leftover
/// settings file on disk. Called before every TEST_CASE by the isolation
/// listener and by every HelixTestFixture ctor/dtor (which also covers each
/// SECTION leaf).
void reset_config_singleton();

/// Records the theme as it stands: the active theme, its mode, the glass
/// flag and the palette manager's palettes. The first LVGLUITestFixture calls it right after its
/// theme init, once per process; that is the theme every case starts from.
void note_theme_baseline();

/// Puts the theme back to that baseline. A case that flipped the mode, replaced
/// the theme or the palettes, turned glass on or left a preview showing would otherwise hand
/// all of it to the next case, as one does that fails between two toggles.
/// Nothing moves when nothing was changed. Where no baseline was noted it puts
/// no theme back: a theme applied since is the one to leave standing.
void restore_theme();

/// For a case that asks what restore_theme() does where no theme init noted a
/// baseline: while it lives there is none. The noted baseline returns when it
/// ends, with the theme put back to it. Needs a noted baseline to hold.
class ScopedNoThemeBaseline {
  public:
    ScopedNoThemeBaseline();
    ~ScopedNoThemeBaseline();
    ScopedNoThemeBaseline(const ScopedNoThemeBaseline&) = delete;
    ScopedNoThemeBaseline& operator=(const ScopedNoThemeBaseline&) = delete;
};

} // namespace helix::test

// Base fixture for every HelixScreen test. Deterministically resets
// process-wide singletons tests are known to mutate so ordering cannot
// mask bugs. Expand reset_all() reactively as flakiness surfaces.
//
// Derive test-specific fixtures from this (LVGLTestFixture does). Plain
// non-LVGL unit tests can use it directly via TEST_CASE_METHOD.
//
// Note: the first reset_all() call initializes the subjects of the settings
// sub-managers a test is known to tear down (System, Display, Audio, Safety),
// which self-register with StaticSubjectRegistry for process-lifetime. Once
// initialized, they stay initialized — that's intentional and harmless, but
// worth knowing for future derived fixtures. Restoring them is what keeps a
// deinit_subjects() in one test from withdrawing those XML subject names for
// the rest of the binary; see the rationale in reset_all().
class HelixTestFixture {
  public:
    HelixTestFixture();          // calls reset_all() on entry — idempotent
    virtual ~HelixTestFixture(); // calls reset_all() on exit — leaves clean slate

    HelixTestFixture(const HelixTestFixture&) = delete;
    HelixTestFixture& operator=(const HelixTestFixture&) = delete;
    HelixTestFixture(HelixTestFixture&&) = delete;
    HelixTestFixture& operator=(HelixTestFixture&&) = delete;

    // List expands reactively. Keep small; don't over-reset. Public because the
    // test runner's listener also calls it before every case (tests/test_main.cpp),
    // with @p case_start, which also starts the costlier owners fresh.
    static void reset_all(bool case_start = false);
    /// Panels a run leaves behind die in static destruction, with no
    /// Application::shutdown() ahead of them, and their destructors log after spdlog's
    /// registry is gone. Call once the run has ended.
    static void keep_logger_for_exit();

    // The global PrinterState part of reset_all(): its plain data and its print
    // lifecycle. Both need its subjects up, so a fixture that tears them down
    // calls this first.
    static void reset_printer_state();

    /// Rebinds the singletons that observe the global PrinterState: AmsState keeps its
    /// subjects, PrintControlButtons starts fresh. A fixture that re-initializes the
    /// global PrinterState calls this after, or their observers stay on the dead subjects.
    static void restart_printer_state_observers();

  private:
    /// A test that calls ObserverGuard::invalidate_all() to simulate teardown would
    /// otherwise leave every guard created before it, and destroyed after it, skipping
    /// removal from subjects that were never freed.
    uint64_t observer_epoch_at_entry_;
};
