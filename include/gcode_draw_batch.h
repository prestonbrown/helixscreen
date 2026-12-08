// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "gcode_gl_fallback.h"

#include <algorithm>
#include <cstddef>

namespace helix {
namespace gcode {

/// Issues triangle draws within a DrawBounds: no call draws more than
/// max_draw_vertices, and the batch is flushed before it would hold more than
/// max_batch_vertices. With no bounds every range is one call and nothing flushes.
///
/// Holds no GL state: the caller passes the draw and flush calls, so the splitting
/// rule is unit-testable without a context.
class BoundedDrawBatch {
  public:
    void set_bounds(const DrawBounds& bounds) {
        bounds_ = bounds;
        batch_vertices_ = 0;
    }

    const DrawBounds& bounds() const {
        return bounds_;
    }

    /// Marks the start of a new batch, after a glFinish or glFlush the caller made.
    void reset() {
        batch_vertices_ = 0;
    }

    /// Draws vertices [first, first + count) as `draw(first, count)` calls, with a
    /// `flush()` wherever the batch would otherwise exceed its bound. Every call but the
    /// last in a range draws a multiple of 3 vertices, so no triangle is split.
    template <typename Draw, typename Flush>
    void draw(size_t first, size_t count, Draw&& draw_fn, Flush&& flush_fn) {
        if (count == 0) {
            return;
        }
        if (!bounds_.bounded()) {
            draw_fn(first, count);
            return;
        }
        while (count > 0) {
            const size_t n = std::min(count, bounds_.max_draw_vertices);
            if (bounds_.max_batch_vertices != 0 && batch_vertices_ != 0 &&
                batch_vertices_ + n > bounds_.max_batch_vertices) {
                flush_fn();
                batch_vertices_ = 0;
            }
            draw_fn(first, n);
            batch_vertices_ += n;
            first += n;
            count -= n;
        }
    }

  private:
    DrawBounds bounds_;
    size_t batch_vertices_ = 0;
};

} // namespace gcode
} // namespace helix
