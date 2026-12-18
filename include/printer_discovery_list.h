// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "async_lifetime_guard.h"
#include "lvgl.h"
#include "mdns_discovery.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

/**
 * @file printer_discovery_list.h
 * @brief The discovered-printers dropdown shared by the setup wizard and the host modal
 *
 * The dropdown's first row is a prompt, so picking the only printer found is still a
 * change of selection; row i + 1 is printer i.
 */
namespace helix {

/// mDNS results first, then sweep results at an address mDNS did not name. One entry
/// per ip:port; mDNS wins a tie because it carries the printer's name.
std::vector<DiscoveredPrinter>
merge_discovered_printers(const std::vector<DiscoveredPrinter>& mdns,
                          const std::vector<DiscoveredPrinter>& sweep);

/// @p text fit for one dropdown row: control bytes become spaces (a newline would split the
/// row and shift every row after it), and it is cut to kDiscoveredTextMax bytes on a UTF-8
/// character boundary.
std::string discovered_printer_text(std::string text);
constexpr size_t kDiscoveredTextMax = 63;

/// The host's short name, then the model when it says something the name does not, then
/// the address, with the port only when it is not Moonraker's default:
/// "voron · Voron 2.4 (192.168.1.50)", "voron (192.168.1.50)", "192.168.1.52:80".
std::string discovered_printer_label(const DiscoveredPrinter& printer);

/// Newline-separated dropdown options: the prompt row, then one row per printer.
/// @param searching Discovery is still looking, which the prompt says when nothing is found
std::string discovered_printer_options(const std::vector<DiscoveredPrinter>& printers,
                                       bool searching);

/// The printer behind dropdown row @p selected, or nullptr for the prompt row.
const DiscoveredPrinter* discovered_printer_at(const std::vector<DiscoveredPrinter>& printers,
                                               uint32_t selected);

/**
 * @brief The printers a discovered-printers dropdown shows, kept in step with its rows
 *
 * Discovery reports a fresh list many times a second while it runs. Rebuilding the rows
 * resets the selection and, with the list open, moves rows under the user's finger, so:
 * - while the list is open, a new list waits and is shown when the list closes;
 * - a rebuild keeps the selected printer selected by address, wherever it now sits, and
 *   falls back to the prompt row when it is gone rather than to another printer.
 * The rows and shown() always change together, so a row index maps to the printer on it.
 * The dropdown's XML sends `cancel` (sent on every close) to closed(), which shows the held
 * results only after the pick that closed the list has been handled: LVGL decides whether
 * a keypad pick is a change by comparing the selection before and after the close, so a
 * rebuild inside the close would swallow it.
 */
class DiscoveredPrinterDropdown {
  public:
    /// New results for @p dropdown, which may be null (nothing on screen yet).
    /// @param searching Discovery is still looking, which the prompt says when nothing is found
    void update(lv_obj_t* dropdown, const std::vector<DiscoveredPrinter>& printers, bool searching);
    /// The list closed: show results that arrived while it was open, on the next main-loop
    /// turn while @p owner lives, on the dropdown @p find_dropdown gives then.
    void closed(const LifetimeToken& owner, std::function<lv_obj_t*()> find_dropdown);
    /// The printer on @p dropdown's selected row, or nullptr for the prompt row.
    const DiscoveredPrinter* selected(lv_obj_t* dropdown) const;
    /// The printers the rows show, row i + 1 being printer i.
    const std::vector<DiscoveredPrinter>& shown() const {
        return shown_;
    }
    /// Forget every printer, shown and waiting; the rows are left to the caller.
    void clear();

  private:
    void show_waiting(lv_obj_t* dropdown);
    void show(lv_obj_t* dropdown, const std::vector<DiscoveredPrinter>& printers, bool searching);

    std::vector<DiscoveredPrinter> shown_;
    std::vector<DiscoveredPrinter> waiting_;
    bool waiting_searching_ = false;
    bool has_waiting_ = false;
};

/// Where the setup wizard and the host modal get their printer discovery. Unset (tests,
/// --test, the firmware) means no discovery runs and the dropdown stays hidden.
void set_printer_discovery_source(std::function<std::unique_ptr<IMdnsDiscovery>()> source);

/// A new discovery from the source, or nullptr when none is set.
std::unique_ptr<IMdnsDiscovery> make_printer_discovery();

} // namespace helix
