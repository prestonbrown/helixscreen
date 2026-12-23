// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_thumbnail_cache_request.cpp
 * @brief ThumbnailRequest and the unified guarded fetch core.
 *
 * ThumbnailCache::fetch(ThumbnailRequest, ThumbnailLoadContext, ...) is the one
 * entry point every consumer is being moved onto. Its whole reason to exist is
 * the staleness guard: a load that a newer request has superseded must never
 * reach the caller's success callback, because that callback writes a widget or
 * a subject describing a file the UI has already moved off.
 *
 * A fetch with a null api and nothing cached only calls on_error, so
 * "on_success did not fire" would hold without the guard. These tests plant a
 * real file first and check both a live and a superseded context.
 */

#include "../../include/async_lifetime_guard.h"
#include "../../include/core/update_queue.h"
#include "../../include/thumbnail_cache.h"
#include "../../include/thumbnail_load_context.h"
#include "../../include/thumbnail_processor.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/thumbnail_test_png.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

/// Fixed target rather than get_target_for_display(): the pre-scaled key must
/// be identical between the plant and the lookup, and must not depend on which
/// display the test binary happens to have created.
helix::ThumbnailTarget target_120() {
    helix::ThumbnailTarget t;
    t.width = 120;
    t.height = 120;
    return t;
}

/// Unique per process so a leftover from another shard cannot answer for us.
std::string unique_key(const char* tag) {
    return std::string("thumb_request_") + tag + "_" + std::to_string(::getpid()) + ".png";
}

/// A fetch that reaches process_and_callback has delivered nothing by the time
/// fetch() returns: the pre-scale runs on the processor pool and its result is
/// marshalled back through UpdateQueue. Join the pool, then drain — repeatedly,
/// because a drained callback can commit more pool work.
void settle(const std::function<bool()>& done) {
    for (int i = 0; i < 20 && !done(); ++i) {
        helix::ThumbnailProcessor::instance().wait_for_completion();
        helix::ui::UpdateQueue::instance().drain();
    }
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "ThumbnailRequest: a cached render reaches a live request and a fresh source",
                 "[thumbnail][request]") {
    ThumbnailCache cache;
    auto& processor = helix::ThumbnailProcessor::instance();
    // The detail target the active-print consumers build their request from.
    const helix::ThumbnailTarget target =
        helix::ThumbnailProcessor::get_target_for_display(helix::ThumbnailSize::Detail);
    const std::string key = unique_key("live");

    // A real pre-scaled file, so fetch() resolves at once with something to deliver.
    const auto planted = processor.process_sync(kTinyPng, key, target);
    REQUIRE(planted.success);
    REQUIRE(ThumbnailCache::is_lvgl_path(planted.output_path));

    ThumbnailRequest req;
    req.key = key;
    req.target = target;
    CHECK(cache.get_if_cached(req) == planted.output_path);

    std::atomic<uint32_t> gen{0};
    helix::AsyncLifetimeGuard guard;
    std::string delivered;
    std::string reported_error;
    const auto fetch = [&](const ThumbnailLoadContext& ctx) {
        delivered.clear();
        reported_error.clear();
        cache.fetch(
            req, ctx, [&delivered](const std::string& path, bool) { delivered = path; },
            [&reported_error](const std::string& error) { reported_error = error; });
    };

    fetch(ThumbnailLoadContext::create(guard, &gen));
    CHECK(delivered == planted.output_path);
    CHECK(reported_error.empty());

    // A newer request supersedes the context before its callback can run.
    auto superseded = ThumbnailLoadContext::create(guard, &gen);
    ++gen;
    REQUIRE_FALSE(superseded.is_valid());
    fetch(superseded);
    CHECK(delivered.empty());

    // A source newer than the cached file is fetched again, which with no API fails.
    req.source_modified = 4102444800; // 2100-01-01
    fetch(ThumbnailLoadContext::create(guard, &gen));
    CHECK(delivered.empty());
    CHECK_FALSE(reported_error.empty());

    cache.invalidate(key);
}

/// A failed pre-scale hands the caller the raw PNG with degraded = true. The two cases
/// below drive the same entry point and differ only in whether the planted PNG decodes.

TEST_CASE_METHOD(LVGLTestFixture, "ThumbnailRequest: format selects PNG or pre-scaled on fetch",
                 "[thumbnail][request]") {
    ThumbnailCache cache;
    const helix::ThumbnailTarget target = target_120();

    // Both keys start identically: a decodable PNG in the cache and no .bin, so
    // the ONLY thing that can differ downstream is which branch fetch() took.
    const std::string pre_key = unique_key("fetchfmt_pre");
    const std::string png_key = unique_key("fetchfmt_png");
    cache.invalidate(pre_key);
    cache.invalidate(png_key);
    plant_cached_png(cache, pre_key, kTinyPng);
    plant_cached_png(cache, png_key, kTinyPng);

    std::atomic<uint32_t> gen{0};
    helix::AsyncLifetimeGuard guard;

    // --- Prescaled: must run the pre-scaler and hand back a .bin. ---
    ThumbnailRequest pre_req;
    pre_req.key = pre_key;
    pre_req.target = target;
    REQUIRE(cache.get_if_cached(pre_req).empty()); // no .bin yet

    bool pre_fired = false;
    bool pre_degraded = true;
    std::string pre_delivered;
    {
        auto ctx = ThumbnailLoadContext::create(guard, &gen);
        cache.fetch(
            pre_req, ctx,
            [&](const std::string& path, bool degraded) {
                pre_fired = true;
                pre_degraded = degraded;
                pre_delivered = path;
            },
            [](const std::string& error) { FAIL_CHECK("unexpected prescaled error: " << error); });
        settle([&pre_fired] { return pre_fired; });
    }
    REQUIRE(pre_fired);
    REQUIRE(pre_delivered.size() > 4);
    CHECK(pre_delivered.substr(pre_delivered.size() - 4) == ".bin");
    CHECK_FALSE(pre_degraded);

    // --- FullPng: must hand back the cached PNG, untouched by the pre-scaler. ---
    ThumbnailRequest png_req;
    png_req.key = png_key;
    png_req.target = target;
    png_req.format = ThumbnailRequest::ThumbnailFormat::FullPng;

    bool png_fired = false;
    // Seeded true so a callback that never runs cannot read as a passing check.
    bool png_degraded = true;
    std::string png_delivered;
    {
        auto ctx = ThumbnailLoadContext::create(guard, &gen);
        cache.fetch(
            png_req, ctx,
            [&](const std::string& path, bool degraded) {
                png_fired = true;
                png_degraded = degraded;
                png_delivered = path;
            },
            [](const std::string& error) { FAIL_CHECK("unexpected PNG error: " << error); });
        settle([&png_fired] { return png_fired; });
    }
    REQUIRE(png_fired);
    CHECK(png_delivered == ThumbnailCache::to_lvgl_path(cache.get_cache_path(png_key)));
    // A PNG delivered because a PNG was asked for is not a degraded fallback.
    CHECK_FALSE(png_degraded);

    // And the pre-scaler was never invoked for this key - which is the part a
    // FullPng branch that silently fell through to fetch_optimized would fail.
    ThumbnailRequest png_as_bin;
    png_as_bin.key = png_key;
    png_as_bin.target = target;
    CHECK(cache.get_if_cached(png_as_bin).empty());

    // --- The staleness guard must still apply on the FullPng branch. ---
    const std::string stale_key = unique_key("fetchfmt_stale");
    cache.invalidate(stale_key);
    plant_cached_png(cache, stale_key, kTinyPng);

    ThumbnailRequest stale_req;
    stale_req.key = stale_key;
    stale_req.target = target;
    stale_req.format = ThumbnailRequest::ThumbnailFormat::FullPng;
    // Pinned: without a real cache hit "nothing fired" would be trivially true.
    REQUIRE_FALSE(cache.get_if_cached(stale_req).empty());

    auto stale_ctx = ThumbnailLoadContext::create(guard, &gen);
    ++gen;
    REQUIRE_FALSE(stale_ctx.is_valid());

    bool stale_fired = false;
    cache.fetch(
        stale_req, stale_ctx, [&stale_fired](const std::string&, bool) { stale_fired = true; },
        nullptr);
    settle([] { return false; });
    CHECK_FALSE(stale_fired);

    cache.invalidate(pre_key);
    cache.invalidate(png_key);
    cache.invalidate(stale_key);
}

TEST_CASE_METHOD(LVGLTestFixture, "ThumbnailCache: the PNG fallback reports degraded=true",
                 "[thumbnail][request]") {
    ThumbnailCache cache;
    const helix::ThumbnailTarget target = target_120();
    const std::string key = unique_key("degraded_true");
    cache.invalidate(key);

    // Exists, so fetch_optimized takes its "PNG is cached" branch; undecodable,
    // so the pre-scale fails and process_and_callback substitutes this file.
    const std::vector<uint8_t> not_a_png(64, 0x7F);
    plant_cached_png(cache, key, not_a_png);

    ThumbnailRequest req;
    req.key = key;
    req.target = target;

    REQUIRE(cache.get_if_cached(req).empty());

    std::atomic<uint32_t> gen{0};
    helix::AsyncLifetimeGuard guard;
    auto ctx = ThumbnailLoadContext::create(guard, &gen);

    bool fired = false;
    bool degraded = false;
    std::string delivered;
    std::string reported_error;

    cache.fetch(
        req, ctx,
        [&](const std::string& path, bool is_degraded) {
            fired = true;
            degraded = is_degraded;
            delivered = path;
        },
        [&reported_error](const std::string& error) { reported_error = error; });

    settle([&fired] { return fired; });

    INFO("error reported: " << reported_error);
    // The fallback is delivered through the SUCCESS channel - that is the whole
    // problem this flag exists to make visible.
    REQUIRE(fired);
    CHECK(degraded);
    CHECK(delivered == ThumbnailCache::to_lvgl_path(cache.get_cache_path(key)));

    cache.invalidate(key);
}

/// An error callback captures the same owner its success callback does, so a
/// dead owner must not receive it either. The live block proves this fetch
/// does report an error (no api, nothing cached); the dead block then shows it
/// is the guard that withholds it.
TEST_CASE_METHOD(LVGLTestFixture, "ThumbnailRequest: fetch withholds errors from a dead owner",
                 "[thumbnail][request]") {
    ThumbnailCache cache;
    ThumbnailRequest req;
    req.key = unique_key("dead_owner_error");
    req.target = target_120();
    REQUIRE(cache.get_if_cached(req).empty());

    {
        helix::AsyncLifetimeGuard guard;
        bool error_fired = false;
        cache.fetch(req, ThumbnailLoadContext::create(guard), nullptr,
                    [&error_fired](const std::string&) { error_fired = true; });
        settle([&] { return error_fired; });
        REQUIRE(error_fired);
    }

    std::optional<helix::AsyncLifetimeGuard> guard;
    guard.emplace();
    auto ctx = ThumbnailLoadContext::create(*guard);
    guard.reset();
    REQUIRE_FALSE(ctx.is_valid());

    bool error_fired = false;
    cache.fetch(req, ctx, nullptr, [&error_fired](const std::string&) { error_fired = true; });
    settle([&] { return error_fired; });
    CHECK_FALSE(error_fired);
}
