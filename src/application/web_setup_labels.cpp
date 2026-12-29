// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "web_setup_labels.h"

#include "ui_settings_barcode_scanner.h"
#include "ui_settings_label_printer.h"

#include "config.h"
#include "json_utils.h"
#include "label_printer.h"
#include "label_printer_settings.h"
#include "label_printer_utils.h"
#include "settings_manager.h"
#include "web_setup_settings.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <iterator>

#include "hv/json.hpp"

namespace helix::web_setup {

namespace {

constexpr const char* kLabelPage = "label_printer_settings";
constexpr const char* kScannerPage = "barcode_scanner_settings";

SetupReply json_reply(int status, const nlohmann::json& body) {
    return {status, json_util::safe_dump(body)};
}

std::string translate(const std::string& english) {
    return english.empty() ? std::string() : std::string(lv_tr(english.c_str()));
}

/// A page's own words: an attribute of the node of @p tag named @p name.
std::string page_attr(const char* page, const char* tag, const std::string& name,
                      const char* attr) {
    for (const XmlNode& n : xml_nodes(read_ui_xml, page, tag)) {
        const auto it = n.attrs.find("name");
        const auto a = n.attrs.find(attr);
        if (it != n.attrs.end() && it->second == name && a != n.attrs.end()) {
            return a->second;
        }
    }
    return {};
}

std::string page_title(const char* page) {
    for (const XmlNode& n : xml_nodes(read_ui_xml, page, "view")) {
        const auto t = n.attrs.find("title");
        if (t != n.attrs.end()) {
            return translate(t->second);
        }
    }
    return {};
}

/// The keymap dropdown's options, as the page lists them.
std::vector<std::string> keymap_labels() {
    std::vector<std::string> out;
    const std::string options =
        page_attr(kScannerPage, "setting_dropdown_row", "row_keyboard_layout", "options");
    size_t start = 0;
    while (!options.empty() && start <= options.size()) {
        const size_t end = std::min(options.find('\n', start), options.size());
        out.push_back(translate(options.substr(start, end - start)));
        start = end + 1;
    }
    return out;
}

LabelsEndpoint::Stored stored_now() {
    auto& s = LabelPrinterSettingsManager::instance();
    return {s.get_printer_type(),    s.get_printer_protocol(), s.get_ipp_resource_path(),
            s.get_printer_address(), s.get_printer_port(),     s.get_label_size_index(),
            s.get_label_preset(),    s.get_label_count(),      ui::stored_scanner_keymap()};
}

/// The saved USB or Bluetooth printer, shown read only: it is picked on the screen.
std::string saved_device(const std::string& type) {
    auto& s = LabelPrinterSettingsManager::instance();
    if (type == "bluetooth") {
        return s.get_bt_name();
    }
    if (type == "usb" && (s.get_usb_vid() != 0 || s.get_usb_pid() != 0)) {
        return fmt::format("{:04x}:{:04x}", s.get_usb_vid(), s.get_usb_pid());
    }
    return {};
}

void show_on_screen() {
    settings::get_label_printer_settings_overlay().refresh();
    ui::get_barcode_scanner_settings_overlay().refresh();
}

} // namespace

SetupReply LabelsEndpoint::handle(SetupRoute route, const std::string& body) {
    switch (route) {
    case SetupRoute::GetLabels:
        return get();
    case SetupRoute::ApplyLabels:
        return apply(body);
    case SetupRoute::RevertLabels:
        return revert();
    default:
        return {404, {}};
    }
}

SetupReply LabelsEndpoint::get() const {
    const settings::LabelPrinterChoices c = settings::label_printer_choices();
    const Stored now = stored_now();

    nlohmann::json types = nlohmann::json::array();
    for (const auto& t : c.types) {
        types.push_back({{"key", t}, {"label", translate(settings::label_printer_type_name(t))}});
    }
    nlohmann::json presets = nlohmann::json::array();
    for (int p = 0; p <= static_cast<int>(LabelPreset::MINIMAL); ++p) {
        presets.push_back(translate(label_preset_name(static_cast<LabelPreset>(p))));
    }
    auto row = [](const char* name) {
        return translate(page_attr(kLabelPage, "setting_dropdown_row", name, "label"));
    };
    auto muted = [](const char* name) {
        return translate(xml_node_text(read_ui_xml, kLabelPage, name).value_or(""));
    };
    const std::string device = saved_device(now.type);

    return json_reply(
        200, {{"title", page_title(kLabelPage)},
              {"scanner_title", page_title(kScannerPage)},
              {"labels",
               {{"type", row("row_printer_type")},
                {"address", muted("label_address")},
                {"address_invalid", muted("address_invalid_note")},
                {"port", muted("label_port")},
                {"size", row("row_label_size")},
                {"preset", row("row_preset")},
                {"label_count", row("row_label_count")},
                {"printer", row("row_usb_printers")},
                {"keymap", translate(page_attr(kScannerPage, "setting_dropdown_row",
                                               "row_keyboard_layout", "label"))},
                {"detected", translate("Auto-detect")}}},
              {"printer",
               {{"types", std::move(types)},
                {"type", c.types[static_cast<size_t>(c.type)]},
                {"address", now.address},
                // A stored address the check refuses: shown as it is, never rewritten.
                {"address_invalid", !now.address.empty() && !label_printer_address_ok(now.address)},
                {"port", now.port},
                {"device", device},
                {"sizes", c.sizes},
                {"size", c.size},
                {"qr_only", c.qr_only},
                {"presets", std::move(presets)},
                {"preset", c.preset},
                {"label_count_max", c.label_count_max},
                {"label_count", c.label_count},
                {"max_address", kMaxLabelPrinterAddress}}},
              {"scanner",
               {{"keymaps", keymap_labels()},
                {"keymap", ui::scanner_keymap_index()},
                {"device", SettingsManager::instance().get_scanner_device_name()}}},
              {"can_revert", can_revert()}});
}

SetupReply LabelsEndpoint::apply(const std::string& body) {
    const nlohmann::json j = nlohmann::json::parse(body, nullptr, false);
    if (!j.is_object()) {
        return json_reply(400, {{"error", "body needs to be an object"}});
    }
    auto bad = [](const std::string& why) { return json_reply(400, {{"error", why}}); };
    static const char* const kKeys[] = {"type",   "address",     "port",  "size",
                                        "preset", "label_count", "keymap"};
    for (const auto& item : j.items()) {
        if (std::none_of(std::begin(kKeys), std::end(kKeys),
                         [&item](const char* k) { return item.key() == k; })) {
            return bad("not a setting these pages have: " + item.key().substr(0, 32));
        }
    }
    auto int_field = [&j](const char* key) -> std::optional<std::optional<long long>> {
        const nlohmann::json* v = json_util::find_member(j, key);
        if (!v) {
            return std::nullopt;
        }
        return v->is_number_integer() ? json_util::read_scalar<long long>(*v) : std::nullopt;
    };

    const Stored before = stored_now();
    auto& lp = LabelPrinterSettingsManager::instance();

    // The settings as they will be: a type change resets the protocol and the size, as the
    // page's Type row does.
    std::optional<std::string> type;
    if (const nlohmann::json* v = json_util::find_member(j, "type")) {
        type = json_util::read_scalar<std::string>(*v);
        const auto types = settings::label_printer_types();
        if (!type || std::find(types.begin(), types.end(), *type) == types.end()) {
            return bad("type needs one of the connection types this device offers");
        }
    }
    // A stored type this device lacks reads as network, as the page shows it.
    const auto shown = settings::label_printer_choices();
    const std::string next_type = type.value_or(shown.types[static_cast<size_t>(shown.type)]);
    const bool type_changes = type.has_value();
    const std::string next_protocol =
        type_changes && next_type != "network" ? "raw" : before.protocol;

    std::optional<std::string> address;
    if (const nlohmann::json* v = json_util::find_member(j, "address")) {
        address = json_util::read_scalar<std::string>(*v);
        if (!address || address->size() > kMaxLabelPrinterAddress ||
            (!address->empty() && !label_printer_address_ok(*address))) {
            return bad("address needs an IP address or a hostname");
        }
    }
    std::optional<int> port;
    if (const auto p = int_field("port")) {
        if (!*p || !label_printer_port_ok(**p)) {
            return bad("port needs an integer from 1 to 65535");
        }
        port = static_cast<int>(**p);
    }
    if ((address || port) && next_type != "network") {
        return bad("an address and port belong to a network printer");
    }

    const int start_size = type_changes ? 0 : before.size;
    const auto start = settings::label_printer_choices(
        next_type, next_protocol, lp.get_bt_name(), start_size, before.preset, before.label_count);
    std::optional<int> size;
    if (const auto s = int_field("size")) {
        if (start.sizes.empty()) {
            return bad("this printer detects its label size");
        }
        if (!*s || **s < 0 || **s >= static_cast<long long>(start.sizes.size())) {
            return bad("size needs a size this printer takes");
        }
        size = static_cast<int>(**s);
    }
    const auto next = settings::label_printer_choices(next_type, next_protocol, lp.get_bt_name(),
                                                      size.value_or(start_size), before.preset,
                                                      before.label_count);
    std::optional<int> preset;
    if (const auto p = int_field("preset")) {
        const long long qr = static_cast<long long>(LabelPreset::MINIMAL);
        if (!*p || **p < 0 || **p > qr || (next.qr_only && **p != qr)) {
            return bad(next.qr_only ? "this label size takes QR Only"
                                    : "preset needs one of the three presets");
        }
        preset = static_cast<int>(**p);
    }
    std::optional<int> label_count;
    if (const auto n = int_field("label_count")) {
        if (!*n || **n < 1 || **n > next.label_count_max) {
            return bad(next.label_count_max == 0
                           ? "labels per sheet belong to an IPP sheet printer"
                           : "label_count needs 1 to " + std::to_string(next.label_count_max));
        }
        label_count = static_cast<int>(**n);
    }
    std::optional<int> keymap;
    if (const auto k = int_field("keymap")) {
        if (!*k || **k < 0 || **k >= static_cast<long long>(std::size(ui::kScannerKeymaps))) {
            return bad("keymap needs one of the page's layouts");
        }
        keymap = static_cast<int>(**k);
    }

    if (!type && !address && !port && !size && !preset && !label_count && !keymap) {
        return json_reply(200, {{"changed", 0}});
    }

    // Every value was checked against the state it lands in, so each row takes it. A type
    // this device lacks becomes network first, as the page saves it on opening.
    settings::normalize_label_printer_type();
    // The revert goes back to the settings as the page shows them, never to a type this
    // device lacks.
    const Stored base = stored_now();
    bool stored = true;
    if (type) {
        stored &= settings::apply_label_printer_type(*type);
    }
    if (address) {
        stored &= settings::apply_label_printer_address(*address);
    }
    if (port) {
        stored &= settings::apply_label_printer_port(*port);
    }
    if (size) {
        stored &= settings::apply_label_size(*size);
    }
    if (preset) {
        stored &= settings::apply_label_preset(*preset);
    }
    if (label_count) {
        stored &= settings::apply_label_count(*label_count);
    }
    if (keymap) {
        stored &= ui::apply_scanner_keymap(*keymap);
    }
    if (!stored) {
        spdlog::warn("[WebSetup] a label printer value was refused after its check");
    }
    revert_ = Revert{Config::get_instance()->get_active_printer_id(), base, stored_now()};
    show_on_screen();
    spdlog::info("[WebSetup] Label printer settings changed from the browser");
    return json_reply(200, {{"changed", 1}});
}

SetupReply LabelsEndpoint::revert() {
    if (!revert_) {
        return json_reply(404, {{"reason", "nothing_to_revert"}});
    }
    if (Config::get_instance()->get_active_printer_id() != revert_->printer) {
        revert_.reset();
        return json_reply(409, {{"reason", "printer_changed"}});
    }
    const Revert r = std::move(*revert_);
    revert_.reset();
    const Stored now = stored_now();
    auto& lp = LabelPrinterSettingsManager::instance();
    nlohmann::json changed = nlohmann::json::array();

    // A field the POST changed goes back only while it still holds what the POST left.
    auto back = [&changed](const char* name, const auto& before, const auto& after,
                           const auto& current) {
        if (before == after) {
            return false;
        }
        if (current != after) {
            changed.push_back(name);
            return false;
        }
        return true;
    };
    if (back("type", r.before.type, r.after.type, now.type)) {
        lp.set_printer_type(r.before.type);
    }
    if (back("protocol", r.before.protocol, r.after.protocol, now.protocol)) {
        lp.set_printer_protocol(r.before.protocol);
    }
    // The path after the address: storing an address clears the path.
    const bool path_back =
        back("resource_path", r.before.resource_path, r.after.resource_path, now.resource_path);
    if (back("address", r.before.address, r.after.address, now.address)) {
        lp.set_printer_address(r.before.address);
    }
    if (path_back) {
        lp.set_ipp_resource_path(r.before.resource_path);
    }
    if (back("port", r.before.port, r.after.port, now.port)) {
        lp.set_printer_port(r.before.port);
    }
    if (back("size", r.before.size, r.after.size, now.size)) {
        lp.set_label_size_index(r.before.size);
    }
    if (back("preset", r.before.preset, r.after.preset, now.preset)) {
        lp.set_label_preset(r.before.preset);
    }
    if (back("label_count", r.before.label_count, r.after.label_count, now.label_count)) {
        lp.set_label_count(r.before.label_count);
    }
    if (back("keymap", r.before.keymap, r.after.keymap, now.keymap)) {
        ui::store_scanner_keymap(r.before.keymap);
    }
    show_on_screen();
    spdlog::info("[WebSetup] Label printer settings reverted from the browser");
    return json_reply(200, {{"reverted", true}, {"changed_on_device", std::move(changed)}});
}

} // namespace helix::web_setup
