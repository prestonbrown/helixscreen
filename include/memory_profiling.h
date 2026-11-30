// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

/**
 * @file memory_profiling.h
 * @brief Development-time memory profiling utilities
 *
 * Provides periodic memory logging and on-demand snapshots via SIGUSR1.
 * This is a development feature to help track memory usage and leaks.
 *
 * Usage:
 *   - Call init() after LVGL is initialized
 *   - Send SIGUSR1 to get an on-demand snapshot: kill -USR1 $(pidof helix-screen)
 *   - Enable --memory-report CLI flag for periodic (30s) logging
 */

namespace helix {

/**
 * @brief Memory profiling subsystem
 *
 * Integrates with LVGL timers and Unix signals for reporting.
 */
class MemoryProfiler {
  public:
    /**
     * @brief Initialize memory profiling
     *
     * Sets up baseline RSS measurement, installs SIGUSR1 handler,
     * and creates an LVGL timer for periodic reporting.
     *
     * @param enable_periodic If true, log memory stats every 30 seconds
     */
    static void init(bool enable_periodic);
};

} // namespace helix
