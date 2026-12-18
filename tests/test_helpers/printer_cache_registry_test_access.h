// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "printer_cache_registry.h"

#include <algorithm>
#include <utility>
#include <vector>

namespace helix {

class PrinterCacheRegistryTestAccess {
  public:
    using Entries = std::vector<PrinterCacheRegistry::InvalidateEntry>;

    static Entries take_all(PrinterCacheRegistry& reg) {
        return std::exchange(reg.invalidators_, {});
    }

    /// Appends each entry whose name and owner the registry does not already hold.
    static void restore_missing(PrinterCacheRegistry& reg, Entries entries) {
        for (auto& e : entries) {
            const bool present = std::any_of(
                reg.invalidators_.begin(), reg.invalidators_.end(),
                [&e](const auto& have) { return have.name == e.name && have.owner == e.owner; });
            if (!present) {
                reg.invalidators_.push_back(std::move(e));
            }
        }
    }
};

/// Empties the process-wide registry for a scope and puts back what it held.
///
/// A process singleton (the global PrinterState, AmsState, ...) registers its
/// invalidator once, from an init that later calls skip. A bare clear() therefore
/// unhooks it for every later test in the process, and a printer switch in one of
/// them stops dropping that singleton's cache. Entries the scope registered stay;
/// a scope whose registrations capture its own locals clear()s before it ends.
///
/// Every owner registered when the scope opens must outlive it: an owner that
/// unregisters inside the scope finds nothing to remove, and its entry comes back
/// at the end pointing at freed memory.
class ScopedPrinterCacheRegistry {
  public:
    ScopedPrinterCacheRegistry()
        : saved_(PrinterCacheRegistryTestAccess::take_all(PrinterCacheRegistry::instance())) {}
    ~ScopedPrinterCacheRegistry() {
        PrinterCacheRegistryTestAccess::restore_missing(PrinterCacheRegistry::instance(),
                                                        std::move(saved_));
    }
    ScopedPrinterCacheRegistry(const ScopedPrinterCacheRegistry&) = delete;
    ScopedPrinterCacheRegistry& operator=(const ScopedPrinterCacheRegistry&) = delete;

  private:
    PrinterCacheRegistryTestAccess::Entries saved_;
};

} // namespace helix
