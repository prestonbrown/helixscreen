// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "app_globals.h"
#include "platform_info.h"

#include <string>

#include "../catch_amalgamated.hpp"

TEST_CASE("writable_install_root is empty when the firmware owns the install",
          "[app_globals][paths][install_root]") {
    struct ResetOverride {
        ~ResetOverride() {
            helix::set_external_updates_default_override(-1);
        }
    } reset;
    const std::string root = "/oem/apps/helixscreen/latest";

    helix::set_external_updates_default_override(1);
    CHECK(helix::writable_install_root(root).empty());

    helix::set_external_updates_default_override(0);
    CHECK(helix::writable_install_root(root) == root);
}
