// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_webcam_url_resolution.cpp
 * @brief Unit tests for webcam URL resolution and snapshot-endpoint usability.
 *
 * Two discovery rules:
 *  1. MoonrakerAPI::resolve_webcam_url() port handling — strip the port only for
 *     the Moonraker-direct case (:7125, webcam lives on the :80 reverse proxy);
 *     keep the port for reverse-proxy connections (e.g. a Creality K2 on :4408).
 *  2. helix::is_usable_snapshot_url() — reject HTML viewer pages (/snapshot.html,
 *     /camera.html) so the discovery snapshot fallback never enters a never-decodes
 *     snapshot-only mode.
 */

#include "../../include/moonraker_api.h"
#include "../../include/moonraker_client_mock.h"
#include "../../include/moonraker_discovery_sequence.h"
#include "../../include/printer_state.h"
#include "../../lvgl/lvgl.h"
#include "../ui_test_utils.h"

#include <memory>
#include <string>
#include <utility>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

// Helper: build a MoonrakerAPI with an explicit HTTP base URL and resolve a url.
std::string resolve_with_base(const std::string& base, const std::string& url) {
    MoonrakerClientMock mock(MoonrakerClientMock::PrinterType::VORON_24);
    PrinterState state;
    state.init_subjects(false);
    MoonrakerAPI api(mock, state);
    api.set_http_base_url(base);
    std::string out = url;
    api.resolve_webcam_url(out);
    return out;
}
} // namespace

TEST_CASE("resolve_webcam_url resolves a relative URL against the HTTP base", "[api][webcam]") {
    struct Row {
        const char* base;
        const char* url;
        const char* resolved;
    };
    const Row rows[] = {
        // Direct to Moonraker: the reverse proxy on :80 serves the webcam.
        {"http://192.168.1.112:7125", "/webcam/?action=stream",
         "http://192.168.1.112/webcam/?action=stream"},
        // Through a reverse proxy (a K2 on :4408) the webcam shares its port.
        {"http://192.168.1.74:4408", "/snapshot.html", "http://192.168.1.74:4408/snapshot.html"},
        {"http://192.168.1.74:4408", "/webcam/?action=snapshot",
         "http://192.168.1.74:4408/webcam/?action=snapshot"},
        {"http://camera.local", "/webcam/?action=stream",
         "http://camera.local/webcam/?action=stream"},
        {"http://192.168.1.74:4408", "http://10.0.0.5:8080/?action=stream",
         "http://10.0.0.5:8080/?action=stream"},
        {"http://192.168.1.112:7125", "https://cam.example.com/stream.mjpg",
         "https://cam.example.com/stream.mjpg"},
        {"http://192.168.1.74:4408", "", ""},
        {"", "/webcam/?action=stream", "/webcam/?action=stream"},
        // A base with no scheme separator is prepended as-is.
        {"garbage-no-scheme", "/webcam", "garbage-no-scheme/webcam"},
    };
    for (const Row& row : rows) {
        CAPTURE(row.base, row.url);
        CHECK(resolve_with_base(row.base, row.url) == row.resolved);
    }
}

// The K2 "iframe" service advertises HTML viewer pages, which never decode.
TEST_CASE("is_usable_snapshot_url accepts image endpoints, not HTML pages", "[discovery][webcam]") {
    const std::pair<const char*, bool> rows[] = {
        {"/snapshot.html", false},
        {"/camera.html", false},
        {"/Snapshot.HTML", false},
        {"http://192.168.1.74:4408/snapshot.html", false},
        {"", false},
        {"/webcam/?action=snapshot", true},
        {"http://127.0.0.1:8080/?action=snapshot", true},
        {"/snapshot.jpg", true},
        {"/cam.jpeg", true},
        {"/frame.PNG", true},
        // .html in the query is not the path.
        {"/webcam/?action=snapshot&page=foo.html", true},
    };
    for (const auto& [url, usable] : rows) {
        CAPTURE(url);
        CHECK(is_usable_snapshot_url(url) == usable);
    }
}
