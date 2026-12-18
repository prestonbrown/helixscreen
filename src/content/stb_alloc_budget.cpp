// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "stb_alloc_budget.h"

// The firmware links its own stb_image with the C allocator; the header gives it inline
// no-ops, and this file compiles to nothing there.
#if !defined(HELIX_PLATFORM_ESP32)

#include "core/file_io.h"
#include "stb_image.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace helix {

namespace {

// Each block carries its size in front, so a free or a realloc knows what it returns.
// 16 bytes keeps the caller's pointer at malloc's alignment.
constexpr size_t kHeader = 16;

thread_local size_t t_limit = 0; ///< 0: no ceiling
thread_local size_t t_used = 0;
thread_local size_t t_peak = 0;

unsigned char* base_of(void* p) {
    return static_cast<unsigned char*>(p) - kHeader;
}

size_t size_of(void* p) {
    size_t n = 0;
    std::memcpy(&n, base_of(p), sizeof(n));
    return n;
}

bool fits(size_t more) {
    return t_limit == 0 || (more <= t_limit && t_used <= t_limit - more);
}

void note(size_t added) {
    t_used += added;
    t_peak = std::max(t_peak, t_used);
}

} // namespace

size_t stb_decode_budget(int w, int h, size_t file_bytes, bool sixteen_bit) {
    // stb's largest moments, in bytes a pixel: a progressive JPEG holds its samples (1 a
    // component) and coefficients (2 a component) while it makes the 4-channel output, 13
    // for three components and 16 for CMYK; a 16-bit PNG holds its inflated rows and a
    // 16-bit output, 16, and about 20 interlaced. Plus the input and some slack.
    const size_t per_px = sixteen_bit ? 24 : 16;
    const size_t px = static_cast<size_t>(std::max(w, 1)) * static_cast<size_t>(std::max(h, 1));
    return px * per_px + file_bytes + 1024 * 1024;
}

size_t stb_file_decode_budget(int w, int h, const char* path) {
    const auto bytes = text_io::file_size(path).value_or(0);
    return stb_decode_budget(w, h, static_cast<size_t>(bytes), stbi_is_16_bit(path) != 0);
}

StbAllocBudget::StbAllocBudget(size_t limit)
    : prev_limit_(t_limit), prev_used_(t_used), prev_peak_(t_peak) {
    t_limit = limit;
    t_used = 0;
    t_peak = 0;
}

StbAllocBudget::~StbAllocBudget() {
    // An enclosing budget sees what this one held at its most, on top of its own.
    const size_t inner_peak = t_peak;
    t_limit = prev_limit_;
    t_used = prev_used_;
    t_peak = std::max(prev_peak_, prev_used_ + inner_peak);
}

size_t StbAllocBudget::peak() const {
    return t_peak;
}

void* stb_budget_malloc(size_t size) {
    if (!fits(size) || size > SIZE_MAX - kHeader) {
        return nullptr;
    }
    auto* base = static_cast<unsigned char*>(std::malloc(size + kHeader));
    if (!base) {
        return nullptr;
    }
    std::memcpy(base, &size, sizeof(size));
    note(size);
    return base + kHeader;
}

void* stb_budget_realloc(void* p, size_t size) {
    if (!p) {
        return stb_budget_malloc(size);
    }
    const size_t old = size_of(p);
    if ((size > old && !fits(size - old)) || size > SIZE_MAX - kHeader) {
        return nullptr;
    }
    auto* base = static_cast<unsigned char*>(std::realloc(base_of(p), size + kHeader));
    if (!base) {
        return nullptr;
    }
    std::memcpy(base, &size, sizeof(size));
    t_used -= std::min(old, t_used);
    note(size);
    return base + kHeader;
}

void stb_budget_free(void* p) {
    if (!p) {
        return;
    }
    // A block freed on another thread than the one that counted it only clamps here.
    t_used -= std::min(size_of(p), t_used);
    std::free(base_of(p));
}

} // namespace helix

#endif // !HELIX_PLATFORM_ESP32
