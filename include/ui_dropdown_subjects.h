// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "core/subject.h"

#include <cstddef>
#include <memory>
#include <string>

/// Publishing to the subjects a declarative dropdown binds (`bind_options`,
/// `bind_selected`).
namespace helix::ui {

/// Sets a dropdown's options only when they changed: a reset list loses the selection.
inline void publish_options(Subject& subject, const std::string& options) {
    if (options != lv_subject_get_string(&subject)) {
        lv_subject_set_string(&subject, options.c_str());
    }
}

/// The buffer behind an options subject whose list has no fixed length (a printer's macro
/// names). A string subject writes into a buffer of fixed size, so this one is replaced by
/// one that fits when the list outgrows it, or falls well short of it. The subject holds
/// the only pointer into the buffer, and its observers read it afresh on every notify.
class SizedOptions {
  public:
    /// The size of the buffer initial() returns. A constant, since a call that passes both
    /// evaluates its arguments in either order.
    static constexpr size_t kInitialCapacity = 16;

    /// The buffer to hand the subject's init, with kInitialCapacity: room for the empty list.
    char* initial() {
        capacity_ = kInitialCapacity;
        buf_ = std::make_unique<char[]>(capacity_);
        return buf_.get();
    }

    /// Like publish_options(), for any length of list.
    void publish(Subject& subject, const std::string& options) {
        if (options == lv_subject_get_string(&subject)) {
            return;
        }
        const size_t need = options.size() + 1;
        if (need > capacity_ || (capacity_ > kShrinkFloor && need < capacity_ / 2)) {
            const size_t size = (need + kRound - 1) / kRound * kRound;
            auto grown = std::make_unique<char[]>(size);
            // Clears the new buffer and points the subject at it without a notify.
            lv_subject_set_string_buffer_static(&subject, grown.get(), nullptr, size);
            buf_ = std::move(grown);
            capacity_ = size;
        }
        lv_subject_set_string(&subject, options.c_str());
        if (options.empty()) {
            // The cleared new buffer already equals "", which would skip the notify.
            lv_subject_notify(&subject);
        }
    }

  private:
    static constexpr size_t kShrinkFloor = 256;
    static constexpr size_t kRound = 64;
    std::unique_ptr<char[]> buf_;
    size_t capacity_ = 0;
};

/// Always delivered: a refilled list, or a pick that changed nothing, leaves the dropdown
/// somewhere the stored value does not say.
inline void publish_selected(Subject& subject, int index) {
    if (index != lv_subject_get_int(&subject)) {
        lv_subject_set_int(&subject, index);
    } else {
        lv_subject_notify(&subject);
    }
}

} // namespace helix::ui
