// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "mdns_discovery.h"

#include <vector>

/**
 * @file mock_printer_discovery.h
 * @brief A fixed set of discovered printers for --test runs (HELIX_MOCK_DISCOVERED_PRINTERS)
 *
 * One of each row the discovery dropdown draws: an mDNS printer advertising a model, a
 * sweep find with Klipper's host name, and a bare address on a non-default port.
 */
namespace helix {

class MockPrinterDiscovery : public IMdnsDiscovery {
  public:
    void start_discovery(DiscoveryCallback on_update) override {
        discovering_ = true;
        if (on_update) {
            on_update(printers());
        }
    }
    void stop_discovery() override {
        discovering_ = false;
    }
    bool is_discovering() const override {
        return discovering_;
    }
    std::vector<DiscoveredPrinter> get_discovered_printers() const override {
        return printers();
    }

  private:
    static std::vector<DiscoveredPrinter> printers() {
        MdnsTxtFields voron;
        voron.model_name = "Voron 2.4";
        DiscoveredPrinter ender;
        ender.hostname = "ender3";
        ender.ip_address = "192.168.1.61";
        ender.port = 7125;
        DiscoveredPrinter bare;
        bare.ip_address = "192.168.1.77";
        bare.port = 7126;
        return {make_discovered_printer("Voron 2.4", "voron.local", "192.168.1.50", 7125, voron),
                ender, bare};
    }

    bool discovering_ = false;
};

} // namespace helix
