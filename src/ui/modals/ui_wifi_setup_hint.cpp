// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui_wifi_setup_hint.h"

#include "ui_info_qr_modal.h"
#include "ui_modal.h"

#include "wifi_setup_qr.h"

#include <spdlog/fmt/fmt.h>

namespace helix::ui {

lv_obj_t* show_wifi_setup_hint(const std::string& ap_ssid, const std::string& portal_ip,
                               bool phone_joined, std::function<void()> on_settings) {
    const WifiSetupGuide guide = wifi_setup_guide(ap_ssid, portal_ip, phone_joined);
    InfoQrModal::Config config;
    config.icon = "wifi";
    config.title = lv_tr("Set Up WiFi");
    if (guide.step == WifiSetupStep::OpenPage) {
        config.message = lv_tr("Phone connected. Scan the code again to open the setup page.");
        config.url_text = fmt::format(lv_tr("or open {} in a browser"), guide.url);
    } else {
        config.message =
            fmt::format(lv_tr("Scan the code with your phone's camera to join \"{}\", or join it "
                              "from any phone or computer. The setup page opens by itself."),
                        ap_ssid);
        config.url_text = fmt::format(lv_tr("or open {} in a browser"), guide.url);
    }
    config.url = guide.qr;
    config.quiet_zone = true;
    config.stays_open = true;
    config.ok_text = lv_tr("Use Settings Instead");
    config.on_ok = std::move(on_settings);
    if (!InfoQrModal::show_owned(std::move(config))) {
        return nullptr;
    }
    return ModalStack::instance().top_dialog();
}

} // namespace helix::ui
