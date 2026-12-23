// SPDX-License-Identifier: GPL-3.0-or-later
#include "rpc_error_policy.h"

#include "catch_amalgamated.hpp"

using helix::rpc_error_policy::CallerIntent;
using helix::rpc_error_policy::decide;
using helix::rpc_error_policy::Decision;
using helix::rpc_error_policy::method_has_broadcast_channel;
using helix::rpc_error_policy::RequestFacts;

namespace {
// What the caller promised.
constexpr CallerIntent nobody{/*silent=*/false, /*surfaces_errors=*/false};
constexpr CallerIntent quiet{/*silent=*/true, /*surfaces_errors=*/false};
constexpr CallerIntent shows{/*silent=*/false, /*surfaces_errors=*/true};
constexpr CallerIntent quiet_and_shows{/*silent=*/true, /*surfaces_errors=*/true};

// What the request is. `gcode` is mirrored by Klipper as a `!!` line, so
// GcodeErrorRouter reports it; `plain_rpc` has no second channel.
constexpr RequestFacts gcode{/*has_broadcast_channel=*/true, /*suppress_all=*/false};
constexpr RequestFacts plain_rpc{/*has_broadcast_channel=*/false, /*suppress_all=*/false};
constexpr RequestFacts muted{/*has_broadcast_channel=*/true, /*suppress_all=*/true};
} // namespace

// --- Method classification ----------------------------------------------------

TEST_CASE("only printer.gcode.script carries a `!!` broadcast channel",
          "[error-center][rpc-error-policy]") {
    REQUIRE(method_has_broadcast_channel("printer.gcode.script"));
    REQUIRE_FALSE(method_has_broadcast_channel("server.files.list"));
    REQUIRE_FALSE(method_has_broadcast_channel("printer.emergency_stop"));
    REQUIRE_FALSE(method_has_broadcast_channel(""));
    // Whole-string, not prefix — a longer method name must not trip it.
    REQUIRE_FALSE(method_has_broadcast_channel("printer.gcode.script.extra"));
}

// --- The decision for every intent x request shape ---------------------------

// Zero reports is the silent-failure bug; two is the key69 bug. The one case with
// none is a caller that opted out of automatic UI on a method with no broadcast
// channel: it asked for silence and there is no richer surface to fall back to.
TEST_CASE("each intent and request shape gets the one surface that should speak",
          "[error-center][rpc-error-policy][key69]") {
    struct Row {
        const char* speaker;
        CallerIntent intent;
        RequestFacts facts;
        bool emit_generic_toast;
        bool record_for_dedup; // silences the `!!` router
    };
    // `silent` means "no automatic toast from us", not "the user has been told", and a
    // log-only error callback is not a report either: the router must still speak.
    const Row rows[] = {
        {"gcode nobody claims: router", nobody, gcode, false, false},
        {"gcode silent: router", quiet, gcode, false, false},
        {"gcode caller surfaces: caller", shows, gcode, false, true},
        {"gcode silent and surfaces: caller", quiet_and_shows, gcode, false, true},
        {"rpc nobody claims: generic toast", nobody, plain_rpc, true, true},
        {"rpc silent: nobody", quiet, plain_rpc, false, false},
        {"rpc caller surfaces: caller", shows, plain_rpc, false, true},
        {"rpc silent and surfaces: caller", quiet_and_shows, plain_rpc, false, true},
        // Recording during teardown would leave the correlation window poisoned past a
        // reconnect, eating the first real error after recovery.
        {"muted, nobody claims", nobody, muted, false, false},
        {"muted, silent", quiet, muted, false, false},
        {"muted, caller surfaces", shows, muted, false, false},
        {"muted, silent and surfaces", quiet_and_shows, muted, false, false},
    };
    for (const Row& r : rows) {
        INFO(r.speaker);
        const Decision d = decide(r.intent, r.facts);
        CHECK(d.emit_generic_toast == r.emit_generic_toast);
        CHECK(d.record_for_dedup == r.record_for_dedup);
    }
}
