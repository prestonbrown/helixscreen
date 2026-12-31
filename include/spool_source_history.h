// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The spool source for a printer with neither Spoolman nor a registry: the filaments its lanes
// have held (lane_spool_history). It only lists: nothing there can be edited or removed.

#include "lane_spool_history.h"
#include "spool_source.h"

namespace helix {

class IMoonrakerAPI;

class LaneHistorySpoolSource final : public ISpoolSource {
  public:
    /// @p api is the api to read through; nullptr lists nothing.
    explicit LaneHistorySpoolSource(IMoonrakerAPI* api) : api_(api) {}

    [[nodiscard]] const SpoolSourceCaps& caps() const override;
    /// Most recent first. A listed spool is not a tracked one: its id is negative,
    /// -1 for the first, and only tells the rows apart.
    void list(ListDone ok, Fail fail) override;
    void edit(const SpoolInfo&, const SpoolInfo&, Done, Fail fail) override;
    void archive(int, Done, Fail fail) override;
    void remove(int, Done, Fail fail) override;

  private:
    IMoonrakerAPI* api_;
};

} // namespace helix
