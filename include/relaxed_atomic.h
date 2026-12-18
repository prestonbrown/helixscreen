// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file relaxed_atomic.h
 * @brief A copyable value any thread may read while another assigns it.
 *
 * `std::atomic<T>` deletes its copy operations, so a plain-data struct that
 * holds one stops being copyable as a whole. `RelaxedAtomic<T>` keeps the
 * struct's value semantics: copying or assigning the struct loads and stores
 * this member atomically, and reading it converts to `T`.
 *
 * Relaxed ordering: a reader sees some whole value that was stored, never a
 * torn one, and nothing else is published along with it. Use it for an
 * independent setting such as a speed factor, not for a flag that guards other
 * data.
 */

#pragma once

#include <atomic>

namespace helix {

template <typename T> class RelaxedAtomic {
  public:
    constexpr RelaxedAtomic(T value = T{}) noexcept : value_(value) {}

    RelaxedAtomic(const RelaxedAtomic& other) noexcept : value_(other.load()) {}

    RelaxedAtomic& operator=(const RelaxedAtomic& other) noexcept {
        store(other.load());
        return *this;
    }

    RelaxedAtomic& operator=(T value) noexcept {
        store(value);
        return *this;
    }

    operator T() const noexcept {
        return load();
    }

    [[nodiscard]] T load() const noexcept {
        return value_.load(std::memory_order_relaxed);
    }

    void store(T value) noexcept {
        value_.store(value, std::memory_order_relaxed);
    }

  private:
    std::atomic<T> value_;
};

} // namespace helix
