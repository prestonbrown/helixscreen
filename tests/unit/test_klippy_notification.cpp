// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_klippy_notification.cpp
 * @brief What each notify_klippy_* notification means, as both the desktop and
 *        ESP32 Moonraker clients act on it.
 */

#include "klippy_notification.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("each notify_klippy_* notification decides state, abandon and rediscover",
          "[klippy][notification]") {
    struct Row {
        const char* method;
        bool discovery_completed;
        KlippyNotificationKind kind;
        KlippyState state;
        bool abandon, rediscover;
        MoonrakerEventType event;
        bool error;
    };
    using K = KlippyNotificationKind;
    using E = MoonrakerEventType;
    const char* const down = "notify_klippy_disconnected";
    const char* const shut = "notify_klippy_shutdown";
    const char* const up = "notify_klippy_ready";
    const auto S = KlippyState::SHUTDOWN;
    const auto R = KlippyState::READY;
    const Row rows[] = {
        {down, false, K::Disconnected, S, true, false, E::KLIPPY_DISCONNECTED, true},
        {down, true, K::Disconnected, S, true, false, E::KLIPPY_DISCONNECTED, true},
        // Shutdown rediscovers only when discovery never completed.
        {shut, false, K::Shutdown, S, false, true, E::KLIPPY_SHUTDOWN, true},
        {shut, true, K::Shutdown, S, false, false, E::KLIPPY_SHUTDOWN, true},
        {up, false, K::Ready, R, false, true, E::KLIPPY_READY, false},
        {up, true, K::Ready, R, false, true, E::KLIPPY_READY, false},
    };
    for (const Row& row : rows) {
        CAPTURE(row.method, row.discovery_completed);
        const auto n = classify_klippy_notification(row.method, row.discovery_completed);
        REQUIRE(n);
        CHECK(n->kind == row.kind);
        CHECK(n->state == row.state);
        CHECK(n->abandon_requests == row.abandon);
        CHECK(n->rediscover == row.rediscover);
        CHECK(n->event.type == row.event);
        CHECK(n->event.is_error == row.error);
    }
    CHECK_FALSE(classify_klippy_notification("notify_status_update", false));
    CHECK_FALSE(classify_klippy_notification("notify_klippy", false));
    CHECK_FALSE(classify_klippy_notification("", true));
}
