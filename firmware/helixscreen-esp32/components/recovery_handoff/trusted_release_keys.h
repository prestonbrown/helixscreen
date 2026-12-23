// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The keys an ESP32 build trusts for its channel manifests: the compiled-in release keys, or
// CONFIG_HELIX_OTA_TEST_PUBKEY with CONFIG_HELIX_OTA_TEST_PQ_PUBKEYS on every channel for a bench
// test against a local mirror.

#include "sdkconfig.h"
#include "system/release_signature.h"

#include <string>

namespace helix::esp {

inline release_signature::ChannelKeys trusted_release_keys() {
    static const std::string test_key = CONFIG_HELIX_OTA_TEST_PUBKEY;
    // A Kconfig string holds one line, so the bench key lines come space-separated.
    static const std::string test_pq_keys = [] {
        std::string keys = CONFIG_HELIX_OTA_TEST_PQ_PUBKEYS;
        for (char& c : keys)
            c = c == ' ' ? '\n' : c;
        return keys;
    }();
    if (!test_key.empty() || !test_pq_keys.empty())
        return {test_key, test_key, test_pq_keys, test_pq_keys};
    return release_signature::kTrustedKeys;
}

} // namespace helix::esp
