// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

/**
 * @file crash_handler_hooks.h
 * @brief The crash-handler entry points the update queue calls
 *
 * Declared in core so the update queue can call them without including the
 * system layer; src/diagnostics/crash_handler.cpp defines them.
 *
 * The update queue registers its callback-tag storage with the crash handler
 * and names caught exceptions with it. Those calls live here so a header that
 * every UI file includes does not pull in the full crash-handler API
 * (system/crash_handler.h), which only code that installs or reads crash
 * reports needs.
 */

#include <cstdint>
#include <cstdlib>
#include <cxxabi.h>
#include <string>
#include <typeinfo>

namespace crash_handler {

/**
 * @brief Register a pointer to the current callback tag
 *
 * The UpdateQueue stores the tag of the currently executing callback in a
 * volatile pointer. Registering it here lets the crash signal handler read
 * and write it to crash.txt without depending on core/update_queue.h.
 *
 * @param tag_ptr Pointer to the volatile const char* that holds the current tag
 */
// NAMESPACE_OK: crash_handler is a global namespace by design; these are its declarations.
void register_callback_tag_ptr(volatile const char* const* tag_ptr);

/**
 * @brief Register a ring of recently-completed callback tags
 *
 * Lets the signal handler emit `queue_prev:` / `queue_prev2:` / ... lines
 * naming the most recently completed callbacks when the crash happens
 * AFTER a queued callback finished. Useful for pinning heap corruption
 * that detonates on the next main-thread malloc, or cascades a few
 * callbacks later.
 *
 * The ring is walked newest→oldest starting at `(*next - 1) % capacity`.
 * Producer writes slot `*next % capacity`, then stores `*next + 1` back.
 * All four parameters are read by the signal handler, so their storage
 * must outlive any possible crash (typically static).
 *
 * `count_ring[i]` records how many consecutive identical-tag callbacks
 * share slot `i`. The producer coalesces repeats by bumping the count
 * instead of advancing — high-frequency callbacks (per-WebSocket-tick
 * temperature updates, etc.) collapse into a single slot tagged
 * `tag (xN)`, preserving runway for distinct prior callbacks. Pass
 * `nullptr` for `count_ring` to record no counts.
 *
 * @param ring       Pointer to the tag-pointer array (string literals)
 * @param count_ring Parallel array of repeat counts (or nullptr to disable)
 * @param capacity   Number of slots in the ring (power-of-two recommended)
 * @param next       Pointer to the write-index counter (monotonically increasing)
 */
// NAMESPACE_OK: crash_handler is a global namespace by design; these are its declarations.
void register_previous_tag_ring(volatile const char* const* ring,
                                volatile const uint32_t* count_ring, unsigned int capacity,
                                volatile const unsigned int* next);

/**
 * @brief Demangled type name of the exception currently being handled
 *
 * Reports the type that was THROWN, not the static type of the catch
 * parameter, via the Itanium ABI's __cxa_current_exception_type() — which
 * works under -fno-rtti, so firmware builds can name an exception without
 * typeid. Allocates through __cxa_demangle: call from catch blocks on
 * normal threads, never from a signal handler.
 *
 * @return Human-readable type name (e.g. "std::system_error"); the mangled
 *         name when demangling fails; "<unknown>" when no exception is in
 *         flight.
 */
// NAMESPACE_OK: crash_handler is a global namespace by design; helper belongs with its siblings.
inline std::string current_exception_type_name() {
    const std::type_info* ti = abi::__cxa_current_exception_type();
    if (ti == nullptr) {
        return "<unknown>";
    }
    int status = 0;
    char* demangled = abi::__cxa_demangle(ti->name(), nullptr, nullptr, &status);
    if (demangled == nullptr) {
        return ti->name();
    }
    std::string out(demangled);
    std::free(demangled);
    return out;
}

} // namespace crash_handler
