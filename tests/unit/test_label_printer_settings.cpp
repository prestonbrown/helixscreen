// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "config.h"
#include "ipp_printer.h"
// A spool added to Spoolman prints its label at once, and the save's closing
// toast reports how that print went: one toast whichever finishes first.
#include "ui_settings_label_printer.h"

#include "label_outcome_hold.h"
#include "label_printer_settings.h"
#include "label_printer_utils.h"
#include "mdns_discovery.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

// The IPP resource path from the mDNS TXT "rp" field through the label-printer
//        settings to the IppPrinter target (prestonbrown/helixscreen#1822).
//
// A CUPS share serves its queue at e.g. /printers/Canon_TS8350, not ipp/print, and
// advertises that path in "rp". A printer typed in by address has no "rp" and uses
// the ipp/print fallback.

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

TEST_CASE_METHOD(LVGLTestFixture, "label printer settings are read back from the config",
                 "[label][settings]") {
    Config* config = Config::get_instance();
    auto& settings = LabelPrinterSettingsManager::instance();
    settings.init_subjects();

    settings.set_printer_type("usb");
    settings.set_usb_vid(0x04f9);
    settings.set_usb_pid(0x2043);
    settings.set_usb_serial("SER-1");
    settings.set_printer_address("192.168.1.50");
    settings.set_ipp_resource_path("printers/queue");
    settings.set_printer_port(9200);
    settings.set_printer_protocol("ipp");
    settings.set_label_size_index(2);
    settings.set_label_preset(1);
    settings.set_label_count(4);
    settings.set_bt_name("Label BT");

    settings.deinit_subjects();
    settings.init_subjects();

    CHECK(lv_subject_get_int(settings.subject_printer_type()) == 1);
    CHECK(lv_subject_get_int(settings.subject_printer_configured()) == 1);
    CHECK(config->get<std::string>("/label_printer/type", "") == "usb");
    CHECK(settings.get_usb_vid() == 0x04f9);
    CHECK(settings.get_usb_pid() == 0x2043);
    CHECK(settings.get_usb_serial() == "SER-1");
    CHECK(config->get<std::string>("/label_printer/address", "") == "192.168.1.50");
    CHECK(settings.get_ipp_resource_path() == "printers/queue");
    CHECK(settings.get_printer_port() == 9200);
    CHECK(settings.get_printer_protocol() == "ipp");
    CHECK(settings.get_label_size_index() == 2);
    CHECK(settings.get_label_preset() == 1);
    CHECK(settings.get_label_count() == 4);
    CHECK(settings.get_bt_name() == "Label BT");

    // The configured subject follows the address of a network printer.
    settings.set_printer_type("network");
    CHECK(lv_subject_get_int(settings.subject_printer_configured()) == 1);
    settings.set_printer_address("");
    CHECK(lv_subject_get_int(settings.subject_printer_configured()) == 0);
    CHECK_FALSE(settings.is_configured());
    settings.set_printer_address("192.168.1.50");
    CHECK(lv_subject_get_int(settings.subject_printer_configured()) == 1);

    // Leave the shared Config the way the other label tests expect to find it.
    settings.set_printer_address("");
    settings.set_ipp_resource_path("");
    settings.set_printer_port(9100);
    settings.set_printer_protocol("raw");
    settings.set_usb_vid(0);
    settings.set_usb_pid(0);
    settings.set_usb_serial("");
    settings.set_label_size_index(0);
    settings.set_label_preset(0);
    settings.set_label_count(1);
    settings.set_bt_name("");
    settings.deinit_subjects();
}

TEST_CASE("Label printer settings: the bluetooth fields persist", "[label][settings]") {
    LVGLTestFixture fixture;
    auto& settings = LabelPrinterSettingsManager::instance();
    settings.init_subjects();

    settings.set_printer_type("bluetooth");
    CHECK(Config::get_instance()->get<std::string>("/label_printer/type", "") == "bluetooth");
    settings.set_bt_address("");
    CHECK_FALSE(settings.is_configured());
    settings.set_bt_address("AA:BB:CC:DD:EE:FF");
    CHECK(settings.is_configured());
    CHECK(settings.get_bt_address() == "AA:BB:CC:DD:EE:FF");
    for (const char* transport : {"spp", "ble"}) {
        settings.set_bt_transport(transport);
        CHECK(settings.get_bt_transport() == transport);
    }
    for (int channel : {0, 7}) {
        settings.set_bt_channel(channel);
        CHECK(settings.get_bt_channel() == channel);
    }
    settings.set_bt_channel(0); // reset for subsequent tests
}

using helix::LabelOutcomeHold;

namespace {
std::string describe(const LabelOutcomeHold::Outcome& o) {
    return o.printed ? "printed" : "failed: " + o.error;
}
} // namespace

TEST_CASE("a label that printed before the close is reported at the close", "[label_outcome]") {
    LabelOutcomeHold hold;
    hold.settle(true, "");
    std::vector<std::string> shown;
    hold.when_settled([&shown](const auto& o) { shown.push_back(describe(o)); });
    REQUIRE(shown == std::vector<std::string>{"printed"});
}
