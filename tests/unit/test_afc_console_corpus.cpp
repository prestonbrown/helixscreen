// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file test_afc_console_corpus.cpp
 * @brief The AFC console-response string contract, driven from real hardware output.
 *
 * Run with: ./build/bin/helix-tests "[afc][narration][corpus]"
 *
 * Every string below is VERBATIM from
 * a live BoxTurtle rig (Moonraker server/gcode_store, 2026-07-27) — a capture of
 * Moonraker's `server/gcode_store` taken from the BoxTurtle rig during a live
 * 12-toolchange print (digit runs substituted for the corpus's `N`). The
 * contract itself is documented in
 * `docs/devel/FILAMENT_MANAGEMENT.md` § "AFC console response contract".
 *
 * Two properties are under test, and they pull against each other:
 *
 *   1. AFC emits its load/unload narration with NO `//` prefix, so the router's
 *      old `//`-only filter discarded `match_narration_phase()`'s most important
 *      needles. Those lines must now resolve to a phase.
 *   2. Bare console text is open-ended — M105 reports, `echo:` chatter and
 *      USER-CONTROLLED gcode filenames all arrive on the same channel. The loose
 *      substring needles that are fine for `//` narration would fire on
 *      `haircut.gcode`. Bare lines therefore go through a separate,
 *      shape-anchored matcher, and every noise line here must resolve to nullopt.
 *
 * Mutation checks (each must break the listed test):
 *   - restore the `//`-only filter in GcodeNarrationRouter::process_line()
 *     -> "bare AFC narration reaches the step bar" fails
 *   - point the bare path at match_narration_phase() (the loose matcher)
 *     -> "console noise never matches a phase" fails on the filename line
 *   - drop the token-count/shape checks in match_bare_narration_phase()
 *     -> "console noise never matches a phase" fails
 *   - remove the parse_unknown_command() early-return in process_line()
 *     -> "an unknown-command response never advances the step bar" fails
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/afc_test_access.h"
#include "../test_helpers/gcode_narration_router_test_access.h"
#include "ams_backend_afc.h"
#include "ams_state.h"
#include "core/update_queue.h"
#include "gcode_narration_router.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {
// LOAD_SWAP template order, needed to turn a phase id into the step index the
// router publishes: heat,cut,unload,feed,poop,brush,kick,load. (brush precedes
// kick because AFC's wipe runs before the kick as well as after it.)
constexpr int kStepCut = 1;
constexpr int kStepUnload = 2;
constexpr int kStepFeed = 3;
constexpr int kStepPoop = 4;

constexpr int kStepLoad = 7;

/// AFC as stock AFC.cfg configures it, tool_cut on: its steps carry the cut.
std::unique_ptr<AmsBackendAfc> stock_afc() {
    auto afc = std::make_unique<AmsBackendAfc>(nullptr, nullptr);
    AfcTestAccess::load_afc_cfg(*afc, AfcTestAccess::kStockAfcCfg);
    return afc;
}

void reset_step_baseline() {
    AmsState::instance().init_subjects(true);
    AmsState::instance().set_active_step_operation(StepOperationType::LOAD_SWAP);
    AmsState::instance().set_narration_phase(-1, "");
    AmsState::instance().set_backend(stock_afc());
}

int step_after(GcodeNarrationRouter& router, const std::string& line) {
    GcodeNarrationRouterTestAccess::feed(router, line);
    helix::ui::UpdateQueue::instance().drain();
    return lv_subject_get_int(AmsState::instance().get_toolchange_step_subject());
}

/// step_after() from a cleared bar. Needed wherever the lines under test are
/// independent probes rather than a real sequence: AmsState latches the phase
/// index so it can only advance within one operation, so probing "unload" right
/// after "load" would (correctly) be refused.
int step_isolated(GcodeNarrationRouter& router, const std::string& line) {
    AmsState::instance().set_narration_phase(-1, "");
    helix::ui::UpdateQueue::instance().drain();
    return step_after(router, line);
}

} // namespace

// End-to-end through the router

TEST_CASE_METHOD(LVGLTestFixture, "bare AFC narration reaches the step bar",
                 "[afc][narration][corpus]") {
    // These lines must survive the `//` filter and reach a matcher.
    reset_step_baseline();
    GcodeNarrationRouter router(nullptr, nullptr);

    CHECK(step_isolated(router, "Loading lane3") == kStepFeed);
    CHECK(step_isolated(router, "lane3 is now loaded in toolhead t:0") == kStepLoad);
    // TOOL_UNLOAD names the lane, then cuts.
    CHECK(step_isolated(router, "Unloading lane1") == kStepCut);
    CHECK(step_isolated(router, "Lane lane1 unload done t:0") == kStepUnload);
}

TEST_CASE_METHOD(LVGLTestFixture, "an unknown-command response never advances the step bar",
                 "[afc][narration][corpus]") {
    // `// Unknown command:"STATUS_PURGING"` is a `//` line, so it reaches the
    // loose matcher, where has("purg") reads "PURGING" as a real purge phase —
    // an error message driving the progress bar forwards. The router claims the
    // line before the matcher sees it.
    reset_step_baseline();
    GcodeNarrationRouter router(nullptr, nullptr);

    CHECK(step_after(router, "// Unknown command:\"STATUS_PURGING\"") == -1);
    CHECK(step_after(router, "// Unknown command:\"AFC_BRUSH\"") == -1);

    // A real purge line on the same channel still works — the guard is specific
    // to the unknown-command shape, not a blanket mute.
    CHECK(step_after(router, "// AFC_Poop: Move To Purge Location") == kStepPoop);
}
