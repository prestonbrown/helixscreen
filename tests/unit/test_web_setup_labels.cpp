// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_web_setup_labels.cpp
 * @brief Web Setup's label printer and barcode scanner settings: what Label Printer and
 *        Barcode Scanner settings store, each value checked against what those pages would
 *        offer once the POST's own type change is made, stored through the pages'
 *        functions, and an exact revert that leaves what the screen changed since.
 */

#include "ui_settings_barcode_scanner.h"
#include "ui_settings_label_printer.h"

#include "../lvgl_ui_test_fixture.h"
#include "config.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "label_printer.h"
#include "label_printer_settings.h"
#include "label_printer_utils.h"
#include "settings_manager.h"
#include "web_setup_labels.h"

#include <algorithm>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::web_setup;
using json = nlohmann::json;

namespace {

struct LabelsFixture : LVGLUITestFixture {
    LabelsEndpoint endpoint;
    LabelsEndpoint::Stored saved;

    static LabelsEndpoint::Stored now() {
        auto& s = LabelPrinterSettingsManager::instance();
        return {s.get_printer_type(),    s.get_printer_protocol(), s.get_ipp_resource_path(),
                s.get_printer_address(), s.get_printer_port(),     s.get_label_size_index(),
                s.get_label_preset(),    s.get_label_count(),      ui::stored_scanner_keymap()};
    }
    static void store(const LabelsEndpoint::Stored& v) {
        auto& s = LabelPrinterSettingsManager::instance();
        s.set_printer_type(v.type);
        s.set_printer_protocol(v.protocol);
        s.set_printer_address(v.address);
        s.set_ipp_resource_path(v.resource_path);
        s.set_printer_port(v.port);
        s.set_label_size_index(v.size);
        s.set_label_preset(v.preset);
        s.set_label_count(v.label_count);
        ui::store_scanner_keymap(v.keymap);
    }

    LabelsFixture() {
        LabelPrinterSettingsManager::instance().init_subjects();
        saved = now();
        store({"network", "raw", "", "192.168.1.50", 9100, 0, 0, 1, "qwerty"});
    }
    ~LabelsFixture() override {
        store(saved);
        LabelPrinterSettingsManager::instance().deinit_subjects();
    }

    json call(SetupRoute route, const std::string& body, int& status) {
        const SetupReply r = endpoint.handle(route, body);
        status = r.status;
        return json::parse(r.body, nullptr, false);
    }

    /// The first size of @p type that is too small for text, or -1.
    static int qr_only_size(const std::string& type, const std::string& protocol) {
        const auto sizes = label_sizes_for(type, protocol, "");
        for (size_t i = 0; i < sizes.size(); ++i) {
            if (label_size_forces_qr(sizes[i])) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }
};

bool same(const LabelsEndpoint::Stored& a, const LabelsEndpoint::Stored& b) {
    return a.type == b.type && a.protocol == b.protocol && a.resource_path == b.resource_path &&
           a.address == b.address && a.port == b.port && a.size == b.size && a.preset == b.preset &&
           a.label_count == b.label_count && a.keymap == b.keymap;
}

} // namespace

TEST_CASE("label printer address: an IP address or a hostname, nothing else",
          "[web_setup][web_labels]") {
    for (const char* ok : {"192.168.1.50", "printer.local", "brother-ql.local", "label-printer",
                           "fe80::1", "::ffff:192.168.1.2", "a"}) {
        CAPTURE(ok);
        CHECK(label_printer_address_ok(ok));
    }
    for (const std::string& refused :
         {std::string(), std::string("printer local"), std::string("a..b"), std::string(".a"),
          std::string("-a.local"), std::string("a-.local"), std::string("a/b"), std::string("a;b"),
          std::string("fe80::1%eth0"), std::string(64, 'a') + ".local", std::string(254, 'a'),
          // A bracketed IPv6 address is a URL's form, not an address.
          std::string("[fe80::1]"),
          // A ':' makes an IPv6 address, which these are not.
          std::string("1.2.3.4:80"), std::string(":"), std::string("::::"),
          std::string("fe80::1::2"), std::string("12345::1")}) {
        CAPTURE(refused);
        CHECK_FALSE(label_printer_address_ok(refused));
    }
}

TEST_CASE_METHOD(LabelsFixture, "web labels: GET carries the pages' words and choices",
                 "[web_setup][web_labels]") {
    int status = 0;
    const json j = call(SetupRoute::GetLabels, "", status);
    REQUIRE(status == 200);
    for (const char* word :
         {"type", "address", "port", "size", "preset", "label_count", "keymap"}) {
        CAPTURE(word);
        CHECK_FALSE(j["labels"].value(word, std::string()).empty());
    }
    CHECK_FALSE(j.value("title", std::string()).empty());
    CHECK(j["printer"]["types"].size() == settings::label_printer_types().size());
    CHECK(j["printer"]["sizes"].size() == label_sizes_for("network", "raw", "").size());
    CHECK(j["printer"]["address"] == "192.168.1.50");
    CHECK(j["scanner"]["keymaps"].size() == std::size(ui::kScannerKeymaps));
}

TEST_CASE_METHOD(LabelsFixture,
                 "web labels: a change stores through the pages' functions and reverts exactly",
                 "[web_setup][web_labels]") {
    // A new address clears the IPP resource path; the revert puts both back.
    LabelPrinterSettingsManager::instance().set_ipp_resource_path("ipp/print");
    const auto before = now();
    const json body = {
        {"address", "printer.local"}, {"port", 9101}, {"size", 1}, {"preset", 1}, {"keymap", 2}};
    int status = 0;
    call(SetupRoute::ApplyLabels, body.dump(), status);
    REQUIRE(status == 200);
    auto& s = LabelPrinterSettingsManager::instance();
    CHECK(s.get_printer_address() == "printer.local");
    CHECK(s.get_printer_port() == 9101);
    CHECK(s.get_label_size_index() == 1);
    CHECK(s.get_label_preset() == 1);
    CHECK(ui::scanner_keymap_index() == 2);

    const json j = call(SetupRoute::RevertLabels, "", status);
    CHECK(status == 200);
    CHECK(same(now(), before));
    CHECK(j["changed_on_device"].empty());
}

TEST_CASE_METHOD(LabelsFixture,
                 "web labels: a type change resets protocol and size as the Type row does, and "
                 "reverts",
                 "[web_setup][web_labels]") {
    auto& s = LabelPrinterSettingsManager::instance();
    s.set_printer_protocol("ipp");
    s.set_ipp_resource_path("ipp/print");
    s.set_label_size_index(2);
    const auto before = now();

    int status = 0;
    call(SetupRoute::ApplyLabels, json{{"type", "usb"}}.dump(), status);
    REQUIRE(status == 200);
    CHECK(s.get_printer_type() == "usb");
    CHECK(s.get_printer_protocol() == "raw");
    CHECK(s.get_label_size_index() == 0);

    call(SetupRoute::RevertLabels, "", status);
    CHECK(status == 200);
    CHECK(same(now(), before));
}

TEST_CASE_METHOD(LabelsFixture, "web labels: a size too small for text takes QR Only alone",
                 "[web_setup][web_labels]") {
    const int small = qr_only_size("network", "raw");
    if (small < 0) {
        SKIP("this printer has no size too small for text");
    }
    int status = 0;
    call(SetupRoute::ApplyLabels, json{{"size", small}, {"preset", 0}}.dump(), status);
    CHECK(status == 400);
    call(SetupRoute::ApplyLabels, json{{"size", small}}.dump(), status);
    REQUIRE(status == 200);
    CHECK(LabelPrinterSettingsManager::instance().get_label_preset() ==
          static_cast<int>(LabelPreset::MINIMAL));
}

TEST_CASE_METHOD(LabelsFixture, "web labels: labels per sheet follow the IPP sheet",
                 "[web_setup][web_labels]") {
    LabelPrinterSettingsManager::instance().set_printer_protocol("ipp");
    const int max = settings::label_printer_choices().label_count_max;
    REQUIRE(max > 1);
    int status = 0;
    call(SetupRoute::ApplyLabels, json{{"label_count", max + 1}}.dump(), status);
    CHECK(status == 400);
    call(SetupRoute::ApplyLabels, json{{"label_count", max}}.dump(), status);
    CHECK(status == 200);
    CHECK(LabelPrinterSettingsManager::instance().get_label_count() == max);
}

TEST_CASE_METHOD(LabelsFixture, "web labels: anything outside the pages' rules stores nothing",
                 "[web_setup][web_labels]") {
    const auto before = now();
    const int sizes = static_cast<int>(label_sizes_for("network", "raw", "").size());
    const std::vector<std::pair<const char*, json>> refused = {
        {"an unknown key", {{"host", "x"}}},
        {"a type this device does not offer", {{"type", "serial"}}},
        {"an address with a space", {{"address", "my printer"}}},
        {"an address with a scheme", {{"address", "http://x"}}},
        {"an address past a hostname's length", {{"address", std::string(254, 'a')}}},
        {"a port of 0", {{"port", 0}}},
        {"a port past 65535", {{"port", 65536}}},
        {"a port as text", {{"port", "9100"}}},
        {"a size the printer does not take", {{"size", sizes}}},
        {"a negative size", {{"size", -1}}},
        {"a preset past QR Only", {{"preset", 3}}},
        {"labels per sheet on a raw printer", {{"label_count", 1}}},
        {"a keyboard layout the page does not list", {{"keymap", 3}}},
        {"an address for a USB printer", {{"type", "usb"}, {"address", "printer.local"}}},
        {"a good port beside a bad address", {{"port", 9101}, {"address", "a..b"}}},
    };
    int status = 0;
    for (const auto& [what, body] : refused) {
        CAPTURE(what);
        call(SetupRoute::ApplyLabels, body.dump(), status);
        CHECK(status == 400);
    }
    CHECK(same(now(), before));
    CHECK_FALSE(endpoint.can_revert());
}

TEST_CASE_METHOD(LabelsFixture,
                 "web labels: revert leaves what the screen changed since, and says so",
                 "[web_setup][web_labels]") {
    int status = 0;
    call(SetupRoute::ApplyLabels, json{{"port", 9101}, {"keymap", 1}}.dump(), status);
    REQUIRE(status == 200);

    // The screen's Port field after the POST.
    REQUIRE(settings::apply_label_printer_port(9200));

    const json j = call(SetupRoute::RevertLabels, "", status);
    CHECK(status == 200);
    CHECK(LabelPrinterSettingsManager::instance().get_printer_port() == 9200);
    CHECK(ui::scanner_keymap_index() == 0);
    CHECK(j["changed_on_device"] == json::array({"port"}));
}

TEST_CASE_METHOD(LabelsFixture, "label printer page: a typed address it cannot use is refused",
                 "[web_setup][web_labels]") {
    CHECK_FALSE(settings::apply_label_printer_address("my printer"));
    CHECK(LabelPrinterSettingsManager::instance().get_printer_address() == "192.168.1.50");
    CHECK(settings::apply_label_printer_address(""));
    CHECK(LabelPrinterSettingsManager::instance().get_printer_address().empty());
}

TEST_CASE_METHOD(LabelsFixture,
                 "web labels: a stored address the check refuses is shown, never rewritten",
                 "[web_setup][web_labels]") {
    auto& lp = LabelPrinterSettingsManager::instance();
    lp.set_printer_address("my printer");
    settings::publish_label_printer_choices();
    lv_subject_t* invalid = lv_xml_get_subject(nullptr, "lp_address_invalid");
    REQUIRE(invalid != nullptr);
    CHECK(lv_subject_get_int(invalid) == 1);

    int status = 0;
    CHECK(call(SetupRoute::GetLabels, "", status)["printer"]["address_invalid"] == true);
    call(SetupRoute::ApplyLabels, json{{"port", 9101}}.dump(), status);
    CHECK(status == 200);
    CHECK(lp.get_printer_address() == "my printer");

    // Only a new save must pass the check.
    call(SetupRoute::ApplyLabels, json{{"address", "my printer 2"}}.dump(), status);
    CHECK(status == 400);
    call(SetupRoute::ApplyLabels, json{{"address", "brother-ql.local"}}.dump(), status);
    CHECK(status == 200);
    CHECK(lv_subject_get_int(invalid) == 0);
}

TEST_CASE_METHOD(LabelsFixture, "web labels: a revert puts back a layout the list does not hold",
                 "[web_setup][web_labels]") {
    ui::store_scanner_keymap("dvorak");
    int status = 0;
    call(SetupRoute::ApplyLabels, json{{"keymap", 1}}.dump(), status);
    REQUIRE(status == 200);
    call(SetupRoute::RevertLabels, "", status);
    CHECK(status == 200);
    CHECK(ui::stored_scanner_keymap() == "dvorak");
}

TEST_CASE_METHOD(LabelsFixture,
                 "web labels: a stored type this device lacks reads and saves as network",
                 "[web_setup][web_labels]") {
    const auto types = settings::label_printer_types();
    if (std::find(types.begin(), types.end(), "bluetooth") != types.end()) {
        SKIP("this device has Bluetooth");
    }
    auto& lp = LabelPrinterSettingsManager::instance();
    lp.set_printer_type("bluetooth");
    // The page publishes its choices on opening and on refresh.
    settings::publish_label_printer_choices();
    CHECK(lp.get_printer_type() == "network");

    lp.set_printer_type("bluetooth");
    int status = 0;
    call(SetupRoute::ApplyLabels, json{{"address", "printer.local"}}.dump(), status);
    CHECK(status == 200);
    CHECK(lp.get_printer_type() == "network");
    CHECK(lp.get_printer_address() == "printer.local");

    // The revert goes back to what the page showed, not to the type it cannot use.
    call(SetupRoute::RevertLabels, "", status);
    CHECK(status == 200);
    CHECK(lp.get_printer_type() == "network");
    CHECK(lp.get_printer_address() == "192.168.1.50");
}
