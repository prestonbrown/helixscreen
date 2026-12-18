// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "panel_widget_registry.h"

#include "../catch_amalgamated.hpp"

namespace helix {

/// Temporarily make a registry definition single-instance, for a test of the
/// paths only a single-instance widget takes (the catalog's Placed row, a
/// rejected base_id:N) that must not depend on which built-in widget is one.
/// The definition is restored in the destructor.
class ScopedSingleInstanceDef {
  public:
    explicit ScopedSingleInstanceDef(const char* id) {
        def_ = const_cast<PanelWidgetDef*>(find_widget_def(id));
        REQUIRE(def_ != nullptr);
        saved_ = def_->multi_instance;
        def_->multi_instance = false;
    }
    ~ScopedSingleInstanceDef() {
        def_->multi_instance = saved_;
    }
    ScopedSingleInstanceDef(const ScopedSingleInstanceDef&) = delete;
    ScopedSingleInstanceDef& operator=(const ScopedSingleInstanceDef&) = delete;

  private:
    PanelWidgetDef* def_ = nullptr;
    bool saved_ = true;
};

} // namespace helix
