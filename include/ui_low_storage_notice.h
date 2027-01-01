// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "async_lifetime_guard.h"
#include "core/observer_factory.h"
#include "core/timer_guard.h"
#include "moonraker_performance_source.h"
#include "storage_report.h"

#include <cstdint>
#include <optional>

namespace helix {

class IMoonrakerClient;
class PrinterState;

/// Warns, once per level, when the printer's gcodes volume runs short of free space
/// (storage::judge_free_space). One per printer session; main thread only.
///
/// It reads the volume when asked (after discovery), when a gcodes file is written and
/// when a print ends, at most once per kMinReadGapMs. It never polls.
class LowStorageNotice {
  public:
    static constexpr uint32_t kMinReadGapMs = 30000;

    LowStorageNotice(IMoonrakerClient& client, PrinterState& state);
    ~LowStorageNotice();
    LowStorageNotice(const LowStorageNotice&) = delete;
    LowStorageNotice& operator=(const LowStorageNotice&) = delete;

    /// Read the volume now, or when the gap since the last read has passed.
    void request_read();

  private:
    void read_now();
    void on_reading(const std::optional<perf::MoonrakerPerformanceSource::DiskUsageMb>& usage);

    IMoonrakerClient& client_;
    PrinterState& state_;
    storage::SpaceLevel announced_ = storage::SpaceLevel::Ok;
    bool print_was_active_ = false;
    std::optional<uint32_t> last_read_tick_;
    ui::LvglTimerGuard pending_read_;
    ObserverGuard print_observer_;
    AsyncLifetimeGuard lifetime_;
};

} // namespace helix
