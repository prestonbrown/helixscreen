// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "gcode_gl_fallback.h"

#include <algorithm>
#include <cstddef>
#include <vector>

namespace helix {
namespace gcode {

/// One glDrawArrays call: vertices [first, first + count).
struct DrawChunk {
    size_t first = 0;
    size_t count = 0;

    bool operator==(const DrawChunk& o) const {
        return first == o.first && count == o.count;
    }
};

/// Calls @p fn(first, count) for each piece of [first, first + count) when it is split into
/// calls of at most @p cap vertices. The cap is rounded down to a multiple of 3 so no
/// triangle is split; a cap below 3 leaves the range whole. An empty range makes no calls.
template <typename Fn> void for_each_draw_chunk(size_t first, size_t count, size_t cap, Fn&& fn) {
    if (count == 0) {
        return;
    }
    const size_t step = cap / 3 * 3;
    if (step == 0 || count <= step) {
        fn(first, count);
        return;
    }
    for (size_t done = 0; done < count; done += step) {
        fn(first + done, std::min(step, count - done));
    }
}

/// The calls for_each_draw_chunk() makes, as a list.
inline std::vector<DrawChunk> plan_draw_chunks(size_t first, size_t count, size_t cap) {
    std::vector<DrawChunk> chunks;
    for_each_draw_chunk(first, count, cap,
                        [&](size_t f, size_t n) { chunks.push_back(DrawChunk{f, n}); });
    return chunks;
}

/// Issues triangle draws as for_each_draw_chunk() splits them at kMaxDrawVertices, and
/// flushes only between ranges: before a range (a layer, an object run) that would take
/// the batch past kFlushEveryVertices. A flush inside one range, between two of its
/// chunks, loses most of the frame on Mesa panfrost (seen on 22.3.6 and 25.0.7), so a
/// range is never interrupted; a batch then holds at most kFlushEveryVertices vertices,
/// or a single range when that range alone is larger.
/// Disabled, every range is one call and nothing flushes.
///
/// Holds no GL state: the caller passes the draw and flush calls, so the rule is
/// unit-testable without a context.
class BoundedDrawBatch {
  public:
    BoundedDrawBatch() = default;
    BoundedDrawBatch(size_t max_draw, size_t flush_every)
        : max_draw_(max_draw), flush_every_(flush_every) {}

    void set_enabled(bool enabled) {
        enabled_ = enabled;
        submitted_ = 0;
    }
    bool enabled() const {
        return enabled_;
    }

    /// Marks the start of a new batch, after a glFinish or glFlush the caller made.
    void reset() {
        submitted_ = 0;
    }

    /// Flushes issued since construction, for timing logs.
    size_t flushes() const {
        return flushes_;
    }

    template <typename Draw, typename Flush>
    void draw(size_t first, size_t count, Draw&& draw_fn, Flush&& flush_fn) {
        if (!enabled_) {
            if (count != 0) {
                draw_fn(first, count);
            }
            return;
        }
        if (count == 0) {
            return;
        }
        if (flush_every_ != 0 && submitted_ != 0 && submitted_ + count > flush_every_) {
            flush_fn();
            ++flushes_;
            submitted_ = 0;
        }
        for_each_draw_chunk(first, count, max_draw_, draw_fn);
        submitted_ += count;
    }

  private:
    size_t max_draw_ = kMaxDrawVertices;
    size_t flush_every_ = kFlushEveryVertices;
    bool enabled_ = true;
    size_t submitted_ = 0;
    size_t flushes_ = 0;
};

} // namespace gcode
} // namespace helix
