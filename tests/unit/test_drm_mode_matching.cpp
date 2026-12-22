// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_drm_mode_matching.cpp
 * @brief Unit tests for DRM mode matching helper used by the DRM backend
 *        to honor -s (requested resolution) against the connector's modelist.
 */

#include "../../include/drm_mode_matching.h"

#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("find_matching_mode picks the exact size, whatever the refresh", "[drm_mode_matching]") {
    struct Row {
        const char* name;
        std::vector<DrmModeInfo> modes;
        int width;
        int height;
        int index;
    };
    const Row rows[] = {
        {"empty list", {}, 1024, 600, DrmModeMatch::kNoMatch},
        {"mid-list",
         {{1920, 1080, 60, false},
          {1280, 720, 60, false},
          {1024, 600, 60, false},
          {800, 480, 60, true}},
         1024,
         600,
         2},
        {"no match",
         {{1920, 1080, 60, true}, {800, 480, 60, false}},
         1234,
         567,
         DrmModeMatch::kNoMatch},
        {"other refresh", {{1024, 600, 30, false}}, 1024, 600, 0},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(find_matching_mode(row.modes, row.width, row.height) == row.index);
    }
}

TEST_CASE("find_preferred_mode_index: the first preferred, else the first", "[drm_mode_matching]") {
    CHECK(find_preferred_mode_index(
              {{1920, 1080, 60, false}, {1280, 720, 60, true}, {800, 480, 60, true}}) == 1);
    CHECK(find_preferred_mode_index({{1920, 1080, 60, false}, {800, 480, 60, false}}) == 0);
    CHECK(find_preferred_mode_index({}) == DrmModeMatch::kNoMatch);
}

TEST_CASE("find_best_downscale_mode steps an oversize preferred mode down", "[drm_mode_matching]") {
    struct Row {
        const char* name;
        std::vector<DrmModeInfo> modes;
        int index; ///< against a 1920 threshold
    };
    const Row rows[] = {
        {"preferred within threshold",
         {{1920, 1080, 60, true}, {1280, 720, 60, false}},
         DrmModeMatch::kNoMatch},
        {"both axes at threshold", {{1920, 1920, 60, true}}, DrmModeMatch::kNoMatch},
        {"highest sub-threshold",
         {{2560, 1440, 60, true},
          {1920, 1080, 60, false},
          {1280, 720, 60, false},
          {640, 480, 60, false}},
         1},
        {"portrait panel",
         {{1440, 2560, 60, true}, {720, 1280, 60, false}, {480, 800, 60, false}},
         1},
        {"tie broken by refresh",
         {{2560, 1440, 60, true}, {1920, 1080, 30, false}, {1920, 1080, 60, false}},
         2},
        {"nothing small enough",
         {{2560, 1440, 60, true}, {3840, 2160, 30, false}},
         DrmModeMatch::kNoMatch},
        {"empty list", {}, DrmModeMatch::kNoMatch},
        {"preferred not first",
         {{1280, 720, 60, false}, {1440, 2560, 60, true}, {1920, 1080, 60, false}},
         2},
        // With no preferred flag, mode 0 stands in for it.
        {"unflagged, mode 0 small",
         {{1280, 720, 60, false}, {2560, 1440, 60, false}},
         DrmModeMatch::kNoMatch},
        {"unflagged, mode 0 large", {{2560, 1440, 60, false}, {1920, 1080, 60, false}}, 1},
        {"one axis over", {{1920, 2560, 60, true}, {1280, 720, 60, false}}, 1},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(find_best_downscale_mode(row.modes, 1920) == row.index);
    }
}
