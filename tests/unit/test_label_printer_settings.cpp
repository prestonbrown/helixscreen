// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "config.h"
#include "label_printer_settings.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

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
