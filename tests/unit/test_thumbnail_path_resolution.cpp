// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_thumbnail_path_resolution.cpp
 * @brief resolve_thumbnail_path(): Moonraker thumbnail path resolution
 *
 * Moonraker's metadata returns thumbnail relative_path values that are relative
 * to the gcode file's parent directory, not the gcodes root. For files in
 * subdirectories, the directory must be prepended so the download URL resolves
 * correctly. This is a known gotcha (see moonraker-home-assistant#116).
 */

#include "moonraker_types.h"

#include "../catch_amalgamated.hpp"

// A file's thumbnail path is relative to the file; the URL path is that relative path under the
// file's own directory.
TEST_CASE("resolve_thumbnail_path: a thumbnail path gets its file's directory as prefix",
          "[thumbnail][path][resolution]") {
    struct Row {
        const char* thumbnail;
        const char* dir;
        const char* expected;
    };
    const Row rows[] = {
        {".thumbs/model-300x300.png", "", ".thumbs/model-300x300.png"},
        {".thumbs/model-300x300.png", "prints", "prints/.thumbs/model-300x300.png"},
        {".thumbs/model-32x32.png", "a/b/c/d", "a/b/c/d/.thumbs/model-32x32.png"},
        {"", "prints", ""},
    };
    for (const Row& row : rows) {
        CAPTURE(row.thumbnail, row.dir);
        CHECK(resolve_thumbnail_path(row.thumbnail, row.dir) == row.expected);
    }
}
