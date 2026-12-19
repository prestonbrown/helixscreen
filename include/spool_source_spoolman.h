// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The spool source for a printer with Spoolman: every call goes to the server through the
// printer's Moonraker api.

#include "spool_source.h"

namespace helix {

class IMoonrakerAPI;

class SpoolmanSpoolSource final : public ISpoolSource {
  public:
    /// @p api is the api to call; nullptr takes the app's current one on each call.
    explicit SpoolmanSpoolSource(IMoonrakerAPI* api = nullptr) : api_(api) {}

    [[nodiscard]] const SpoolSourceCaps& caps() const override;
    void list(ListDone ok, Fail fail) override;
    void currency(std::function<void(const std::string&)> ok) override;
    void edit(const SpoolInfo& original, const SpoolInfo& edited, Done ok, Fail fail) override;
    void archive(int spool_id, Done ok, Fail fail) override;
    void remove(int spool_id, Done ok, Fail fail) override;

  private:
    [[nodiscard]] IMoonrakerAPI* api() const;

    IMoonrakerAPI* api_;
};

} // namespace helix
