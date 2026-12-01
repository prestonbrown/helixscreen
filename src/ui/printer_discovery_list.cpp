// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "printer_discovery_list.h"

#include "lvgl/src/others/translation/lv_translation.h"

#include <algorithm>
#include <cstdio>
#include <optional>
#include <utility>

namespace helix {

namespace {

std::function<std::unique_ptr<IMdnsDiscovery>()>& discovery_source() {
    static std::function<std::unique_ptr<IMdnsDiscovery>()> source;
    return source;
}

} // namespace

void set_printer_discovery_source(std::function<std::unique_ptr<IMdnsDiscovery>()> source) {
    discovery_source() = std::move(source);
}

std::unique_ptr<IMdnsDiscovery> make_printer_discovery() {
    return discovery_source() ? discovery_source()() : nullptr;
}

std::vector<DiscoveredPrinter>
merge_discovered_printers(const std::vector<DiscoveredPrinter>& mdns,
                          const std::vector<DiscoveredPrinter>& sweep) {
    std::vector<DiscoveredPrinter> merged;
    merged.reserve(mdns.size() + sweep.size());
    auto add = [&merged](const DiscoveredPrinter& p) {
        if (std::find(merged.begin(), merged.end(), p) == merged.end()) {
            merged.push_back(p);
        }
    };
    for (const auto& p : mdns) {
        add(p);
    }
    for (const auto& p : sweep) {
        add(p);
    }
    return merged;
}

std::string discovered_printer_label(const DiscoveredPrinter& printer) {
    std::string label;
    const bool named = !printer.name.empty() && printer.name != printer.ip_address;
    if (named) {
        label = printer.name + " (";
    }
    label += printer.ip_address;
    char port[8];
    std::snprintf(port, sizeof(port), ":%u", static_cast<unsigned>(printer.port));
    label += port;
    if (named) {
        label += ")";
    }
    return label;
}

std::string discovered_printer_options(const std::vector<DiscoveredPrinter>& printers,
                                       bool searching) {
    std::string options;
    if (printers.empty()) {
        options = searching ? lv_tr("Scanning...") : lv_tr("No printers found");
    } else {
        options = lv_tr("Choose a discovered printer");
    }
    for (const auto& p : printers) {
        options += "\n";
        options += discovered_printer_label(p);
    }
    return options;
}

void DiscoveredPrinterDropdown::update(lv_obj_t* dropdown,
                                       const std::vector<DiscoveredPrinter>& printers,
                                       bool searching) {
    if (dropdown && lv_dropdown_is_open(dropdown)) {
        waiting_ = printers;
        waiting_searching_ = searching;
        has_waiting_ = true;
        return;
    }
    show(dropdown, printers, searching);
}

void DiscoveredPrinterDropdown::closed(lv_obj_t* dropdown) {
    if (!has_waiting_) {
        return;
    }
    std::vector<DiscoveredPrinter> printers = std::move(waiting_);
    waiting_.clear();
    has_waiting_ = false;
    show(dropdown, printers, waiting_searching_);
}

const DiscoveredPrinter* DiscoveredPrinterDropdown::selected(lv_obj_t* dropdown) const {
    return dropdown ? discovered_printer_at(shown_, lv_dropdown_get_selected(dropdown)) : nullptr;
}

void DiscoveredPrinterDropdown::clear() {
    shown_.clear();
    waiting_.clear();
    has_waiting_ = false;
}

void DiscoveredPrinterDropdown::show(lv_obj_t* dropdown,
                                     const std::vector<DiscoveredPrinter>& printers,
                                     bool searching) {
    const DiscoveredPrinter* was = selected(dropdown);
    const std::optional<DiscoveredPrinter> keep =
        was ? std::optional<DiscoveredPrinter>(*was) : std::nullopt;
    shown_ = printers;
    if (!dropdown) {
        return;
    }
    lv_dropdown_set_options(dropdown, discovered_printer_options(shown_, searching).c_str());
    if (keep) {
        const auto it = std::find(shown_.begin(), shown_.end(), *keep);
        if (it != shown_.end()) {
            lv_dropdown_set_selected(dropdown, static_cast<uint32_t>(it - shown_.begin()) + 1);
        }
    }
}

const DiscoveredPrinter* discovered_printer_at(const std::vector<DiscoveredPrinter>& printers,
                                               uint32_t selected) {
    if (selected == 0 || selected > printers.size()) {
        return nullptr;
    }
    return &printers[selected - 1];
}

} // namespace helix
