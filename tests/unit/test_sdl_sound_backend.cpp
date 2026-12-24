// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#ifdef HELIX_DISPLAY_SDL

#include "../test_helpers/render_source_probe.h"
#include "sdl_sound_backend.h"

#include <SDL.h>
#include <chrono>

#include "../catch_amalgamated.hpp"

// The source captures a tracker its owner destroys as soon as
// clear_render_source() returns (prestonbrown/helixscreen#2010).
TEST_CASE("SDL clear_render_source waits out a render call in flight", "[sound][sdl][2161]") {
    SDL_setenv("SDL_AUDIODRIVER", "dummy", 1);
    helix::test::RenderSourceProbe probe;
    SDLSoundBackend backend;
    if (!backend.initialize()) {
        SKIP("no audio device available");
    }
    backend.set_render_source(probe.source());
    backend.resume();

    // A finished call behind it and one in flight: the clear has one whole
    // call in front of it and a measured length to compare with.
    REQUIRE(probe.wait_for_call_in_flight());

    // Waiting out the call in flight is bounded by that one call. The dummy
    // device paces its callbacks, so this pins the promise clear() makes to
    // the owner; the loop that never blocks is RenderSourceSlot's own case
    // (prestonbrown/helixscreen#2161).
    const auto clear_started = std::chrono::steady_clock::now();
    backend.clear_render_source();
    const auto clear_wait = std::chrono::steady_clock::now() - clear_started;
    CHECK(helix::test::within_one_call(clear_wait, probe.last_call()));
    CHECK(probe.captured_gone());

    CHECK_FALSE(probe.in_call());
    CHECK(probe.no_call_after(probe.calls()));

    backend.shutdown();
}

#endif // HELIX_DISPLAY_SDL
