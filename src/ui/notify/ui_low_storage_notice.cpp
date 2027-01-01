// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_low_storage_notice.h"

#include "ui_notification.h"
#include "ui_panel_notification_history.h"
#include "ui_settings_storage.h"
#include "ui_toast_manager.h"

#include "display_format.h"
#include "i_moonraker_client.h"
#include "json_utils.h"
#include "lvgl.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "settings_manager.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <string>

#include "hv/json.hpp"

namespace helix {

namespace {

constexpr const char* kHandlerName = "LowStorageNotice";
constexpr const char* kNoticeAction = "open_storage";

void open_storage_page() {
    helix::settings::get_storage_settings_overlay().show(lv_screen_active());
}

void on_toast_action(void*) {
    open_storage_page();
}

/// Whether a notify_filelist_changed frame reports a file written to the gcodes root.
bool gcodes_file_written(const nlohmann::json& msg) {
    const auto* payload = json_util::notification_payload(msg);
    if (!payload)
        return false;
    const std::string action = json_util::safe_string(*payload, "action");
    const auto* item = json_util::find_object(*payload, "item");
    return (action == "create_file" || action == "modify_file") && item &&
           json_util::safe_string(*item, "root") == "gcodes";
}

} // namespace

LowStorageNotice::LowStorageNotice(IMoonrakerClient& client, PrinterState& state)
    : client_(client), state_(state) {
    ui::set_notification_action_handler(kNoticeAction,
                                        [](const std::string&) { open_storage_page(); });

    client_.register_method_callback("notify_filelist_changed", kHandlerName,
                                     [this, token = lifetime_.token()](const nlohmann::json& msg) {
                                         // WebSocket thread: judge the frame only, no member
                                         // access.
                                         if (gcodes_file_written(msg))
                                             token.defer("LowStorageNotice::file_written",
                                                         [this]() { request_read(); });
                                     });

    print_observer_ = ui::observe<int>(
        state_.print_state().get_print_active_subject(), this,
        [](LowStorageNotice* self, int active) {
            const bool ended = self->print_was_active_ && active == 0;
            self->print_was_active_ = active != 0;
            if (ended)
                self->request_read();
        },
        state_.get_subjects_lifetime());
}

LowStorageNotice::~LowStorageNotice() {
    client_.unregister_method_callback("notify_filelist_changed", kHandlerName);
}

void LowStorageNotice::request_read() {
    if (pending_read_.get())
        return;
    const uint32_t since = last_read_tick_ ? lv_tick_elaps(*last_read_tick_) : kMinReadGapMs;
    if (since >= kMinReadGapMs) {
        read_now();
        return;
    }
    lv_timer_t* timer = lv_timer_create(
        [](lv_timer_t* t) {
            auto* self = static_cast<LowStorageNotice*>(lv_timer_get_user_data(t));
            self->pending_read_.release(); // a one-shot timer deletes itself
            self->read_now();
        },
        kMinReadGapMs - since, this);
    lv_timer_set_repeat_count(timer, 1);
    pending_read_.reset(timer);
}

void LowStorageNotice::read_now() {
    last_read_tick_ = lv_tick_get();
    client_.send_jsonrpc(
        "server.files.get_directory", nlohmann::json{{"path", "gcodes"}},
        lifetime_.bg_cb("LowStorageNotice::disk_usage",
                        [this](const nlohmann::json& response) {
                            on_reading(
                                perf::MoonrakerPerformanceSource::parse_disk_usage(response));
                        }),
        lifetime_.bg_cb("LowStorageNotice::disk_usage_error", [](const MoonrakerError& err) {
            spdlog::debug("[LowStorageNotice] disk usage read failed: {}", err.message);
        }));
}

void LowStorageNotice::on_reading(
    const std::optional<perf::MoonrakerPerformanceSource::DiskUsageMb>& usage) {
    constexpr uint64_t kMiB = 1024ULL * 1024;
    std::optional<uint64_t> free;
    uint64_t total = 0;
    if (usage) {
        free = usage->free_mb * kMiB;
        total = usage->total_mb * kMiB;
    }
    const int setting = SettingsManager::instance().get_low_storage_warning_mb();
    const bool printing = lv_subject_get_int(state_.print_state().get_print_active_subject()) != 0;
    const storage::SpaceNotice notice =
        storage::judge_free_space(free, total, setting, announced_, printing);
    announced_ = notice.announced;

    const auto level =
        notice.announce == storage::SpaceLevel::Ok ? spdlog::level::debug : spdlog::level::info;
    spdlog::log(level,
                "[LowStorageNotice] free={} MB total={} MB setting={} printing={} announce={} "
                "announced={}",
                usage ? static_cast<long long>(usage->free_mb) : -1LL,
                usage ? static_cast<long long>(usage->total_mb) : -1LL, setting, printing,
                static_cast<int>(notice.announce), static_cast<int>(notice.announced));
    if (notice.announce == storage::SpaceLevel::Ok)
        return;

    const bool critical = notice.announce == storage::SpaceLevel::Critical;
    const ToastSeverity severity = critical ? ToastSeverity::ERROR : ToastSeverity::WARNING;
    const std::string message =
        fmt::format(fmt::runtime(critical ? lv_tr("Printer storage is almost full: {} free")
                                          : lv_tr("Printer storage is low: {} free")),
                    display_format::format_file_size(static_cast<size_t>(*free)));
    ui::notification_history_only(severity, lv_tr("Storage"), message.c_str(), kNoticeAction);
    ToastManager::instance().show_with_action(severity, message.c_str(), lv_tr("View"),
                                              on_toast_action, nullptr, 10000);
}

} // namespace helix
