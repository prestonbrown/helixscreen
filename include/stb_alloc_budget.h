// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file stb_alloc_budget.h
 * @brief A memory ceiling for one stb_image decode of a file from outside
 *
 * stb_image grows its inflate buffer until the stream ends and checks the picture's
 * declared size only afterwards, so a small PNG can ask for hundreds of megabytes. Every
 * stb_image allocation in the app goes through stb_budget_malloc/realloc/free, and while a
 * StbAllocBudget is alive on a thread, an allocation that would take that thread's stb
 * memory past the ceiling fails, and the decode fails cleanly with it.
 */

#pragma once

#include <cstddef>

namespace helix {

#if defined(HELIX_PLATFORM_ESP32)

// The firmware links its own stb_image with the C allocator and imports no pictures.
inline size_t stb_decode_budget(int, int, size_t, bool) {
    return 0;
}
inline size_t stb_file_decode_budget(int, int, const char*) {
    return 0;
}
class StbAllocBudget {
  public:
    explicit StbAllocBudget(size_t) {}
    size_t peak() const {
        return 0;
    }
};

#else

/// The ceiling for decoding a picture of @p w x @p h from @p file_bytes of input, 16 bits
/// a channel when @p sixteen_bit: the decoder's own buffers for a picture that size, with
/// room to spare, and no more.
size_t stb_decode_budget(int w, int h, size_t file_bytes, bool sixteen_bit);

/// stb_decode_budget() for the picture file at @p path, its size and bit depth read from it.
size_t stb_file_decode_budget(int w, int h, const char* path);

/// Caps stb_image allocations on this thread at @p limit bytes for its lifetime.
class StbAllocBudget {
  public:
    explicit StbAllocBudget(size_t limit);
    ~StbAllocBudget();
    StbAllocBudget(const StbAllocBudget&) = delete;
    StbAllocBudget& operator=(const StbAllocBudget&) = delete;

    /// The most stb memory this thread held at once since the budget began, a budget
    /// nested inside it included.
    size_t peak() const;

  private:
    size_t prev_limit_;
    size_t prev_used_;
    size_t prev_peak_;
};

void* stb_budget_malloc(size_t size);
void* stb_budget_realloc(void* p, size_t size);
void stb_budget_free(void* p);

#endif

} // namespace helix
