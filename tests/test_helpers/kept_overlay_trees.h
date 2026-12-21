// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "overlay_retention.h"

namespace helix::test {

/// For its lifetime, a closed overlay keeps its tree the way it does on a
/// device with memory to spare, so its next show() reuses the tree.
class KeptOverlayTrees {
  public:
    KeptOverlayTrees() {
        auto& retention = helix::ui::OverlayRetention::instance();
        retention.set_budget_source(&roomy_budget);
        retention.enable();
    }
    ~KeptOverlayTrees() {
        auto& retention = helix::ui::OverlayRetention::instance();
        retention.disable();
        retention.set_budget_source(nullptr);
    }
    KeptOverlayTrees(const KeptOverlayTrees&) = delete;
    KeptOverlayTrees& operator=(const KeptOverlayTrees&) = delete;

  private:
    static helix::ui::OverlayRetentionBudget roomy_budget() {
        return helix::ui::OverlayRetentionBudget{64u * 1024 * 1024, 32};
    }
};

} // namespace helix::test
