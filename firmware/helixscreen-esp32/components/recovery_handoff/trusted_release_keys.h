// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The minisign keys an ESP32 build trusts for its channel manifests: the compiled-in release
// keys, or CONFIG_HELIX_OTA_TEST_PUBKEY on every channel for a bench test against a local mirror.

#include "sdkconfig.h"
#include "system/release_signature.h"

#include <string>

namespace helix::esp {

inline release_signature::ChannelKeys trusted_release_keys() {
    static const std::string test_key = CONFIG_HELIX_OTA_TEST_PUBKEY;
    if (!test_key.empty())
        return {test_key, test_key};
    return release_signature::kTrustedKeys;
}

} // namespace helix::esp
