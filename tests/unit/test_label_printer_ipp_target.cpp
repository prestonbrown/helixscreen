// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_label_printer_ipp_target.cpp
 * @brief The IPP resource path from the mDNS TXT "rp" field through the label-printer
 *        settings to the IppPrinter target (prestonbrown/helixscreen#1822).
 *
 * A CUPS share serves its queue at e.g. /printers/Canon_TS8350, not ipp/print, and
 * advertises that path in "rp". A printer typed in by address has no "rp" and uses
 * the ipp/print fallback.
 */

#include "ui_settings_label_printer.h"

#include "../lvgl_test_fixture.h"
#include "config.h"
#include "ipp_printer.h"
#include "label_printer_settings.h"
#include "label_printer_utils.h"
#include "mdns_discovery.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

DiscoveredPrinter discovered(const std::string& ip, uint16_t port, const std::string& rp) {
    DiscoveredPrinter p;
    p.name = "Canon TS8300 series";
    p.hostname = "nas.local";
    p.ip_address = ip;
    p.port = port;
    p.resource_path = rp;
    return p;
}

/// Leaves the shared Config the way the other label tests expect to find it.
struct LabelSettingsScope {
    LabelSettingsScope() {
        Config::get_instance();
        LabelPrinterSettingsManager::instance().init_subjects();
    }
    ~LabelSettingsScope() {
        auto& s = LabelPrinterSettingsManager::instance();
        s.set_printer_address("");
        s.set_ipp_resource_path("");
        s.set_printer_port(9100);
        s.set_printer_protocol("raw");
        s.deinit_subjects();
    }
};

} // namespace

namespace helix::settings {

class LabelPrinterSettingsOverlayTestAccess {
  public:
    static void add_discovered(LabelPrinterSettingsOverlay& overlay,
                               const DiscoveredPrinter& printer, const std::string& protocol) {
        overlay.discovered_network_printers_.push_back({printer, protocol, 100});
    }
};

} // namespace helix::settings

TEST_CASE("mDNS TXT entries become the discovered printer's resource path", "[label][ipp_rp]") {
    MdnsTxtFields txt;
    apply_mdns_txt_entry(txt, "rp", "printers/Canon_TS8350");
    apply_mdns_txt_entry(txt, "ty", "Canon TS8300 series");
    apply_mdns_txt_entry(txt, "product", "(Canon TS8300)");
    apply_mdns_txt_entry(txt, "rp", ""); // an empty value does not overwrite a known one
    CHECK(txt.model_name == "Canon TS8300 series");
    CHECK(txt.product == "(Canon TS8300)");

    auto printer =
        make_discovered_printer("Canon TS8300 series", "nas.local", "192.168.2.3", 631, txt);
    CHECK(printer.name == "Canon TS8300 series");
    CHECK(printer.hostname == "nas.local");
    CHECK(printer.ip_address == "192.168.2.3");
    CHECK(printer.port == 631);
    CHECK(printer.resource_path == "printers/Canon_TS8350");
}

TEST_CASE_METHOD(LVGLTestFixture, "Selecting a discovered IPP printer stores it and targets its rp",
                 "[label][ipp_rp]") {
    LabelSettingsScope scope;
    settings::LabelPrinterSettingsOverlay overlay;
    settings::LabelPrinterSettingsOverlayTestAccess::add_discovered(
        overlay, discovered("192.168.2.3", 631, "printers/Canon_TS8350"), "ipp");

    overlay.handle_printer_selected(0);

    auto& settings = LabelPrinterSettingsManager::instance();
    REQUIRE(settings.get_printer_address() == "192.168.2.3");
    CHECK(settings.get_printer_port() == 631);
    CHECK(settings.get_printer_protocol() == "ipp");
    CHECK(settings.get_ipp_resource_path() == "printers/Canon_TS8350");

    IppPrinter printer;
    apply_ipp_target(printer);
    CHECK(printer.resource_path() == "printers/Canon_TS8350");
}

TEST_CASE_METHOD(LVGLTestFixture, "the IPP target takes the printer's rp, or ipp/print without one",
                 "[label][ipp_rp]") {
    struct Row {
        const char* name;
        const char* ip;
        uint16_t port;
        const char* rp;
        const char* typed_after; ///< address typed in after the save, or nullptr
        const char* target;
    };
    const Row row = GENERATE(values<Row>({
        {"no rp, zero SRV port", "192.168.2.15", 0, "", nullptr, "ipp/print"},
        {"typed address after a CUPS share", "192.168.2.3", 631, "printers/Canon_TS8350",
         "192.168.2.15", "ipp/print"},
        {"same address typed again", "192.168.2.3", 631, "printers/Canon_TS8350", "192.168.2.3",
         "printers/Canon_TS8350"},
        {"leading slash", "192.168.2.3", 631, "/printers/Canon_TS8350", nullptr,
         "printers/Canon_TS8350"},
    }));
    INFO(row.name);
    LabelSettingsScope scope;
    auto& settings = LabelPrinterSettingsManager::instance();
    save_discovered_network_printer(discovered(row.ip, row.port, row.rp), "ipp");
    CHECK(settings.get_printer_port() == 631);
    if (row.typed_after)
        settings.set_printer_address(row.typed_after);

    IppPrinter printer;
    apply_ipp_target(printer);
    CHECK(printer.resource_path() == row.target);
}
