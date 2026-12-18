// SPDX-License-Identifier: GPL-3.0-or-later

#include "system/ios_storage.h"

#include "../catch_amalgamated.hpp"

using helix::ios_storage_layout;

// SDL reports both directories with a trailing slash; the data root is the bundle
// as given and the config dir sits one level under the writable app directory.
TEST_CASE("The iOS layout reads the bundle in place and writes config under the app dir",
          "[platform][ios]") {
    const auto layout =
        ios_storage_layout("/apps/HelixScreen.app/", "/data/Library/Application Support/H/");
    CHECK(layout.data_dir == "/apps/HelixScreen.app");
    CHECK(layout.config_dir == "/data/Library/Application Support/H/config");

    const auto bare = ios_storage_layout("/apps/HelixScreen.app", "/data/H");
    CHECK(bare.data_dir == "/apps/HelixScreen.app");
    CHECK(bare.config_dir == "/data/H/config");
}
