// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "remote_screen_service.h"

#include "ui_nav.h"
#include "ui_panel_home.h"
#include "ui_temperature_utils.h"

#include "app_globals.h"
#include "config.h"
#include "core/data_root_resolver.h"
#include "core/observer_factory.h"
#include "core/timer_guard.h"
#include "core/update_queue.h"
#include "helix_version.h"
#include "host_identity.h"
#include "panel_widget_manager.h"
#include "printer_state.h"
#include "remote_pointer.h"
#include "remote_screen_http_server.h"
#include "remote_screen_manager.h"
#include "remote_screen_server_sink.h"
#include "remote_screen_settings_manager.h"
#include "remote_screen_webcam.h"
#include "screen_secrets.h"
#include "web_setup_devices.h"
#include "web_setup_files.h"
#include "web_setup_history.h"
#include "web_setup_icons.h"
#include "web_setup_labels.h"
#include "web_setup_layout.h"
#include "web_setup_leds.h"
#include "web_setup_materials.h"
#include "web_setup_pin.h"
#include "web_setup_plugins.h"
#include "web_setup_settings.h"
#include "web_setup_sounds.h"
#include "web_setup_themes.h"
#include "web_setup_zoffset.h"

#include <spdlog/spdlog.h>

#include <cstdlib>
#include <cstring>
#include <fstream>
#include <future>

namespace helix {

namespace {
/// How often to release a gone viewer's buffers and a press nobody finished.
constexpr uint32_t kHousekeepingMs = 500;
/// How long a touch waits for the UI thread to take it, then for LVGL to sample it.
constexpr auto kTouchQueueWait = std::chrono::seconds(1);
constexpr auto kTouchSampleWait = std::chrono::seconds(2);
constexpr auto kTouchWaitSlice = std::chrono::milliseconds(20);
/// Handed back by the UI thread when there is no display to point at.
constexpr uint64_t kNoPointer = UINT64_MAX;
/// How long a Web Setup request waits for the UI thread's answer. An apply rebuilds
/// home, which takes seconds of UI thread on a slow board.
constexpr auto kSetupWait = std::chrono::seconds(15);
constexpr const char* kHomePanelId = "home";

web_setup::ScreenGeometry web_setup_screen_geometry() {
    web_setup::ScreenGeometry g;
    if (lv_display_t* disp = lv_display_get_default()) {
        g.w = lv_display_get_horizontal_resolution(disp);
        g.h = lv_display_get_vertical_resolution(disp);
    }
    lv_area_t area{};
    if (get_global_home_panel().grid_content_area(area)) {
        g.content_x = area.x1;
        g.content_y = area.y1;
        g.content_w = lv_area_get_width(&area);
        g.content_h = lv_area_get_height(&area);
    }
    g.nav_w = nav::side_navbar_width();
    return g;
}

std::unique_ptr<web_setup::SettingsEndpoint> make_web_settings() {
    return std::make_unique<web_setup::SettingsEndpoint>(web_setup::app_settings_env());
}

std::unique_ptr<web_setup::LayoutEndpoint> make_web_setup() {
    web_setup::LayoutEndpoint::Env env;
    env.home_config = []() -> PanelWidgetConfig* {
        return &PanelWidgetManager::instance().get_widget_config(kHomePanelId);
    };
    env.settings = [] { return Config::get_instance(); };
    env.would_close_ui = [] { return get_global_home_panel().rebuild_would_close_ui(); };
    env.rebuild = [] { PanelWidgetManager::instance().notify_config_changed(kHomePanelId); };
    env.printing = [] { return RemoteScreenService::instance().printing(); };
    env.screen = [] { return web_setup_screen_geometry(); };
    env.gated = [](const PanelWidgetDef& def) { return widget_hardware_gated(def); };
    env.app_version = helix_version();
    return std::make_unique<web_setup::LayoutEndpoint>(std::move(env));
}
} // namespace

bool remote_screen_firmware_provides() {
    const char* mode = std::getenv("HELIX_REMOTE_SCREEN");
    if (mode && std::strcmp(mode, "firmware") == 0) {
        return true;
    }
    // Presence, like DisplayManager's own gate on it: set at all means the mirror is attached.
    return std::getenv("HELIX_REMOTE_SCREEN_FB0") != nullptr;
}

std::string remote_screen_route(const std::string& route_file) {
    std::ifstream in(route_file);
    std::string line;
    if (!in || !std::getline(in, line)) {
        return {};
    }
    const auto first = line.find_first_not_of(" \t\r");
    if (first == std::string::npos) {
        return {};
    }
    const auto last = line.find_last_not_of(" \t\r");
    return line.substr(first, last - first + 1);
}

RemoteScreenService& RemoteScreenService::instance() {
    static RemoteScreenService inst;
    return inst;
}

RemoteScreenService::RemoteScreenService() : store_(std::make_shared<ScreenFrameStore>()) {}

RemoteScreenService::~RemoteScreenService() {
    cancel_housekeeping_timer();
}

bool RemoteScreenService::available() const {
#ifdef __ANDROID__
    return false;
#else
    return !remote_screen_firmware_provides();
#endif
}

void RemoteScreenService::init(RemoteScreenManager* screens) {
    auto& settings = RemoteScreenSettingsManager::instance();
    settings.set_available(available());
    if (!available()) {
        spdlog::info("[RemoteScreen] The firmware serves the screen; built-in server off");
        return;
    }
    if (screens && !sink_attached_) {
        screens->add_sink(std::make_unique<ScreenServerSink>(store_));
        screens->start();
        sink_attached_ = true;
        // On the top layer, so no panel or overlay covers it; it hides itself
        // through its subject binding.
        if (!lv_xml_create(lv_layer_top(), "remote_control_indicator", nullptr)) {
            spdlog::warn("[RemoteScreen] remote_control_indicator creation failed");
        }
    }
    settings.set_change_handler([this] { apply_settings(); });
    // The next printer's own connect reconciles its webcam list.
    settings.set_printer_handler([this] {
        // A held layout change, and a settings revert, belong to the printer they were
        // made for.
        if (web_setup_) {
            web_setup_->drop_pending();
        }
        if (web_settings_) {
            web_settings_->forget_revert();
        }
        // Z offsets are the printer's own: neither a revert nor a save in flight carries over.
        if (web_zoffset_) {
            web_zoffset_->forget();
        }
        if (web_devices_) {
            web_devices_->forget_revert();
        }
        if (web_leds_) {
            web_leds_->forget_revert();
        }
        if (web_labels_) {
            web_labels_->forget_revert();
        }
        apply_server();
    });
    // A held readout would keep its held value until its subject next notified.
    settings.set_viewer_left_handler([] { ui::temperature::show_unheld_readings(); });
    settings.set_forget_handler([this] {
        if (pairing_) {
            pairing_->forget_all();
        }
        // A signed-out browser's change is no longer anyone's to revert.
        if (web_settings_) {
            web_settings_->forget_revert();
        }
        if (web_materials_) {
            web_materials_->forget_revert();
        }
        if (web_themes_) {
            web_themes_->forget_revert();
        }
        if (web_zoffset_) {
            web_zoffset_->forget();
        }
        if (web_devices_) {
            web_devices_->forget_revert();
        }
        if (web_leds_) {
            web_leds_->forget_revert();
        }
        if (web_labels_) {
            web_labels_->forget_revert();
        }
        if (pin_gate_) {
            pin_gate_->forget();
        }
        if (web_files_) {
            web_files_->forget();
        }
        if (web_icons_) {
            web_icons_->forget();
        }
    });
    settings.set_remote_input_check(
        [] { return remote::RemotePointer::instance().owns(lv_indev_active()); });
    apply_settings();
}

void RemoteScreenService::watch_print_state() {
    auto& ps = get_printer_state();
    print_observer_ = ui::observe<int>(
        ps.print_state().get_print_active_subject(), this,
        [](RemoteScreenService* self, int active) { self->printing_.store(active != 0); },
        ps.print_state().get_static_subjects_lifetime());
}

void RemoteScreenService::apply_settings() {
    // Runs on every connect, after a printer switch has rebuilt the print subjects.
    watch_print_state();
    apply_server();
    if (IMoonrakerAPI* api = get_moonraker_api()) {
        sync_remote_screen_webcam(*api, get_printer_state().moonraker_locality());
    }
}

void RemoteScreenService::apply_server() {
    auto& settings = RemoteScreenSettingsManager::instance();
    const bool want = available() && settings.get_enabled();

    if (!want) {
        stop_server();
        store_->release();
        return;
    }

    // Before this connection's verdict, assume this host: most screens run beside
    // their Moonraker, and the verdict re-decides on connect.
    const std::string route = remote_screen_effective_route(
        get_printer_state().moonraker_locality() == MoonrakerLocality::Remote,
        remote_screen_route(writable_path(".remote_screen_route")));
    const bool lan_mode = route.empty();
    settings.set_lan_mode(lan_mode);
    if (server_ && lan_mode != lan_mode_) {
        stop_server();
    }
    if (server_) {
        server_->set_control_allowed(settings.get_control());
        server_->set_pairing_required(settings.get_pairing_required());
        return;
    }

    // In every mode: behind nginx, Web Setup still pairs (a rebound host name passes
    // the Origin check there, and only a paired browser may use the setup API).
    {
        PairingStore::Persist persist;
        // The store is used from the HTTP thread; config and subjects belong to the UI thread.
        persist.save_code = [](const std::string& code) {
            ui::queue_update("remote_screen::save_pair_code", [code] {
                RemoteScreenSettingsManager::instance().set_pair_code(code);
            });
        };
        persist.save_tokens = [](const std::vector<std::string>& tokens) {
            ui::queue_update("remote_screen::save_paired", [tokens] {
                RemoteScreenSettingsManager::instance().set_paired_tokens(tokens);
            });
        };
        pairing_ = std::make_shared<PairingStore>(settings.get_pair_code(),
                                                  settings.get_paired_tokens(), persist);
    }

    ScreenServerHooks hooks;
    hooks.request_full_redraw = [store = store_] {
        ui::queue_update("remote_screen::full_redraw", [store] {
            if (lv_obj_t* screen = lv_screen_active()) {
                lv_obj_invalidate(screen);
            }
            lv_obj_invalidate(lv_layer_top());
            // On the UI thread, between refreshes: the next one to finish is whole.
            store->note_full_invalidate();
        });
    };
    hooks.is_printing = [this] { return printing_.load(); };
    hooks.apply_touch = [this](const TouchEvent& e) { return apply_touch(e); };
    hooks.pairing = pairing_;
    hooks.pair_code_shown = [this] { return pair_code_shown_.load(); };
    hooks.web_setup = [this](SetupRoute route, const std::string& body, const std::string& token,
                             const std::string& query) {
        return run_web_setup(route, body, token, query);
    };
    if (!web_setup_) {
        web_setup_ = make_web_setup();
    }
    if (!web_settings_) {
        web_settings_ = make_web_settings();
    }
    if (!web_materials_) {
        web_materials_ = std::make_unique<web_setup::MaterialsEndpoint>();
    }
    if (!web_themes_) {
        web_themes_ = std::make_unique<web_setup::ThemesEndpoint>(web_setup::app_themes_env());
    }
    if (!web_zoffset_) {
        web_zoffset_ = std::make_unique<web_setup::ZOffsetEndpoint>(web_setup::app_zoffset_env());
    }
    if (!web_devices_) {
        web_devices_ = std::make_unique<web_setup::DevicesEndpoint>(web_setup::app_devices_env());
    }
    if (!web_leds_) {
        web_leds_ = std::make_unique<web_setup::LedsEndpoint>();
    }
    if (!web_labels_) {
        web_labels_ = std::make_unique<web_setup::LabelsEndpoint>();
    }
    if (!web_files_) {
        web_files_ = std::make_unique<web_setup::FilesEndpoint>(web_setup::app_files_env());
    }
    if (!web_sounds_) {
        web_sounds_ = std::make_unique<web_setup::SoundsEndpoint>(web_setup::app_sounds_env());
    }
    if (!web_icons_) {
        web_icons_ = std::make_unique<web_setup::IconsEndpoint>(web_setup::app_icons_env());
    }
    if (!web_plugins_) {
        web_plugins_ = std::make_unique<web_setup::PluginsEndpoint>(web_setup::app_plugins_env());
    }
    if (!pin_gate_) {
        pin_gate_ = std::make_unique<web_setup::PinGate>(web_setup::app_pin_env(pairing_));
    }

    ScreenServerConfig cfg;
    cfg.bind_host = lan_mode ? "0.0.0.0" : "127.0.0.1";
    cfg.port = settings.get_port();
    cfg.control_allowed = settings.get_control();
    cfg.lan_mode = lan_mode;
    cfg.pairing_required = settings.get_pairing_required();
    cfg.device_hostname = local_hostname();
    cfg.page_path = asset_path("assets/remote_screen/index.html");
    cfg.setup_dir = asset_path("assets/web/setup");

    auto server = std::make_unique<ScreenHttpServer>(store_, hooks);
    if (!server->start(cfg)) {
        return;
    }
    server_ = std::move(server);
    lan_mode_ = lan_mode;
    serving_.store(true);

    if (!housekeeping_timer_) {
        housekeeping_timer_ = lv_timer_create(
            [](lv_timer_t* t) {
                static_cast<RemoteScreenService*>(lv_timer_get_user_data(t))
                    ->housekeeping_tick(std::chrono::steady_clock::now());
            },
            kHousekeepingMs, this);
    }
}

void RemoteScreenService::housekeeping_tick(std::chrono::steady_clock::time_point now) {
    if (store_->release_if_idle()) {
        spdlog::debug("[RemoteScreen] Viewer gone; frame buffers released");
    }
    if (auto rel = touch_session_.take_stale_release(now)) {
        spdlog::info("[RemoteScreen] Releasing a remote press nobody finished");
        remote::RemotePointer::instance().set_logical_state(rel->x, rel->y, false);
    }
    RemoteScreenSettingsManager::instance().set_control_active(
        serving_.load() && remote_control_active(touch_session_.last_event(), now));
    RemoteScreenSettingsManager::instance().set_viewer_watching(viewer_active());
    // Read by POST pair on the HTTP thread: a code is accepted only while it is on
    // this display, where whoever types it read it.
    pair_code_shown_.store(serving_.load() && ui::screen_secret_state() == ScreenSecret::Shown);
    if (web_setup_) {
        web_setup_->tick();
    }
}

void RemoteScreenService::stop_server() {
    serving_.store(false);
    RemoteScreenSettingsManager::instance().set_viewer_watching(false);
    if (server_) {
        server_->stop();
        server_.reset();
    }
    cancel_housekeeping_timer();
    pair_code_shown_.store(false);
    touch_session_.reset();
    if (web_setup_) {
        web_setup_->drop_pending();
    }
    if (web_settings_) {
        web_settings_->forget_revert();
    }
    if (web_materials_) {
        web_materials_->forget_revert();
    }
    if (web_themes_) {
        web_themes_->forget_revert();
    }
    if (web_zoffset_) {
        web_zoffset_->forget();
    }
    if (web_devices_) {
        web_devices_->forget_revert();
    }
    if (web_leds_) {
        web_leds_->forget_revert();
    }
    if (web_labels_) {
        web_labels_->forget_revert();
    }
    if (pin_gate_) {
        pin_gate_->forget();
    }
    if (web_files_) {
        web_files_->forget();
    }
    if (web_icons_) {
        web_icons_->forget();
    }
    RemoteScreenSettingsManager::instance().set_control_active(false);
    if (remote::RemotePointer::instance().pressed()) {
        auto& ptr = remote::RemotePointer::instance();
        ptr.set_logical_state(ptr.x(), ptr.y(), false);
    }
}

bool RemoteScreenService::apply_touch(const TouchEvent& e) {
    if (!touch_session_.on_event(e, std::chrono::steady_clock::now())) {
        return true; // a move after the stale press was released: nothing to drive
    }
    auto baseline = std::make_shared<std::promise<uint64_t>>();
    auto taken = baseline->get_future();
    ui::queue_update("remote_screen::touch", [baseline, e] {
        // The server may have stopped while this waited in the queue; nothing would
        // release a press made now.
        if (!RemoteScreenService::instance().serving_.load()) {
            baseline->set_value(kNoPointer);
            return;
        }
        // RemotePointer's read callback owns waking and swallowing the wake
        // gesture. Activity here could wake the display before it samples the press.
        auto& ptr = remote::RemotePointer::instance();
        if (!ptr.ensure_created()) {
            baseline->set_value(kNoPointer);
            return;
        }
        const uint64_t before = ptr.read_count();
        ptr.set_logical_state(e.x, e.y, e.type != TouchEvent::Type::Up);
        baseline->set_value(before);
    });
    // Waited in slices so stop_server(), which joins this thread from the UI thread,
    // is never held for the whole wait by a queue only the UI thread can drain.
    const auto deadline = std::chrono::steady_clock::now() + kTouchQueueWait;
    while (taken.wait_for(kTouchWaitSlice) != std::future_status::ready) {
        if (!serving_.load() || std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
    }
    uint64_t before = kNoPointer;
    try {
        before = taken.get();
    } catch (const std::future_error&) {
        // The queue dropped the update unrun (shutdown).
        return false;
    }
    if (before == kNoPointer) {
        return false;
    }
    return remote::RemotePointer::instance().wait_for_samples(before, kTouchSampleWait, [this] {
        return serving_.load();
    }) == remote::RemotePointer::WaitResult::Sampled;
}

SetupReply RemoteScreenService::answer_web_setup(SetupRoute route, const std::string& body,
                                                 const std::string& pair_token,
                                                 const std::string& query) {
    if (!serving_.load() || !pin_gate_) {
        return {503, {}};
    }
    // With a lock PIN set, every route but the unlock itself needs a live unlock.
    if (route == SetupRoute::Unlock) {
        return pin_gate_->unlock(pair_token, body);
    }
    if (auto refused = pin_gate_->check(pair_token)) {
        return std::move(*refused);
    }
    const bool settings_route = route == SetupRoute::GetSettings ||
                                route == SetupRoute::ApplySettings ||
                                route == SetupRoute::RevertSettings;
    if (route == SetupRoute::GetHistory) {
        return web_setup::history_reply(web_setup::app_history_sources());
    }
    const bool files_route = route == SetupRoute::GetLog || route == SetupRoute::DownloadLog ||
                             route == SetupRoute::StartBundle || route == SetupRoute::GetBundle ||
                             route == SetupRoute::DownloadBundle;
    if (files_route) {
        return web_files_ ? web_files_->handle(route, body, query) : SetupReply{503, {}};
    }
    const bool plugins_route =
        route == SetupRoute::GetPlugins || route == SetupRoute::EnablePlugin ||
        route == SetupRoute::DisablePlugin || route == SetupRoute::SetPluginSetting ||
        route == SetupRoute::GetPluginLog;
    if (plugins_route) {
        return web_plugins_ ? web_plugins_->handle(route, body, query) : SetupReply{503, {}};
    }
    const bool sounds_route = route == SetupRoute::GetSounds || route == SetupRoute::UploadSound ||
                              route == SetupRoute::DownloadSound ||
                              route == SetupRoute::DeleteSound;
    if (sounds_route) {
        return web_sounds_ ? web_sounds_->handle(route, body, query) : SetupReply{503, {}};
    }
    const bool icons_route = route == SetupRoute::GetIcons || route == SetupRoute::UploadIcon ||
                             route == SetupRoute::DownloadIcon || route == SetupRoute::DeleteIcon ||
                             route == SetupRoute::RevertIcons;
    if (icons_route) {
        return web_icons_ ? web_icons_->handle(route, body, query) : SetupReply{503, {}};
    }
    if (settings_route && web_settings_) {
        return web_settings_->handle(route, body);
    }
    const bool materials_route = route == SetupRoute::GetMaterials ||
                                 route == SetupRoute::ApplyMaterials ||
                                 route == SetupRoute::RevertMaterials;
    if (materials_route) {
        return web_materials_ ? web_materials_->handle(route, body) : SetupReply{503, {}};
    }
    const bool themes_route = route == SetupRoute::GetThemes || route == SetupRoute::SaveTheme ||
                              route == SetupRoute::RevertTheme;
    if (themes_route) {
        return web_themes_ ? web_themes_->handle(route, body) : SetupReply{503, {}};
    }
    const bool zoffset_route = route == SetupRoute::GetZOffset ||
                               route == SetupRoute::ApplyZOffset ||
                               route == SetupRoute::RevertZOffset;
    if (zoffset_route) {
        return web_zoffset_ ? web_zoffset_->handle(route, body) : SetupReply{503, {}};
    }
    const bool devices_route = route == SetupRoute::GetDevices ||
                               route == SetupRoute::ApplyDevices ||
                               route == SetupRoute::RevertDevices;
    if (devices_route) {
        return web_devices_ ? web_devices_->handle(route, body) : SetupReply{503, {}};
    }
    const bool leds_route = route == SetupRoute::GetLeds || route == SetupRoute::ApplyLeds ||
                            route == SetupRoute::RevertLeds;
    if (leds_route) {
        return web_leds_ ? web_leds_->handle(route, body) : SetupReply{503, {}};
    }
    const bool labels_route = route == SetupRoute::GetLabels || route == SetupRoute::ApplyLabels ||
                              route == SetupRoute::RevertLabels;
    if (labels_route) {
        return web_labels_ ? web_labels_->handle(route, body) : SetupReply{503, {}};
    }
    if (!settings_route && web_setup_) {
        return web_setup_->handle(route, body);
    }
    return {503, {}};
}

SetupReply RemoteScreenService::run_web_setup(SetupRoute route, const std::string& body,
                                              const std::string& pair_token,
                                              const std::string& query) {
    // Shared with the queued work: a request this thread gives up on before the UI
    // thread reaches it is abandoned and never runs, so a 503 means nothing changed.
    auto handoff = std::make_shared<web_setup::RequestHandoff>();
    ui::queue_update("remote_screen::web_setup", [handoff, route, body, pair_token, query] {
        if (!handoff->begin()) {
            return;
        }
        handoff->finish(
            RemoteScreenService::instance().answer_web_setup(route, body, pair_token, query));
    });
    // Waited in slices so stop_server(), which joins this thread from the UI thread,
    // is never held for the whole wait by a queue only the UI thread can drain. Work
    // the UI thread has begun is waited for, unless the server stops: that stop may
    // come from inside the work itself, and it joins this thread.
    const auto deadline = std::chrono::steady_clock::now() + kSetupWait;
    auto reply = handoff->wait([deadline] { return std::chrono::steady_clock::now() >= deadline; },
                               [this] { return !serving_.load(); }, kTouchWaitSlice);
    if (!reply) {
        spdlog::warn("[RemoteScreen] Web Setup request got no answer from the UI thread; "
                     "abandoned unrun");
        return {503, {}};
    }
    return *reply;
}

void RemoteScreenService::cancel_housekeeping_timer() {
    ui::lv_timer_cancel_safe(housekeeping_timer_);
    housekeeping_timer_ = nullptr;
}

void RemoteScreenService::shutdown() {
    auto& settings = RemoteScreenSettingsManager::instance();
    settings.set_change_handler(nullptr);
    settings.set_printer_handler(nullptr);
    settings.set_forget_handler(nullptr);
    settings.set_viewer_left_handler(nullptr);
    settings.set_remote_input_check(nullptr);
    print_observer_.reset();
    stop_server();
    pairing_.reset();
    store_->release();
}

bool RemoteScreenService::viewer_active() const {
    return serving_.load() && store_->page_viewer_present();
}

bool RemoteScreenService::running() const {
    return server_ != nullptr;
}

int RemoteScreenService::port() const {
    return server_ ? server_->port() : 0;
}

} // namespace helix
