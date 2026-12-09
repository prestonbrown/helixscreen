// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace helix {

inline constexpr uint64_t kFnv1aOffsetBasis = 0xcbf29ce484222325ULL;
inline constexpr uint64_t kFnv1aPrime = 0x100000001b3ULL;

/// 64-bit FNV-1a over @p len bytes, continuing from @p h. Not cryptographic: a cheap
/// digest that changes when any byte does.
inline uint64_t fnv1a64(const void* data, size_t len, uint64_t h = kFnv1aOffsetBasis) {
    const auto* p = static_cast<const unsigned char*>(data);
    for (size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= kFnv1aPrime;
    }
    return h;
}

/// fnv1a64() over the bytes of @p text, usable in a constant expression.
constexpr uint64_t fnv1a64_text(std::string_view text) {
    uint64_t h = kFnv1aOffsetBasis;
    for (char c : text) {
        h ^= static_cast<unsigned char>(c);
        h *= kFnv1aPrime;
    }
    return h;
}

} // namespace helix
