// SPDX-License-Identifier: GPL-3.0-or-later
#include "env_knobs.h"
#include "theme_token_table.h"

#include <cstdlib>
#include <cstring>
#include <iterator>

namespace helix::theme_tokens {

bool enabled() {
    static const bool on = [] {
        if (const char* env = std::getenv("HELIX_TOKEN_TABLE")) {
            return env_truthy(env);
        }
        // Installed builds read the table; dev builds scan.
        //
        // Aggregating tokens live reopens every top-level ui_xml file once per
        // aggregation call, ~28 times a boot, and that scan is most of what
        // theme_manager_init spends: 7.2s of a 16.8s splash on a 480x272 QIDI Q2
        // reading from eMMC. The table answers the same queries with no I/O.
        //
        // ESP32 ships ui_xml as a read-only frogfs image and cross-built release
        // targets install files nobody edits in place, which is already why hot
        // reload defaults off there (RuntimeConfig::hot_reload_enabled). A native
        // dev build keeps scanning so edit-XML-and-relaunch still moves tokens,
        // and HELIX_TOKEN_TABLE=0 restores scanning on a device that needs it.
#if defined(HELIX_PLATFORM_ESP32) || defined(HELIX_RELEASE_BUILD) ||                               \
    defined(HELIX_TOKEN_TABLE_DEFAULT_ON)
        return true;
#else
        return false;
#endif
    }();
    return on;
}

namespace {

// The TokenType named by an element ("px"), or -1 for a name the table has no type for.
int type_index(const char* element_type) {
    for (size_t t = 0; t < std::size(kTokenTypeNames); ++t) {
        if (std::strcmp(kTokenTypeNames[t], element_type) == 0) {
            return static_cast<int>(t);
        }
    }
    return -1;
}

} // namespace

bool covers(const char* element_type) {
    const int type = type_index(element_type);
    for (size_t i = 0; i < k_token_table_count; ++i) {
        if (k_token_table[i].type == type) {
            return true;
        }
    }
    return false;
}

bool answers_from_table(bool table_enabled, const char* element_type, const char* directory,
                        const char* canonical_dir) {
    if (!table_enabled || element_type == nullptr || directory == nullptr ||
        canonical_dir == nullptr) {
        return false;
    }
    return covers(element_type) && std::strcmp(directory, canonical_dir) == 0;
}

std::unordered_map<std::string, std::string> for_element(const char* element_type) {
    std::unordered_map<std::string, std::string> out;
    const int type = type_index(element_type);
    for (size_t i = 0; i < k_token_table_count; ++i) {
        const TokenEntry& e = k_token_table[i];
        if (e.type == type) {
            out[k_token_names + e.name] = k_token_values + e.value;
        }
    }
    return out;
}

std::unordered_map<std::string, std::string> for_suffix(const char* element_type,
                                                        const char* suffix) {
    std::unordered_map<std::string, std::string> out;
    const size_t slen = std::strlen(suffix);
    const int type = type_index(element_type);
    for (size_t i = 0; i < k_token_table_count; ++i) {
        const TokenEntry& e = k_token_table[i];
        if (e.type != type) {
            continue;
        }
        const char* name = k_token_names + e.name;
        const size_t nlen = std::strlen(name);
        // Same predicate as the runtime scanner (ends_with_suffix): name must
        // be at least as long as the suffix and end with it; key is the
        // stripped base (empty when the name IS the suffix, matching the
        // scanner).
        if (nlen >= slen && std::strcmp(name + nlen - slen, suffix) == 0) {
            out[std::string(name, nlen - slen)] = k_token_values + e.value;
        }
    }
    return out;
}

} // namespace helix::theme_tokens
