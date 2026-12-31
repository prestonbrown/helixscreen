// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file ams_state.cpp
 * @brief Multi-filament system state singleton with async backend callbacks
 *
 * @pattern Singleton with static s_shutdown_flag atomic for callback safety
 * @threading Updated from WebSocket callbacks; shutdown flag prevents post-destruction access
 * @gotchas MoonrakerClient may be destroyed during static destruction
 *
 * @see ams_backend_afc.cpp, ams_backend_toolchanger.cpp
 */

#include "ams_state.h"

#include "ams_active_spool_switcher.h"
#include "ams_backend_registry.h"
#include "ams_bypass_policy.h"
#include "ams_dryer.h"
#include "ams_feeder_control.h"
#include "ams_firmware_spool_link.h"
#include "ams_gate_selector.h"
#include "ams_lane_empty_settle.h"
#include "ams_lane_faults.h"
#include "ams_lane_nouns.h"
#include "ams_lane_state.h"
#include "ams_nozzle_heat_command.h"
#include "ams_print_area_intrusion.h"
#include "ams_runout_grace.h"
#include "ams_shared_spool_lanes.h"
#include "ams_standing_fault.h"
#include "ams_state_internal.h"
#include "ams_status_line.h"
#include "ams_step_model.h"
#include "ams_tool_topology.h"
#include "ams_unit_link.h"
#include "app_globals.h"
#include "color_utils.h"
#include "connection_state.h"
#include "core/contract_breach.h"
#include "core/data_root_resolver.h"
#include "core/error_reporting.h"
#include "core/temperature_units.h"
#include "core/text_io.h"
#include "core/update_queue.h"
#include "display_numbering.h"
#include "filament_accounting_controller.h"
#include "filament_database.h"
#include "filament_display_name.h"
#include "filament_op_slot_resolver.h"
#include "filament_sensor_manager.h"
#include "format_utils.h"
#include "helix_lvgl_anomaly.h"
#include "helix_psram_attr.h"
#include "i_moonraker_api.h"
#include "klippy_state.h"
#include "lane_source_store.h"
#include "lane_translation.h"
#include "lvgl.h"
#include "notice.h"
#include "print_stop_reason.h"
#include "printer_discovery.h"
#include "printer_event_journal.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "runtime_config.h"
#include "settings_manager.h"
#include "spoolman_manager.h"
#include "spoolman_tag_uid.h"
#include "spoolman_types.h"
#include "system/usage_actions.h"
#include "temperature_rules.h"
#include "tool_state.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <optional>
#include <unordered_map>
#include <vector>

namespace helix {

static_assert(RunoutGrace::kMaxSlots == AmsState::kMaxSlots, "one unload stamp per slot subject");

namespace ams_state_detail {

namespace {

/// @p slot without a spool name that only repeats the name of the tool it maps
/// to, which a backend with nothing better fills the name with: it names the
/// tool, which the sidebar's mounted line does, not the spool.
helix::SlotInfo without_tool_name_as_spool_name(helix::SlotInfo slot) {
    if (slot.mapped_tool < 0 || slot.spool_name.empty())
        return slot;
    for (const auto& tool : helix::ToolState::instance().tools()) {
        if (tool.index == slot.mapped_tool && tool.name == slot.spool_name) {
            slot.spool_name.clear();
            break;
        }
    }
    return slot;
}

/// Whether the sidebar's mounted line already names the head lane @p slot of
/// @p backend feeds: a printer with several heads, that head mounted.
bool mounted_line_names_head(const helix::AmsBackend& backend, int slot) {
    const auto& tools = helix::ToolState::instance();
    const auto head = backend.head_for_slot(slot);
    return tools.has_multiple_toolheads() && head && *head == tools.active_tool_index();
}

/// Whether @p backend's positions are toolheads (a tool changer's tools).
bool positions_are_heads(const helix::AmsBackend& backend) {
    const helix::ui::LaneNoun noun = backend.lane_noun();
    return noun == helix::ui::LaneNoun::Tool || noun == helix::ui::LaneNoun::Toolhead;
}

/// The loaded card's two lines where the position is a toolhead: the filament
/// (its spool's name, else its material) over its colour. The head itself is
/// named by the sidebar's mounted line above the card.
std::pair<std::string, std::string> head_card_lines(const helix::SlotInfo& slot,
                                                    const helix::SpoolIdentity* identity) {
    const helix::FilamentLabelParts parts = helix::resolve_filament_label_parts(
        without_tool_name_as_spool_name(slot), identity, /*color_fallback=*/{});
    std::string colour =
        slot.color_name.empty()
            ? std::string(helix::ams::slot_color_name(slot.color_rgb, slot.translucent))
            : slot.color_name;
    // A name that is only the colour says nothing the second line does not.
    const bool named = !parts.name.empty() && parts.name != slot.color_name;
    std::string top = named ? parts.name : parts.material;
    if (top.empty())
        top = parts.name.empty() ? std::string(lv_tr("Filament")) : parts.name;
    return {std::move(top), std::move(colour)};
}
// Shutdown flag to prevent async callbacks from accessing destroyed singleton
std::atomic<bool> s_shutdown_flag{false};
} // namespace

void assert_main_thread(const char* caller) {
    if (!ui::is_main_thread()) {
        report_off_main(caller);
    }
}

void report_off_main(const char* caller) {
    char msg[128];
    std::snprintf(msg, sizeof(msg), "[AMS State] %s called off the main thread", caller);
    if (ui::strict_ui_checks()) {
        ui::report_ui_contract_breach(msg);
    }
    // Once per process: an off-main caller usually repeats on every frame.
    static std::atomic<bool> reported{false};
    if (reported.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    spdlog::error("{}", msg);
    helix_lvgl_anomaly("ams_off_main", msg);
}

bool shutting_down() {
    return s_shutdown_flag.load(std::memory_order_acquire);
}

} // namespace ams_state_detail

using ams_state_detail::assert_main_thread;
using ams_state_detail::set_int_if_changed;
using ams_state_detail::slot_error_state;

AmsState& AmsState::instance() {
    // ~9.5KB singleton: relocate to PSRAM on ESP to reclaim internal DRAM (it's
    // app-state, first touched at runtime, never DMA/ISR). No-op elsewhere.
    static HELIX_PSRAM_BSS AmsState instance;
    return instance;
}

LogoArt AmsState::get_logo(const std::string& type_name) {
    std::string lower_name = helix::text_io::to_lower(type_name);

    // Strip common suffixes like " (mock)", " (test)", etc.
    size_t paren_pos = lower_name.find(" (");
    if (paren_pos != std::string::npos) {
        lower_name = lower_name.substr(0, paren_pos);
    }

    // Strip trailing unit numbers like "box turtle 1" → "box turtle"
    while (!lower_name.empty() && lower_name.back() == ' ') {
        lower_name.pop_back();
    }
    while (!lower_name.empty() && std::isdigit(static_cast<unsigned char>(lower_name.back()))) {
        lower_name.pop_back();
    }
    while (!lower_name.empty() && lower_name.back() == ' ') {
        lower_name.pop_back();
    }

    // Map system names to logo paths
    // Every logo is a 64x64 PNG. A mono mark is white on transparent and the UI tints it
    // to the text color; a color mark is drawn as is.
    struct Entry {
        std::string path;
        bool color;
    };
    static const std::unordered_map<std::string, Entry> logo_map = {
        // AFC (Armored Turtle) - has its own logo
        {"afc", {asset_component_uri("assets/images/ams/afc_64.png"), false}},
        {"box turtle", {asset_component_uri("assets/images/ams/box_turtle_64.png"), false}},
        {"box_turtle", {asset_component_uri("assets/images/ams/box_turtle_64.png"), false}},
        {"boxturtle", {asset_component_uri("assets/images/ams/box_turtle_64.png"), false}},

        // Happy Hare - generic firmware, has its own logo
        {"happy hare", {asset_component_uri("assets/images/ams/happy_hare_64.png"), false}},
        {"happy_hare", {asset_component_uri("assets/images/ams/happy_hare_64.png"), false}},
        {"happyhare", {asset_component_uri("assets/images/ams/happy_hare_64.png"), false}},

        // Specific hardware types (when detected or configured)
        {"ercf", {asset_component_uri("assets/images/ams/ercf_64.png"), false}},
        {"3ms", {asset_component_uri("assets/images/ams/3ms_64.png"), false}},
        {"tradrack", {asset_component_uri("assets/images/ams/tradrack_64.png"), false}},
        {"mmx", {asset_component_uri("assets/images/ams/mmx_64.png"), false}},
        {"night owl", {asset_component_uri("assets/images/ams/night_owl_64.png"), false}},
        {"night_owl", {asset_component_uri("assets/images/ams/night_owl_64.png"), false}},
        {"nightowl", {asset_component_uri("assets/images/ams/night_owl_64.png"), false}},
        {"quattro box", {asset_component_uri("assets/images/ams/quattro_box_64.png"), false}},
        {"quattro_box", {asset_component_uri("assets/images/ams/quattro_box_64.png"), false}},
        {"quattrobox", {asset_component_uri("assets/images/ams/quattro_box_64.png"), false}},

        // QIDI Box - has its own logo (prestonbrown/helixscreen#1514)
        {"qidi box", {asset_component_uri("assets/images/ams/qidi_box_64.png"), false}},
        {"qidi_box", {asset_component_uri("assets/images/ams/qidi_box_64.png"), false}},
        {"qidibox", {asset_component_uri("assets/images/ams/qidi_box_64.png"), false}},
        {"btt vivid", {asset_component_uri("assets/images/ams/btt_vivid_64.png"), false}},
        {"btt_vivid", {asset_component_uri("assets/images/ams/btt_vivid_64.png"), false}},
        {"bttvivid", {asset_component_uri("assets/images/ams/btt_vivid_64.png"), false}},
        {"vivid", {asset_component_uri("assets/images/ams/btt_vivid_64.png"), false}},
        {"kms", {asset_component_uri("assets/images/ams/kms_64.png"), false}},
        // OpenAMS: a full-color mark, drawn untinted.
        {"open ams", {asset_component_uri("assets/images/ams/openams_64.png"), true}},
        {"open_ams", {asset_component_uri("assets/images/ams/openams_64.png"), true}},
        {"openams", {asset_component_uri("assets/images/ams/openams_64.png"), true}},

        // AFC unit types with no artwork of their own (Claymore is new in AFC
        // v1.2.0; the rest predate it). They fall back to the AFC mark:
        // wrong-but-related beats a blank slot, and the alternative is
        // silently rendering nothing.
        {"htlf", {asset_component_uri("assets/images/ams/afc_64.png"), false}},
        {"claymore", {asset_component_uri("assets/images/ams/afc_64.png"), false}},
        {"emu", {asset_component_uri("assets/images/ams/afc_64.png"), false}},
    };

    auto it = logo_map.find(lower_name);
    if (it != logo_map.end()) {
        return {it->second.path.c_str(), it->second.color};
    }

    // AFC names a unit by type AND instance — "Box_Turtle Turtle_1" — so the
    // whole string never matches a type key and every AFC unit falls through to
    // the generic AFC mark, Box Turtles included. Retry on the leading token,
    // which is the type. Only reached once the exact lookup has failed, so
    // multi-word system names ("happy hare") keep their own entry.
    const size_t space_pos = lower_name.find(' ');
    if (space_pos != std::string::npos && space_pos > 0) {
        it = logo_map.find(lower_name.substr(0, space_pos));
        if (it != logo_map.end()) {
            return {it->second.path.c_str(), it->second.color};
        }
    }
    return {};
}

LogoArt AmsState::get_unit_logo(const AmsUnit& unit, const AmsSystemInfo& info) {
    LogoArt art = get_logo(unit.name);
    if (!art.path || !art.path[0]) {
        art = get_logo(info.type_name);
    }
    return art;
}

const char* AmsState::get_logo_path(const std::string& type_name) {
    return get_logo(type_name).path;
}

AmsState::AmsState() {
    std::memset(action_detail_buf_, 0, sizeof(action_detail_buf_));
    std::memset(system_name_buf_, 0, sizeof(system_name_buf_));
    std::memset(system_logo_buf_, 0, sizeof(system_logo_buf_));
    std::memset(current_material_text_buf_, 0, sizeof(current_material_text_buf_));
    std::memset(current_slot_text_buf_, 0, sizeof(current_slot_text_buf_));
    std::memset(current_weight_text_buf_, 0, sizeof(current_weight_text_buf_));
    std::memset(clog_meter_mode_text_buf_, 0, sizeof(clog_meter_mode_text_buf_));
    std::memset(clog_meter_center_text_buf_, 0, sizeof(clog_meter_center_text_buf_));
    std::memset(clog_meter_label_left_buf_, 0, sizeof(clog_meter_label_left_buf_));
    std::memset(clog_meter_label_right_buf_, 0, sizeof(clog_meter_label_right_buf_));
    std::memset(clog_meter_note_text_buf_, 0, sizeof(clog_meter_note_text_buf_));
}

AmsState::~AmsState() {
    // Signal shutdown to prevent async callbacks from accessing this instance
    ams_state_detail::s_shutdown_flag.store(true, std::memory_order_release);

    // During static destruction, the MoonrakerClient may already be destroyed.
    // Release subscriptions without unsubscribing to avoid calling into dead objects.
    // SubscriptionGuard::release() abandons the subscription — no mutex access needed.
    registry_.release_all();
}

void AmsState::drop_unstated_switchers(const nlohmann::json& whole_status) {
    for (const auto& backend : registry_.backends()) {
        if (auto* report = backend ? backend->as<IActiveSpoolSwitcherReport>() : nullptr) {
            report->drop_unstated_switchers(whole_status);
        }
    }
}

void AmsState::init_backend_from_hardware(const helix::PrinterDiscovery& hardware,
                                          IMoonrakerAPI* api, IMoonrakerClient* client) {
    // A backend outlives a Klipper restart, which can remove the object that said it
    // switches the active spool.
    for (const auto& backend : registry_.backends()) {
        if (auto* report = backend ? backend->as<IActiveSpoolSwitcherReport>() : nullptr) {
            report->retain_switchers(hardware.printer_objects());
        }
    }

    const auto& systems = hardware.detected_ams_systems();
    if (systems.empty()) {
        spdlog::debug("[AMS State] No AMS systems detected, skipping");
        assert_main_thread();
        reclaim_orphaned_bypass_record();
        return;
    }

    if (get_runtime_config()->should_mock_ams()) {
        spdlog::debug("[AMS State] Mock mode active, skipping real backend initialization");
        return;
    }

    assert_main_thread();
    if (registry_.count() > 0) {
        spdlog::debug("[AMS State] Backends already initialized, skipping");
        return;
    }

    // Discovery names at most one system: a printer has one filament system.
    const auto& system = systems.front();
    spdlog::info("[AMS State] Creating backend for: {} ({})", system.name,
                 ams_type_to_string(system.type));

    auto backend = AmsBackend::create(system.type, api, client, &hardware);
    if (!backend) {
        spdlog::warn("[AMS State] Failed to create {} backend", system.name);
        return;
    }

    backend->set_discovery(hardware);
    AmsBackend* const started = backend.get();
    add_backend(std::move(backend));
    const auto result = started->start();
    spdlog::debug("[AMS State] Backend {} started, result={}", system.name,
                  static_cast<bool>(result));

    // Sync immediately to propagate static system_info (total_slots, type, etc.)
    // from the newly created backend to UI subjects. Without this, the
    // ams_slot_count gate stays at 0 until the first async event arrives — which
    // may never happen if the backend's initial query returns no matching objects
    // (e.g. native ZMOD IFS without lessWaste per-port sensors).
    sync_from_backend();
}

void AmsState::set_backend(std::unique_ptr<AmsBackend> backend) {
    assert_main_thread();

    clear_backends();

    if (backend) {
        auto type = backend->get_type();
        add_backend(std::move(backend));
        spdlog::debug("[AMS State] Backend set (type={})", ams_type_to_string(type));
    }
}

int AmsState::add_backend(std::unique_ptr<AmsBackend> backend) {
    assert_main_thread();

    // Stamped before registration: only AmsState may set a backend's index,
    // and add() is main-thread only, so count() is the index add() assigns.
    if (backend) {
        backend->set_backend_index(registry_.count());
    }
    const int index = registry_.add(
        std::move(backend), [this](int i, const std::string& event, const std::string& data) {
            // The printer's filament system is the first backend registered;
            // a later one's events are dropped (see add_backend()).
            if (i == 0) {
                on_backend_event(event, data);
            }
        });
    ++backend_generation_;
    invalidate_system_info();

    lv_subject_set_int(&backend_count_, registry_.count());
    sync_lane_records_ready();
    if (index == 0) {
        restart_unclaimed_toolhead_grace();
    }
    return index;
}

std::optional<AmsType> AmsState::primary_type() const {
    return registry_.primary_type();
}

double AmsState::printable_y_shrink_mm() const {
    const AmsBackend* backend = get_backend();
    const auto* intrusion = backend != nullptr ? backend->as<IPrintAreaIntrusion>() : nullptr;
    return intrusion != nullptr ? intrusion->printable_y_shrink_mm() : 0.0;
}

std::optional<BackendTraits> AmsState::primary_traits() const {
    return registry_.primary_traits();
}

bool AmsState::any_filament_batch_in_flight() const {
    return registry_.any_filament_batch_in_flight();
}

void AmsState::before_disconnect() {
    assert_main_thread();
    registry_.release_sinks();
    FilamentConsumptionTracker::instance().flush_external_sink();
    for (const auto& backend : registry_.backends()) {
        if (backend) {
            backend->before_disconnect();
        }
    }
}

void AmsState::clear_backends() {
    assert_main_thread();
    // A hold names a phase of the departing backend's template.
    clear_heat_hold();

    registry_.clear();
    ++backend_generation_;
    invalidate_system_info();
    system_info_snapshot_ = {};

    // Registration stamps indices from 0 again, so the next set of backends
    // takes these blocks of lane ids. A declaration left behind would be
    // handed to whatever hardware lands on the same block next.
    helix::ams::reset_lane_sources();
    // The bypass record goes with them; the next printer's is read afresh.
    restart_bypass_reads();
    // A prompt about the departing system's toolhead asks about hardware that
    // is gone.
    if (unclaimed_toolhead_gate_.prompt_open()) {
        helix::publish_ui_request({helix::UiRequestKind::DismissUnclaimedToolheadPrompt});
    }
    unclaimed_toolhead_gate_.reset();
    unclaimed_toolhead_grace_over_ = false;
    unclaimed_toolhead_grace_timer_.reset();
    refresh_bypass_record();
    // So does a 1.0 import still waiting on the departing backend's lanes: the next
    // discovery starts its own, and this one would finish against the next backend.
    legacy_import_ = LegacyImport{};

    // The runout edge state describes a specific backend's flag history. A new
    // backend's first sample must re-seed rather than read as a transition.
    prev_backend_runout_ = false;
    lane_presence_seen_.clear();
    drop_lanes_emptying();
    runout_edge_armed_ = false;
    runout_prev_paused_ = false;
    runout_level_seeded_ = false;
    // Same reasoning for the unload grace: it was armed for a removal on the
    // backend going away, and nothing the next one reports can be that. The
    // per-slot stamps index the departing backend's slots; kept, they would
    // suppress a real runout on the same index of the next backend.
    runout_grace_.reset();
    // What each lane's tag last named belongs to the departing backend's lanes.
    tag_link_tracker_.clear();
    firmware_link_tracker_.clear();
    tag_pairing_tracker_.clear();
    tag_moves_.clear();
    tag_undos_.clear();
    // A hold describes an operation on the departing backend.
    optimistic_action_until_.reset();
    // Every trace describes the departing backend's buffers.
    buffer_traces_.clear();
    // The next backend gets its own overflow warning.
    slot_overflow_warned_total_ = 0;
    if (initialized_) {
        publish_buffer_reading(BufferReading{});
    }

    // Drop AMS-derived tool topology so the UI doesn't show stale tool pills
    // between backend disappearance and the next reconnect's init_tools().
    helix::ToolState::instance().clear_ams_topology();
    helix::ToolState::instance().clear_backend_active_tool();

    reset_backend_subjects();
}

void AmsState::reset_backend_subjects() {
    // Every subject a backend sync writes goes back to its init_subjects() value. A live
    // printer switch keeps every panel, so one value left behind shows the departed
    // printer's filament system on the next one.
    lv_subject_set_int(&backend_count_, 0);
    fault_cause_.clear();
    last_unit_refused_ = false;
    last_selector_homed_.reset();
    last_bowden_travel_.reset();

    // System, action and current-tool state: the sync path with an empty system.
    sync_system_subjects(AmsSystemInfo{});
    sync_shared_heater(nullptr, AmsSystemInfo{});
#if HELIX_HAS_PATH_SENSORS
    sync_path_sensors(nullptr, AmsSystemInfo{});
#endif
    sync_lane_records_ready();
    // The action edge above belongs to no operation on the next printer.
    runout_grace_.reset();
    lv_subject_set_string(&ams_system_name_, "");
    system_logo_buf_[0] = '\0';
    lv_subject_set_pointer(&ams_system_logo_, nullptr);
    lv_subject_set_int(&ams_system_has_logo_, 0);
    lv_subject_set_int(&ams_system_logo_color_, 0);
    lv_subject_set_string(&ams_action_detail_, "");
    last_operation_detail_.clear();
    lv_subject_set_int(&toolchange_step_, -1);

    lv_subject_set_int(&filament_loaded_, 0);
    lv_subject_set_int(&filament_runout_, 0);
    lv_subject_set_int(&bypass_active_, 0);
    lv_subject_set_int(&supports_bypass_, 0);
    lv_subject_set_int(&ams_feeder_open_, 0);
    lv_subject_set_int(&ams_slot_count_, 0);
    lv_subject_set_int(&ams_has_device_ops_, 0);
    lv_subject_set_int(&active_tool_port_present_, 1);

    lv_subject_set_int(&toolchange_visible_, 0);
    lv_subject_set_int(&ams_current_toolchange_, -1);
    lv_subject_set_int(&ams_number_of_toolchanges_, 0);
    lv_subject_set_string(&toolchange_text_, "");
    lv_subject_set_string(&toolchange_next_text_, "");
    lv_subject_set_int(&toolchange_next_color_, static_cast<int>(kNoFilamentPaint));
    lv_subject_set_int(&toolchange_next_shown_, 0);

    lv_subject_set_int(&path_topology_, static_cast<int>(PathTopology::HUB));
    lv_subject_set_int(&path_filament_segment_, static_cast<int>(PathSegment::NONE));
    lv_subject_set_int(&path_lane_motion_, -1);
    lv_subject_set_int(&path_bowden_progress_, -1);

    lv_subject_set_int(&all_units_disconnected_, 0);
    lv_subject_set_int(&viewed_unit_disconnected_, 0);
    set_unit_page(0, 0);
    set_unit_page_header("", nullptr);
    units_drying_signature_.clear();

    // Per-unit environment and its indicator.
    for (int i = 0; i < kMaxUnits; ++i) {
        lv_subject_set_int(&unit_temp_[i], 0);
        lv_subject_set_int(&unit_humidity_[i], 0);
        lv_subject_set_int(&unit_absent_[i], 0);
        lv_subject_set_int(&unit_disconnected_[i], 0);
        lv_subject_set_int(&unit_logo_color_[i], 0);
        lv_subject_set_string(&env_ind_temp_text_[i], "");
        lv_subject_set_string(&env_ind_humidity_text_[i], "");
        lv_subject_set_int(&env_ind_humidity_status_[i], 0);
        lv_subject_set_int(&env_ind_humidity_visible_[i], 0);
        lv_subject_set_int(&env_ind_visible_[i], 0);
        lv_subject_set_int(&env_ind_drying_active_[i], 0);
        lv_subject_set_string(&env_ind_drying_text_[i], "");
    }
    mirror_detail_env_subjects({});

    // Lanes, the loaded card, dryer, clog meter and endless spool, through the same
    // empty-state paths the sync uses.
    clear_unused_slot_subjects(0);
    bump_slots_version();
    lv_subject_set_int(&tool_map_version_, lv_subject_get_int(&tool_map_version_) + 1);
    set_current_loaded_defaults(true);
    sync_dryer_from_backend();
    sync_clog_meter_from_info(AmsSystemInfo{});
    sync_endless_spool_from_backend(nullptr, 0);

    // After the syncs above, which run update_fault_cause() on the empty
    // system: the next backend's first update sees the pause for the first time.
    stop_reason_before_op_.reset();
    pause_seen_ = false;
    action_held_ = false;
}

bool AmsState::any_bypass_active() const {
    assert_main_thread();
    for (const auto& backend : registry_.backends()) {
        if (backend && backend->is_bypass_active()) {
            return true;
        }
    }
    return false;
}

bool AmsState::any_operation_running_here() const {
    assert_main_thread();
    for (const auto& backend : registry_.backends()) {
        const IStepOperation* const steps = backend ? backend->as<IStepOperation>() : nullptr;
        if (steps && steps->running_step_operation().has_value()) {
            return true;
        }
    }
    return false;
}

bool AmsState::active_spool_describes_bypass() const {
    assert_main_thread();
    return get_backend() == nullptr || any_bypass_active();
}

AmsBackend* AmsState::get_backend() const {
    return registry_.get(0);
}

bool AmsState::lane_seated() const {
    const AmsBackend* backend = get_backend();
    if (!backend || backend->is_bypass_active()) {
        return false;
    }
    return backend->get_system_info().current_slot >= 0 && backend->is_filament_loaded();
}

int AmsState::lane_holding_spool(const LinkedSpool& link, int except) const {
    const AmsBackend* backend = get_backend();
    if (backend == nullptr || !link.any()) {
        return -1;
    }
    const LinkedSpool wanted = spool_link_of(link);
    const AmsSystemInfo info = backend->get_system_info();
    for (int i = 0; i < info.total_slots; ++i) {
        const SlotInfo* lane = info.get_slot_global(i);
        if (i != except && lane != nullptr && spool_link_of(*lane) == wanted) {
            return i;
        }
    }
    return -1;
}

bool AmsState::is_available() const {
    assert_main_thread();
    const auto primary = system_info();
    return primary && primary->presents_filament_system();
}

bool AmsState::filament_hardware_absent() const {
    assert_main_thread();
    const auto primary = system_info();
    return primary && primary->external_spool_only;
}

void AmsState::set_moonraker_api(IMoonrakerAPI* api) {
    assert_main_thread();
    api_ = api;
    last_synced_spoolman_id_ = 0; // Reset tracking on API change
    set_spool_tag_pairings(helix::ams::make_spool_tag_pairings(api));
    restart_bypass_reads();
    spdlog::debug("[AMS State] Moonraker API {} for Spoolman integration", api ? "set" : "cleared");
}

void AmsState::set_gcode_response_callback(std::function<void(const std::string&)> callback) {
    registry_.set_gcode_response_callback(std::move(callback));
}

void AmsState::sync_from_backend() {
    assert_main_thread();

    auto* backend = get_backend();
    if (!backend) {
        return;
    }

    const auto snapshot = read_system_info();
    const AmsSystemInfo& info = *snapshot;

    registry_.ensure_sinks(0, info.total_slots);
    sync_system_subjects(info);
    sync_tool_topology(backend, info);
    sync_shared_heater(backend, info);
    sync_lane_records_ready();
    sync_filament_runout(info);
    sync_bypass(backend, info);
    sync_unclaimed_toolhead(backend, info);
    sync_feeder(backend);
#if HELIX_HAS_PATH_SENSORS
    sync_path_sensors(backend, info);
#endif
    const bool presented = info.presents_filament_system();
    lv_subject_set_int(&ams_slot_count_, presented ? info.total_slots : 0);
    warn_if_slots_exceed_subjects(info.total_slots);
    // The overlay's Quick Actions, status line and bypass rows (the force-bypass
    // row covers firmware that reports none) apply to every backend that
    // presents a system, so that is the whole condition.
    lv_subject_set_int(&ams_has_device_ops_, presented ? 1 : 0);

    // Update tool change progress raw data (text formatting in UI layer)
    if (info.number_of_toolchanges > 0) {
        lv_subject_set_int(&toolchange_visible_, 1);
    } else {
        lv_subject_set_int(&toolchange_visible_, 0);
    }
    lv_subject_set_int(&ams_current_toolchange_, info.current_toolchange);
    lv_subject_set_int(&ams_number_of_toolchanges_, info.number_of_toolchanges);

    // Cache the backend-supplied operation_detail so the print-state observer
    // can recompute the displayed string later without re-querying the backend.
    last_operation_detail_ = info.operation_detail;
    last_unit_refused_ = !unit_link_refusal(*backend).success();
    last_selector_homed_ = info.selector_homed;
    last_bowden_travel_ = info.bowden_travel;
    recompute_action_detail();

    int new_topology = static_cast<int>(backend->get_topology());
    lv_subject_set_int(&path_topology_, new_topology);
    int new_filament_seg = static_cast<int>(backend->get_filament_segment());
    lv_subject_set_int(&path_filament_segment_, new_filament_seg);
    lv_subject_set_int(&path_lane_motion_, path_lane_motion_value(info));
    const IGateSelector* const gates = backend->as<IGateSelector>();
    set_int_if_changed(&path_bowden_progress_, gates ? gates->get_bowden_progress() : -1);

    // Update per-slot subjects, only firing when values actually change
    bool any_slot_changed = false;
    for (int i = 0; i < std::min(info.total_slots, kMaxSlots); ++i) {
        const SlotInfo* slot = info.get_slot_global(i);
        if (slot && write_slot_subjects(*backend, i, *slot)) {
            any_slot_changed = true;
        }
    }
    for (int i = 0; i < info.total_slots; ++i) {
        // An absent box's bays are placeholders that read empty, which is not
        // a removal: the spool in them never left.
        if (const SlotInfo* slot = info.get_slot_global(i); slot && !info.slot_absent(i)) {
            sync_tag_spool_link(*backend, i, *slot);
            sync_firmware_spool_link(*backend, i);
        }
    }

    if (sync_tool_routing(backend, info)) {
        any_slot_changed = true;
    }

    sync_lanes_emptied(backend, info);
    report_dropped_local_links(*backend);

    hand_bypass_record_to_holder();
    run_legacy_spool_import();

    sync_unit_environment(backend, info);

    if (clear_unused_slot_subjects(info.total_slots)) {
        any_slot_changed = true;
    }

    if (any_slot_changed) {
        spdlog::trace("[AmsState] Slot data changed, bumping version");
        bump_slots_version_from_sync();
    }

    sync_dryer_from_backend();

    sync_clog_meter_from_info(info);

    // Sync the filament buffer reading and its traces
    sync_buffer_from_info(info, buffer_clock_ms());

    // Sync "Currently Loaded" display subjects (pass info to avoid re-fetching)
    sync_current_loaded_from_backend(info);

    // Sync the endless-spool status line (backend-neutral; every backend answers
    // the same capability question)
    sync_endless_spool_from_backend(backend, info.total_slots);

    spdlog::trace("[AMS State] Synced from backend - type={}, slots={}, action={}, segment={}",
                  ams_type_to_string(info.type), info.total_slots,
                  ams_action_to_string(info.action),
                  path_segment_to_string(backend->get_filament_segment()));
}

#if HELIX_HAS_AMS_DEVICE_EXTRAS
std::string AmsState::next_load_text(int spool_id, std::string_view material, int64_t expires_at,
                                     int64_t now) {
    if (spool_id <= 0) {
        return {};
    }
    // The material rides in the id's place, so a locale's own "#" stays put.
    const std::string spool =
        material.empty() ? std::to_string(spool_id) : fmt::format("{} {}", spool_id, material);
    if (expires_at <= 0) {
        return fmt::format(fmt::runtime(lv_tr("Next load: #{}")), spool);
    }
    const int64_t left = std::max<int64_t>(0, expires_at - now);
    return fmt::format(fmt::runtime(lv_tr("Next load: #{} ({}:{:02})")), spool, left / 60,
                       left % 60);
}

void AmsState::sync_next_load(const AmsSystemInfo& info) {
    const int spool = info.pending_spool_id > 0 ? info.pending_spool_id : 0;
    next_load_expires_at_ = spool > 0 ? info.pending_spool_expires_at : 0;
    lv_subject_set_int(&ams_next_load_spool_, spool);
    refresh_next_load_text();
    if (next_load_expires_at_ > 0 && !next_load_tick_ && lv_is_initialized()) {
        next_load_tick_.reset(lv_timer_create(
            [](lv_timer_t*) { AmsState::instance().refresh_next_load_text(); }, 1000, nullptr));
    } else if (next_load_expires_at_ <= 0) {
        next_load_tick_.reset();
    }
}

void AmsState::refresh_next_load_text() {
    // Only what Spoolman already told us: naming the spool never costs a fetch.
    const int spool_id = lv_subject_get_int(&ams_next_load_spool_);
    const std::optional<helix::SpoolIdentity> identity = SpoolmanManager::find_identity(spool_id);
    const auto now = static_cast<int64_t>(std::time(nullptr));
    const std::string text = next_load_text(
        spool_id, identity ? std::string_view(identity->material) : "", next_load_expires_at_, now);
    if (text != lv_subject_get_string(&ams_next_load_text_)) {
        lv_subject_set_string(&ams_next_load_text_, text.c_str());
    }
    const std::string short_text = next_load_text(spool_id, "", next_load_expires_at_, now);
    if (short_text != lv_subject_get_string(&ams_next_load_text_short_)) {
        lv_subject_set_string(&ams_next_load_text_short_, short_text.c_str());
    }
}
#endif // HELIX_HAS_AMS_DEVICE_EXTRAS

void AmsState::sync_system_subjects(const AmsSystemInfo& info) {
    // A backend presenting no filament system publishes the type of none, so
    // every surface keyed on the type reads the printer as single-spool. Its
    // action and loaded state below still flow: the filament panel's Load and
    // Unload run through it and follow their progress there.
    const AmsType presented = info.presents_filament_system() ? info.type : AmsType::NONE;
    int new_type = static_cast<int>(presented);
    lv_subject_set_int(&ams_type_, new_type);
#if HELIX_HAS_AMS_DEVICE_EXTRAS
    sync_next_load(info);
#endif
    // Published from the predicate, not the enum value, so a new tool-changer
    // type is picked up by XML without touching a binding.
    int new_tool_changer = is_tool_changer(presented) ? 1 : 0;
    // Lanes count in the system's own numbering until the user picks one.
    SettingsManager::instance().set_lane_numbering_default(
        info.lanes_count_from_zero.value_or(ams_type_traits(presented).lanes_count_from_zero));
    lv_subject_set_int(&ams_is_tool_changer_, new_tool_changer);
    int new_filament_system = is_filament_system(presented) ? 1 : 0;
    lv_subject_set_int(&ams_is_filament_system_, new_filament_system);
    int new_action = static_cast<int>(info.action);
    if (optimistic_action_until_) {
        if (info.action != AmsAction::IDLE ||
            std::chrono::steady_clock::now() >= *optimistic_action_until_) {
            optimistic_action_until_.reset();
        } else {
            new_action = lv_subject_get_int(&ams_action_);
        }
    }
    // One-shot runout grace. An unload ends with the filament deliberately
    // dragged off the toolhead sensor, and that empty reading is the operation
    // working, not a runout — but is_filament_operation_active() only covers
    // the window while the action is still running. On a K2 Plus
    // the sensor clears about ten seconds after the script completes, after the
    // guard has closed, so the idle runout modal would fire on a deliberate
    // unload.
    //
    // Tracked across the whole operation rather than off an UNLOADING -> IDLE
    // edge, because apply_synthesized_action_locked() overwrites the action
    // with a sub-phase as physical signals arrive: that K2 unload actually
    // ended CUTTING -> IDLE, which such an edge would have missed entirely.
    runout_grace_.on_action(static_cast<AmsAction>(lv_subject_get_int(&ams_action_)),
                            static_cast<AmsAction>(new_action));
    if (lv_subject_get_int(&ams_action_) != new_action) {
        spdlog::debug("[AmsState] sync_from_backend: action changed to {} ({})", new_action,
                      ams_action_to_string(static_cast<AmsAction>(new_action)));
        publish_action(static_cast<AmsAction>(new_action));
    }
    // The step list moves before the index into it, so a bar built from the old
    // list is rebuilt and then told the new index.
    if (lv_subject_get_int(&ams_operation_steps_revision_) != info.operation_steps_revision) {
        lv_subject_set_int(&ams_operation_steps_revision_, info.operation_steps_revision);
    }
    // Granular firmware sub-phase (Snapmaker U1: Home/Select/Heat/Move). Most
    // backends leave operation_phase at -1, so this is a no-op for them.
    if (lv_subject_get_int(&ams_operation_phase_) != info.operation_phase) {
        spdlog::debug("[AmsState] sync_from_backend: operation_phase changed to {}",
                      info.operation_phase);
        lv_subject_set_int(&ams_operation_phase_, info.operation_phase);
    }
    // Indeterminate "Working…" busy flag (AD5X IFS row 14; other backends leave
    // it 0). Drives the sidebar's frozen-temp -> spinner swap on the live Heat
    // step. In lockstep with operation_phase above.
    int new_indet = info.operation_indeterminate ? 1 : 0;
    if (lv_subject_get_int(&ams_operation_indeterminate_) != new_indet) {
        spdlog::debug("[AmsState] sync_from_backend: operation_indeterminate changed to {}",
                      new_indet);
        lv_subject_set_int(&ams_operation_indeterminate_, new_indet);
    }

    // The system's name picks the logo: the backend's type_name, else its type string.
    std::string sys_name;
    if (presented == AmsType::NONE) {
        // No system shown, so no name or logo for one.
    } else if (!info.type_name.empty()) {
        sys_name = info.type_name;
    } else {
        sys_name = ams_type_to_string(info.type);
    }
    // The header names the unit when the system is one unit with a display name (one
    // the user or the firmware gave it), as the multi-unit overview's unit view does;
    // otherwise the system. The system's name passes through lv_tr(): a product name
    // is not a catalog key and comes back unchanged, a generic one ("Tool Changer") is
    // translated. A unit's name is shown as given.
    const std::string header_name =
        !sys_name.empty() && info.units.size() == 1 && !info.units[0].display_name.empty()
            ? helix::ui::unit_display_name(info.units[0], 0)
            : std::string(lv_tr(sys_name.c_str()));
    const std::string shown_name(
        helix::text_io::utf8_prefix(header_name, sizeof(system_name_buf_) - 1));
    if (strcmp(lv_subject_get_string(&ams_system_name_), shown_name.c_str()) != 0) {
        lv_subject_set_string(&ams_system_name_, shown_name.c_str());
    }

    // Set system logo path for declarative image binding (pointer subject for bind_src)
    const LogoArt logo_art = get_logo(sys_name);
    const char* new_logo = logo_art.path ? logo_art.path : "";
    if (strcmp(system_logo_buf_, new_logo) != 0) {
        strncpy(system_logo_buf_, new_logo, sizeof(system_logo_buf_) - 1);
        system_logo_buf_[sizeof(system_logo_buf_) - 1] = '\0';
        lv_subject_set_pointer(&ams_system_logo_, system_logo_buf_);
    }
    set_int_if_changed(&ams_system_has_logo_, system_logo_buf_[0] ? 1 : 0);
    set_int_if_changed(&ams_system_logo_color_, logo_art.color ? 1 : 0);
    if (lv_subject_get_int(&current_slot_) != info.current_slot) {
        spdlog::debug("[AmsState] current_slot changed: {} → {}",
                      lv_subject_get_int(&current_slot_), info.current_slot);
        lv_subject_set_int(&current_slot_, info.current_slot);
    }
    lv_subject_set_int(&ams_current_tool_, info.current_tool);
    publish_pending_target(info, info.pending_target_slot, info.pending_target_tool);
}

void AmsState::publish_pending_target(const AmsSystemInfo& info, int slot, int tool) {
    lv_subject_set_int(&pending_target_slot_, slot);
    const SlotInfo* next = slot >= 0 ? info.get_slot_global(slot) : nullptr;
    if (tool < 0 && next) {
        tool = next->mapped_tool;
    }
    // A lane no tool maps to (ACE, OpenAMS) has nothing to name: the line hides.
    const std::string label = next && tool >= 0 ? helix::ui::tool_label(tool) : std::string();
    if (label != lv_subject_get_string(&toolchange_next_text_)) {
        lv_subject_set_string(&toolchange_next_text_, label.c_str());
    }
    set_int_if_changed(&toolchange_next_color_,
                       static_cast<int>(next ? next->color_rgb : kNoFilamentPaint));
    set_int_if_changed(&toolchange_next_shown_, label.empty() ? 0 : 1);
}

std::string AmsState::nozzle_heat_blocked_reason() const {
    assert_main_thread();
    const AmsBackend* backend = get_backend();
    return backend ? backend->nozzle_heat_blocked_reason() : std::string();
}

std::optional<std::string> AmsState::nozzle_target_gcode(const std::string& heater,
                                                         double celsius) const {
    assert_main_thread();
    const AmsBackend* backend = get_backend();
    const auto* command = backend ? backend->as<INozzleHeatCommand>() : nullptr;
    return command ? command->nozzle_target_gcode(heater, celsius) : std::nullopt;
}

void AmsState::sync_lane_records_ready() {
    if (!initialized_) {
        return;
    }
    const int ready = lane_records_ready() ? 1 : 0;
    if (lv_subject_get_int(&ams_lane_records_ready_) != ready) {
        lv_subject_set_int(&ams_lane_records_ready_, ready);
    }
}

bool AmsState::lane_records_ready() const {
    if (connection_lost_) {
        return false;
    }
    if (const AmsBackend* backend = get_backend(); backend && !backend->lane_records_ready()) {
        return false;
    }
    // With no backend holding it, the bypass record is ours to read first.
    return bypass_record_holder() != nullptr || bypass_store_ == nullptr || bypass_store_read_;
}

void AmsState::sync_shared_heater(AmsBackend* backend, const AmsSystemInfo& info) {
    const bool blocked = backend && !backend->nozzle_heat_blocked_reason().empty();
    if (lv_subject_get_int(&ams_nozzle_heat_blocked_) != (blocked ? 1 : 0)) {
        lv_subject_set_int(&ams_nozzle_heat_blocked_, blocked ? 1 : 0);
    }
    const int can_cancel = backend && backend->can_cancel_operation() ? 1 : 0;
    if (lv_subject_get_int(&ams_can_cancel_) != can_cancel) {
        lv_subject_set_int(&ams_can_cancel_, can_cancel);
    }
    const int hidden_operation = info.hidden_operation ? 1 : 0;
    if (lv_subject_get_int(&ams_hidden_operation_) != hidden_operation) {
        lv_subject_set_int(&ams_hidden_operation_, hidden_operation);
    }
    if (!backend || !backend->heads_share_heater()) {
        shared_heater_tool_ = -2;
        return;
    }
    // The swap preheat latch keeps the last material's temperature to purge it
    // from the same melt zone. A different mounted nozzle is a different melt
    // zone, so the previous tool's temperature has nothing left to purge.
    if (shared_heater_tool_ != -2 && info.current_tool != shared_heater_tool_) {
        get_printer_state().temperature_state().clear_load_latch();
    }
    shared_heater_tool_ = info.current_tool;
}

void AmsState::sync_tool_topology(AmsBackend* backend, const AmsSystemInfo& info) {
    // Push tool topology to ToolState when the active backend multiplexes tools.
    // Otherwise leave ToolState in its extruder-enumerated state.
    auto& tool_state = helix::ToolState::instance();
    if (auto topo = helix::build_ams_topology(backend, info)) {
        tool_state.clear_backend_active_tool();
        tool_state.set_ams_topology(*topo);
        return;
    }
    if (tool_state.ams_topology_active()) {
        // Backend stopped multiplexing (e.g., AMS removed). Drop the override
        // so callers can rebuild tools_ from extruders.
        tool_state.clear_ams_topology();
    }
    // With no table the extruder enumeration stands, but a carriage that can
    // be empty still needs the backend to say which head is mounted: the
    // status frame names the last head used.
    if (backend && backend->carriage_can_be_empty()) {
        tool_state.set_backend_active_tool(backend->get_current_tool());
    } else {
        tool_state.clear_backend_active_tool();
    }
}

void AmsState::sync_filament_runout(const AmsSystemInfo& info) {
    const bool was_loaded = lv_subject_get_int(&filament_loaded_) != 0;
    int new_loaded = info.filament_loaded ? 1 : 0;
    lv_subject_set_int(&filament_loaded_, new_loaded);

    // The runout indicator needs an EDGE, not a level, plus a paused print.
    //
    // `AmsSystemInfo::filament_runout` is a sticky latch on the CFS: it mirrors
    // `box.filament_useup`, which BoxAction::send_data sets when the box reports
    // the spool used up and which ONLY BoxAction::extruder_extrude clears, on a
    // successful extrude. It is not print-scoped and nothing resets it when a job
    // ends. A live K2 Plus read `filament_useup: 1` at `print_stats.state:
    // standby`. Level-and-paused therefore lights the warning icon on ANY unrelated
    // pause afterwards — a user pause, an M600, a CFS fault pausing via
    // BoxError.handle_event — for a runout that may have been days earlier.
    //
    // Requiring a false->true transition witnessed while the job was PRINTING or
    // PAUSED avoids that without needing per-backend knowledge, and is correct for
    // AD5X IFS too: its detector only ever raises the flag while paused, which is
    // one of the two states that arm the edge here. The cost is the same one
    // AmsBackendAd5xIfs::evaluate_runout_locked() already accepts deliberately —
    // a printer that boots into a job already paused on a runout reports nothing,
    // because we witnessed no transition.
    // RAW_PRINT_STATE_OK: the edge must be witnessed while the printer is
    // actually running the job. Arming it during Preparing would light the
    // warning for a latch raised before any material moved.
    const PrintJobState job_state = get_printer_state().print_state().get_print_job_state();
    const bool paused = job_state == PrintJobState::PAUSED;
    const bool job_running = paused || job_state == PrintJobState::PRINTING;

    if (!runout_level_seeded_) {
        // Seed only; a flag that was already set before we started watching
        // describes no transition of ours.
        prev_backend_runout_ = info.filament_runout;
        runout_level_seeded_ = true;
    } else if (info.filament_runout && !prev_backend_runout_) {
        runout_edge_armed_ = job_running;
    } else if (!info.filament_runout) {
        // Backend withdrew the flag: the fault is over regardless of print state.
        runout_edge_armed_ = false;
    }
    prev_backend_runout_ = info.filament_runout;

    // End of episode. Two ways out, and neither can be simplified to "not
    // paused": the arm is normally made while PRINTING, one status frame before
    // the firmware's pause lands, so disarming on !paused would throw away every
    // real runout before it could be shown.
    //   - the job stopped running at all (STANDBY / COMPLETE / CANCELLED)
    //   - the job left PAUSED, i.e. the user resumed or cancelled
    // The second is what the sticky latch makes necessary: on the CFS the level
    // can stay true forever, so leaving PAUSED is the only evidence that the
    // runout was dealt with.
    if (!job_running || (runout_prev_paused_ && !paused)) {
        runout_edge_armed_ = false;
    }
    runout_prev_paused_ = paused;

    int new_runout = (runout_edge_armed_ && info.filament_runout && paused) ? 1 : 0;
    if (lv_subject_get_int(&filament_runout_) != new_runout) {
        spdlog::debug("[AmsState] filament runout indicator -> {} (level={}, armed={}, paused={})",
                      new_runout, info.filament_runout, runout_edge_armed_, paused);
        lv_subject_set_int(&filament_runout_, new_runout);
    }
    // Filament back at the toolhead retires the grace: it was armed for the
    // removal this unload caused, and anything after a reload is a new event.
    // Only the arrival counts: an unload can end before the sensor empties.
    if (info.filament_loaded && !was_loaded) {
        runout_grace_.on_filament_loaded();
    }
}

void AmsState::sync_feeder(AmsBackend* backend) {
    const IFeederControl* const feeder = backend->as<IFeederControl>();
    const int open = feeder && feeder->supports_feeder_control() && feeder->feeder_open() ? 1 : 0;
    if (lv_subject_get_int(&ams_feeder_open_) != open) {
        spdlog::debug("[AmsState] feeder open -> {}", open);
        lv_subject_set_int(&ams_feeder_open_, open);
    }
}

void AmsState::sync_bypass(AmsBackend* backend, const AmsSystemInfo& info) {
    // The one bypass truth: the backend's own is_bypass_active(), the same
    // predicate BypassToggleController branches on when the user taps, so the
    // switch and the action it takes read one value.
    const int new_bypass = backend->is_bypass_active() ? 1 : 0;
    if (lv_subject_get_int(&bypass_active_) != new_bypass) {
        spdlog::debug("[AmsState] bypass -> {}", new_bypass);
        lv_subject_set_int(&bypass_active_, new_bypass);
    }

    // Engaging bypass changes nothing about any slot, so the per-slot delta scan
    // in sync_slots_from_backend() never bumps slots_version. The pre-print
    // filament check keys on bypass (PreflightValidator) and slots_version is its
    // ONLY refresh trigger, so without this the cached result goes stale: engage
    // bypass while a file's detail view is already open and the false
    // empty-slot block still fires on Print.
    //
    // Tracked off any_bypass_active() rather than the bypass_active_ subject
    // above, although both read is_bypass_active(): the subject reports
    // backend 0 only, while this walks every backend, and the pre-print check
    // it refreshes is whole-printer.
    const bool bypass_now = any_bypass_active();
    if (bypass_now != last_bypass_active_) {
        last_bypass_active_ = bypass_now;
        spdlog::debug("[AmsState] Bypass -> {}, bumping slots_version for the pre-print check",
                      bypass_now);
        bump_slots_version_from_sync();
        // Notification only — the bypass⇄sensor policy (arm/restore runout
        // sensors at the firmware level) lives entirely in
        // FilamentSensorManager, the sensor abstraction layer.
        FilamentSensorManager::instance().on_bypass_active_changed(bypass_now);
    }
    // With no system presented the external spool is the only path, so there
    // is no bypass to switch to, forced or not.
    int new_supports_bypass =
        info.presents_filament_system() && helix::bypass_available_for(info) ? 1 : 0;
    lv_subject_set_int(&supports_bypass_, new_supports_bypass);

    // The external spool subjects follow the bypass record, which a read of
    // the backend's lane records may have just moved.
    auto ext_spool = get_external_spool_info();
    int new_ext_color = ext_spool.has_value() ? static_cast<int>(ext_spool->color_rgb) : 0;
    lv_subject_set_int(&external_spool_color_, new_ext_color);
    lv_subject_set_string(&external_spool_material_,
                          ext_spool.has_value() ? ext_spool->material.c_str() : "");
}

bool AmsState::sync_tool_routing(AmsBackend* backend, const AmsSystemInfo& info) {
    // Detect routing changes and bump tool_map_version_ so the gcode renderer
    // refreshes tool colors.
    //
    // The render resolves colors through the APPLIED routing, so both maps are
    // watched: on a backend that publishes a separate routing table (a tool
    // changer's firmware map), the physical map never moves while the routing
    // does, and watching it alone leaves the preview on the previous print's
    // colors. Either moving repaints.
    const std::vector<int> applied_routing = backend->get_tool_mapping();
    if (info.tool_to_slot_map != last_tool_map_ || applied_routing != last_applied_routing_) {
        last_tool_map_ = info.tool_to_slot_map;
        last_applied_routing_ = applied_routing;
        int v = lv_subject_get_int(&tool_map_version_);
        lv_subject_set_int(&tool_map_version_, v + 1);
        spdlog::debug("[AmsState] tool routing changed, version now {}", v + 1);
        return true;
    }
    return false;
}

namespace {

bool klippy_reads_ready(int klippy_state) {
    // -1: no state seen yet, as before the first connect.
    return klippy_state == -1 || klippy_state == static_cast<int>(KlippyState::READY);
}

} // namespace

void AmsState::set_lane_edit_listener(LaneEditListener listener) {
    assert_main_thread();
    lane_edit_listener_ = std::move(listener);
}

void AmsState::set_tag_move_listener(TagMoveListener listener) {
    assert_main_thread();
    tag_move_listener_ = std::move(listener);
}

void AmsState::report_dropped_local_links(AmsBackend& backend) {
    for (const auto& [slot_index, spool_id] : backend.take_dropped_local_links()) {
        if (!lane_edit_listener_) {
            continue;
        }
        const SlotInfo after = backend.get_slot_info(slot_index);
        SlotInfo before = after;
        set_spool_link(before, LinkedSpool::local(spool_id));
        if (spool_link_of(before) != spool_link_of(after)) {
            lane_edit_listener_(slot_index, before, after, SlotEditOrigin::Automatic);
        }
    }
}

void AmsState::sync_lanes_emptied(AmsBackend* backend, const AmsSystemInfo& info) {
    if (!backend->lane_record_is_only_identity()) {
        lane_presence_seen_.clear();
        drop_lanes_emptying();
        return;
    }
    lane_presence_seen_.resize(static_cast<size_t>(std::max(info.total_slots, 0)));
    ILaneEmptySettle* settle = active_lane_empty_settle(backend);
    const uint32_t settle_ms = settle ? settle->lane_empty_settle_ms() : 0;
    if (!settle) {
        rearm_lanes_emptying();
    } else if (!klippy_reads_ready(last_klippy_state_)) {
        rearm_lanes_emptying();
        return;
    }
    const bool keep = helix::SettingsManager::instance().get_ams_keep_spool_info_on_eject();
    bool armed = false;
    for (int i = 0; i < info.total_slots; ++i) {
        const SlotInfo* slot = info.get_slot_global(i);
        // An absent box's bays read empty without a spool leaving them.
        if (!slot || info.slot_absent(i)) {
            continue;
        }
        const std::optional<bool> present = slot_status_reports_filament(slot->status);
        if (!present) {
            continue;
        }
        auto& seen = lane_presence_seen_[static_cast<size_t>(i)];
        const bool edge = seen == std::optional<bool>(true) && !*present;
        seen = *present;
        if (!settle) {
            if (edge) {
                spdlog::info("[AMS State] lane {} emptied; {} its record's spool", i,
                             keep ? "keeping" : "clearing");
                backend->lane_emptied(i, keep);
            }
            continue;
        }
        const auto pending = std::find(lanes_emptying_.begin(), lanes_emptying_.end(), i);
        if (*present && pending != lanes_emptying_.end()) {
            lanes_emptying_.erase(pending);
            if (settle->lane_holds_another_spool(i)) {
                spdlog::info("[AMS State] lane {} holds another spool inside the settle; {} its "
                             "record's spool",
                             i, keep ? "keeping" : "clearing");
                backend->lane_emptied(i, keep);
            } else {
                // The same spool again: the empty reading was a blink.
                spdlog::info("[AMS State] lane {} reads filament again; its record stays", i);
            }
        } else if (edge && pending == lanes_emptying_.end()) {
            spdlog::info("[AMS State] lane {} reads empty; its record waits {} ms", i, settle_ms);
            lanes_emptying_.push_back(i);
            settle->lane_reads_empty(i);
            settle->remember_lane_spool(i);
            armed = true;
        }
    }
    if (lanes_emptying_.empty()) {
        lanes_emptied_timer_.reset();
        return;
    }
    if (!armed) {
        return;
    }
    // One deadline for every lane waiting: a lane that empties later restarts
    // it for all of them.
    lanes_emptied_timer_.reset();
    if (!lv_is_initialized()) {
        return;
    }
    lv_timer_t* timer = lv_timer_create(
        [](lv_timer_t*) {
            AmsState& self = AmsState::instance();
            self.lanes_emptied_timer_.reset();
            self.finish_lanes_emptied();
        },
        settle_ms, nullptr);
    lv_timer_set_repeat_count(timer, 1);
    lanes_emptied_timer_.reset(timer);
}

void AmsState::finish_lanes_emptied() {
    assert_main_thread();
    if (!klippy_reads_ready(last_klippy_state_)) {
        rearm_lanes_emptying();
        return;
    }
    std::vector<int> lanes;
    lanes.swap(lanes_emptying_);
    lanes_emptied_timer_.reset();
    AmsBackend* backend = get_backend();
    if (lanes.empty() || !backend || !backend->lane_record_is_only_identity()) {
        return;
    }
    const bool keep = helix::SettingsManager::instance().get_ams_keep_spool_info_on_eject();
    const AmsSystemInfo info = backend->get_system_info();
    for (int i : lanes) {
        const SlotInfo* slot = info.get_slot_global(i);
        if (!slot || info.slot_absent(i) ||
            slot_status_reports_filament(slot->status) != std::optional<bool>(false)) {
            // No empty reading to act on: the lane counts as holding filament
            // again, so its next empty reading starts a full settle.
            if (static_cast<size_t>(i) < lane_presence_seen_.size()) {
                lane_presence_seen_[static_cast<size_t>(i)] = true;
            }
            continue;
        }
        spdlog::info("[AMS State] lane {} emptied; {} its record's spool", i,
                     keep ? "keeping" : "clearing");
        backend->lane_emptied(i, keep);
    }
}

void AmsState::drop_lanes_emptying() {
    lanes_emptying_.clear();
    lanes_emptied_timer_.reset();
}

void AmsState::rearm_lanes_emptying() {
    for (int i : lanes_emptying_) {
        if (i >= 0 && static_cast<size_t>(i) < lane_presence_seen_.size()) {
            lane_presence_seen_[static_cast<size_t>(i)] = true;
        }
    }
    drop_lanes_emptying();
}

std::optional<AmsState::ToolLane> AmsState::lane_feeding_tool(int tool) const {
    if (tool < 0) {
        return std::nullopt;
    }
    const auto& tools = ToolState::instance().tools();
    if (tool < static_cast<int>(tools.size())) {
        const ToolInfo& wired = tools[static_cast<size_t>(tool)];
        // backend_index is 0 for a tool the filament system feeds, -1 for direct drive.
        if (wired.backend_index == 0 && wired.backend_slot >= 0) {
            if (AmsBackend* backend = get_backend()) {
                return ToolLane{wired.backend_slot, backend->get_slot_info(wired.backend_slot)};
            }
        }
    }
    return lane_mapped_to_tool(tool);
}

std::optional<AmsState::ToolLane> AmsState::lane_feeding_gcode_tool(int tool_number) const {
    const AmsBackend* backend = get_backend();
    if (backend && backend->owns_tool_mapping_table() && !backend->tool_numbers_name_lanes()) {
        return lane_mapped_to_tool(tool_number);
    }
    return lane_feeding_tool(tool_number);
}

std::optional<AmsState::ToolLane> AmsState::lane_mapped_to_tool(int tool) const {
    AmsBackend* backend = get_backend();
    if (!backend || tool < 0) {
        return std::nullopt;
    }
    const AmsSystemInfo info = backend->get_system_info();
    int slot = -1;
    for (int i = 0; slot < 0 && i < info.total_slots; ++i) {
        const SlotInfo* candidate = info.get_slot_global(i);
        if (candidate && candidate->mapped_tool == tool) {
            slot = i;
        }
    }
    const SlotInfo* fed = slot >= 0 ? info.get_slot_global(slot) : nullptr;
    if (!fed) {
        return std::nullopt;
    }
    return ToolLane{slot, *fed};
}

void AmsState::set_viewed_unit(int unit_index) {
    assert_main_thread("set_viewed_unit");
    // The flag follows the unit's data, which every sync_from_backend() republishes, so
    // naming the unit already viewed leaves it right and costs no read of the system info.
    if (viewed_unit_ == unit_index)
        return;
    viewed_unit_ = unit_index;
    if (auto* backend = get_backend()) {
        const AmsSystemInfo info = backend->get_system_info();
        publish_viewed_unit_disconnected(&info);
    } else {
        publish_viewed_unit_disconnected(nullptr);
    }
}

void AmsState::set_unit_page(int count, int current) {
    assert_main_thread("set_unit_page");
    count = std::max(0, count);
    current = count > 0 ? std::clamp(current, 0, count - 1) : 0;
    // Only a change is published, so a refresh that finds the same page wakes nobody.
    set_int_if_changed(&ams_page_count_, count);
    set_int_if_changed(&ams_page_current_, current);
    set_int_if_changed(&ams_page_has_prev_, current > 0 ? 1 : 0);
    set_int_if_changed(&ams_page_has_next_, current + 1 < count ? 1 : 0);
}

void AmsState::set_unit_page_header(const std::string& name, const char* logo_path,
                                    bool logo_is_color) {
    assert_main_thread("set_unit_page_header");
    if (name != lv_subject_get_string(&ams_page_unit_name_))
        lv_subject_set_string(&ams_page_unit_name_, name.c_str());
    const char* logo = logo_path ? logo_path : "";
    set_int_if_changed(&ams_page_unit_logo_color_, logo_is_color ? 1 : 0);
    if (strcmp(page_unit_logo_buf_, logo) != 0) {
        strncpy(page_unit_logo_buf_, logo, sizeof(page_unit_logo_buf_) - 1);
        page_unit_logo_buf_[sizeof(page_unit_logo_buf_) - 1] = '\0';
        lv_subject_set_pointer(&ams_page_unit_logo_,
                               page_unit_logo_buf_[0] ? page_unit_logo_buf_ : nullptr);
        lv_subject_set_int(&ams_page_has_logo_, page_unit_logo_buf_[0] ? 1 : 0);
    }
}

void AmsState::set_unit_view_active(bool active) {
    assert_main_thread("set_unit_view_active");
    const int value = active ? 1 : 0;
    if (lv_subject_get_int(&ams_unit_view_active_) != value)
        lv_subject_set_int(&ams_unit_view_active_, value);
}

void AmsState::publish_viewed_unit_disconnected(const AmsSystemInfo* info) {
    // Read from the unit's own data, so the flag is right for any unit index.
    bool disconnected = false;
    if (info && viewed_unit_ >= 0) {
        for (const auto& unit : info->units) {
            if (unit.unit_index == viewed_unit_) {
                disconnected = !unit.absent && !unit.connected;
                break;
            }
        }
    }
    lv_subject_set_int(&viewed_unit_disconnected_, disconnected ? 1 : 0);
}

void AmsState::sync_unit_environment(AmsBackend* backend, const AmsSystemInfo& info) {
    // Every present unit offline is the whole system offline; absent
    // placeholders say nothing either way.
    bool any_present = false;
    bool all_disconnected = true;
    for (const auto& unit : info.units) {
        if (!unit.absent) {
            any_present = true;
            all_disconnected = all_disconnected && !unit.connected;
        }
    }
    lv_subject_set_int(&all_units_disconnected_, (any_present && all_disconnected) ? 1 : 0);

    for (const auto& unit : info.units) {
        int idx = unit.unit_index;
        if (idx >= 0 && idx < kMaxUnits) {
            lv_subject_set_int(&unit_absent_[idx], unit.absent ? 1 : 0);
            set_int_if_changed(&unit_logo_color_[idx], get_unit_logo(unit, info).color ? 1 : 0);
            lv_subject_set_int(&unit_disconnected_[idx], (!unit.absent && !unit.connected) ? 1 : 0);
            if (unit.environment.has_value()) {
                int temp_tenths = static_cast<int>(unit.environment->temperature_c * 10.0f);
                int humidity = static_cast<int>(unit.environment->humidity_pct);
                lv_subject_set_int(&unit_temp_[idx], temp_tenths);
                lv_subject_set_int(&unit_humidity_[idx], humidity);
            } else {
                lv_subject_set_int(&unit_temp_[idx], 0);
                lv_subject_set_int(&unit_humidity_[idx], 0);
            }
        }
    }

    for (int i = static_cast<int>(info.units.size()); i < kMaxUnits; ++i) {
        lv_subject_set_int(&unit_temp_[i], 0);
        lv_subject_set_int(&unit_humidity_[i], 0);
        lv_subject_set_int(&unit_absent_[i], 0);
        lv_subject_set_int(&unit_disconnected_[i], 0);
        set_int_if_changed(&unit_logo_color_[i], 0);
    }
    publish_viewed_unit_disconnected(&info);

    // Which dryers run. A unit on another page of the unit view has no subject of its
    // own, so a change in the set bumps one version the view watches.
    std::string drying(info.units.size(), '0');
    for (size_t k = 0; k < info.units.size(); ++k) {
        const DryerInfo dryer = helix::dryer_info(*backend, info.units[k].unit_index);
        if (dryer.supported && dryer.active)
            drying[k] = '1';
    }
    if (drying != units_drying_signature_) {
        units_drying_signature_ = std::move(drying);
        lv_subject_set_int(&ams_units_dryer_version_,
                           lv_subject_get_int(&ams_units_dryer_version_) + 1);
    }

    // Indicator values are computed once per unit (compute_unit_env_indicator) and
    // published to the per-unit subjects below and to the detail mirror.
    std::vector<UnitEnvIndicator> indicators(info.units.size());
    for (size_t k = 0; k < info.units.size(); ++k) {
        indicators[k] = compute_unit_env_indicator(backend, info.units[k]);
        const int idx = info.units[k].unit_index;
        if (idx >= 0 && idx < kMaxUnits)
            publish_unit_env_indicator(idx, indicators[k]);
    }

    for (int i = static_cast<int>(info.units.size()); i < kMaxUnits; ++i) {
        lv_subject_set_int(&env_ind_visible_[i], 0);
        lv_subject_set_int(&env_ind_humidity_visible_[i], 0);
        lv_subject_set_int(&env_ind_drying_active_[i], 0);
    }

    // The detail mirror takes its unit's value whatever that unit's index, so one past
    // the per-unit subject cap shows its own readings.
    UnitEnvIndicator detail;
    for (size_t k = 0; k < info.units.size(); ++k) {
        if (info.units[k].unit_index == detail_env_unit_) {
            detail = indicators[k];
            break;
        }
    }
    mirror_detail_env_subjects(detail);
}

AmsState::UnitEnvIndicator AmsState::compute_unit_env_indicator(AmsBackend* backend,
                                                                const AmsUnit& unit) {
    UnitEnvIndicator out;
    const bool has_env = unit.environment.has_value();
    // No temperature reading is an em-dash: a drying-capable unit's indicator stays
    // tappable, and a unit with only a humidity sensor does not read as 0 degrees.
    out.temp_text =
        has_env && unit.environment->has_temperature()
            ? units::format_display_temp(static_cast<int>(unit.environment->temperature_c))
            : "\xE2\x80\x94";
    char buf[kEnvIndTextBufSize];
    if (has_env) {
        snprintf(buf, sizeof(buf), "%d%%", static_cast<int>(unit.environment->humidity_pct));
        out.humidity_text = buf;
        if (unit.environment->has_humidity)
            out.humidity_x10 =
                std::max(0, static_cast<int>(std::lround(unit.environment->humidity_pct * 10.0f)));

        // Humidity status color from the most restrictive loaded material:
        // 0=ok (green), 1=warn (yellow), 2=danger (red)
        const float humidity_pct = unit.environment->humidity_pct;
        float most_restrictive_good = 999.0f;
        float most_restrictive_warn = 999.0f;
        bool found_any_range = false;
        for (int si = 0; si < unit.slot_count; ++si) {
            SlotInfo slot = backend->get_slot_info(unit.first_slot_global_index + si);
            if (slot.material.empty())
                continue;
            if (const auto range = filament::get_comfort_range(slot.material)) {
                found_any_range = true;
                most_restrictive_good = std::min(most_restrictive_good, range->max_humidity_good);
                most_restrictive_warn = std::min(most_restrictive_warn, range->max_humidity_warn);
            }
        }
        if (found_any_range) {
            if (humidity_pct > most_restrictive_warn)
                out.humidity_status = 2;
            else if (humidity_pct > most_restrictive_good)
                out.humidity_status = 1;
        }
    }

    // Reachable with live environment data OR a supported dryer: a dryer-capable
    // box with no temp/humidity sensor still needs a way to open the drying controls.
    const DryerInfo dryer = helix::dryer_info(*backend, unit.unit_index);
    out.visible = has_env || dryer.supported;
    out.humidity_visible = has_env && unit.environment->has_humidity;

    if (out.visible && dryer.supported && dryer.active) {
        out.drying_active = true;
        // Compact countdown for the small indicator; none for a time left nobody reports.
        const int left = dryer.known_remaining_min();
        if (left >= 0) {
            out.drying_text =
                left >= 60 ? helix::format::hours_minutes(left) : fmt::format("{} min", left);
        }
    }
    return out;
}

namespace {
void set_string_if_changed(lv_subject_t* subject, const std::string& value) {
    if (value != lv_subject_get_string(subject))
        lv_subject_set_string(subject, value.c_str());
}
} // namespace

void AmsState::publish_unit_env_indicator(int idx, const UnitEnvIndicator& e) {
    set_string_if_changed(&env_ind_temp_text_[idx], e.temp_text);
    set_string_if_changed(&env_ind_humidity_text_[idx], e.humidity_text);
    lv_subject_set_int(&env_ind_humidity_[idx], e.humidity_x10);
    lv_subject_set_int(&env_ind_humidity_status_[idx], e.humidity_status);
    lv_subject_set_int(&env_ind_humidity_visible_[idx], e.humidity_visible ? 1 : 0);
    lv_subject_set_int(&env_ind_visible_[idx], e.visible ? 1 : 0);
    lv_subject_set_int(&env_ind_drying_active_[idx], e.drying_active ? 1 : 0);
    if (e.drying_active)
        set_string_if_changed(&env_ind_drying_text_[idx], e.drying_text);
}

void AmsState::warn_if_slots_exceed_subjects(int total_slots) {
    if (total_slots <= kMaxSlots || total_slots == slot_overflow_warned_total_) {
        return;
    }
    slot_overflow_warned_total_ = total_slots;
    spdlog::warn("[AMS State] Backend reports {} slots but per-slot subjects cover {}; "
                 "slots {}-{} show unbound",
                 total_slots, kMaxSlots, kMaxSlots + 1, total_slots);
}

bool AmsState::clear_unused_slot_subjects(int total_slots) {
    bool any_slot_changed = false;
    for (int i = total_slots; i < kMaxSlots; ++i) {
        int default_color = static_cast<int>(kAmsDefaultSlotColor);
        if (lv_subject_get_int(&slot_colors_[i]) != default_color) {
            lv_subject_set_int(&slot_colors_[i], default_color);
            any_slot_changed = true;
        }
        if (lv_subject_get_int(&slot_paints_[i]) != 0) {
            lv_subject_set_int(&slot_paints_[i], 0);
            any_slot_changed = true;
        }
        int default_status = static_cast<int>(SlotStatus::UNKNOWN);
        if (lv_subject_get_int(&slot_statuses_[i]) != default_status) {
            lv_subject_set_int(&slot_statuses_[i], default_status);
            any_slot_changed = true;
        }
        int default_lane_state = static_cast<int>(helix::ui::LaneState::Empty);
        if (lv_subject_get_int(&slot_lane_states_[i]) != default_lane_state) {
            lv_subject_set_int(&slot_lane_states_[i], default_lane_state);
            any_slot_changed = true;
        }
        if (lv_subject_get_int(&slot_has_error_[i]) != 0) {
            lv_subject_set_int(&slot_has_error_[i], 0);
            any_slot_changed = true;
        }
        int default_severity = static_cast<int>(SlotError::Severity::INFO);
        if (lv_subject_get_int(&slot_error_severity_[i]) != default_severity) {
            lv_subject_set_int(&slot_error_severity_[i], default_severity);
            any_slot_changed = true;
        }
        if (strcmp(lv_subject_get_string(&slot_remaining_[i]), "") != 0) {
            lv_subject_set_string(&slot_remaining_[i], "");
        }
        const int idle = static_cast<int>(helix::printer::ZoneDryingState::Idle);
        if (lv_subject_get_int(&slot_drying_[i]) != idle) {
            lv_subject_set_int(&slot_drying_[i], idle);
        }
        slot_tool_keys_[i].clear();
        // Clear material for unused slots — bump so the label clears (#1065)
        if (strcmp(lv_subject_get_string(&slot_materials_[i]), "") != 0) {
            lv_subject_set_string(&slot_materials_[i], "");
            any_slot_changed = true;
        }
        if (strcmp(lv_subject_get_string(&slot_names_[i]), "") != 0) {
            lv_subject_set_string(&slot_names_[i], "");
            any_slot_changed = true;
        }
        // Reset per-slot LIVE state subjects for unused slots
        if (lv_subject_get_int(&slot_segments_[i]) != static_cast<int>(PathSegment::NONE)) {
            lv_subject_set_int(&slot_segments_[i], static_cast<int>(PathSegment::NONE));
            any_slot_changed = true;
        }
        if (lv_subject_get_int(&slot_toolhead_present_[i]) != 0) {
            lv_subject_set_int(&slot_toolhead_present_[i], 0);
            any_slot_changed = true;
        }
        if (lv_subject_get_int(&slot_active_loaded_[i]) != 0) {
            lv_subject_set_int(&slot_active_loaded_[i], 0);
            any_slot_changed = true;
        }
    }
    return any_slot_changed;
}

bool AmsState::write_slot_name(lv_subject_t* subject, size_t buf_size, const SlotInfo& slot) {
    const auto identity = SpoolmanManager::find_identity(slot.spoolman_id);
    const std::string name = helix::slot_card_name(slot, identity ? &*identity : nullptr);
    // buf_size - 1 leaves room for the NUL; cutting here keeps a long name on a
    // codepoint boundary instead of letting the copy split one.
    const std::string bounded(helix::text_io::utf8_prefix(name, buf_size - 1));
    if (strcmp(lv_subject_get_string(subject), bounded.c_str()) == 0) {
        return false;
    }
    lv_subject_set_string(subject, bounded.c_str());
    return true;
}

void AmsState::refresh_slot_names() {
    assert_main_thread();
    bool changed = false;
    if (auto* backend = get_backend()) {
        const AmsSystemInfo info = backend->get_system_info();
        for (int i = 0; i < std::min(info.total_slots, kMaxSlots); ++i) {
            const SlotInfo* slot = info.get_slot_global(i);
            if (slot && write_slot_name(&slot_names_[i], sizeof(slot_names_buf_[i]), *slot)) {
                changed = true;
            }
        }
    }
    if (changed) {
        spdlog::debug("[AmsState] Slot names re-derived from new Spoolman identity");
    }
}

bool AmsState::write_slot_subjects(AmsBackend& backend, int slot_index, const SlotInfo& slot) {
    if (slot_index < 0 || slot_index >= kMaxSlots) {
        return false;
    }
    bool changed = false;

    int new_color = static_cast<int>(slot.color_rgb);
    if (lv_subject_get_int(&slot_colors_[slot_index]) != new_color) {
        lv_subject_set_int(&slot_colors_[slot_index], new_color);
        changed = true;
    }
    int new_status = static_cast<int>(slot.status);
    if (lv_subject_get_int(&slot_statuses_[slot_index]) != new_status) {
        lv_subject_set_int(&slot_statuses_[slot_index], new_status);
        changed = true;
    }

    // Lane presentation classification (Present, Ghosted, Empty): the input
    // every lane rendering surface binds to.
    int new_lane_state = static_cast<int>(helix::ui::classify_lane(slot));
    if (lv_subject_get_int(&slot_lane_states_[slot_index]) != new_lane_state) {
        lv_subject_set_int(&slot_lane_states_[slot_index], new_lane_state);
        changed = true;
    }

    // Error flag and severity for the lane's status line.
    bool new_has_error = false;
    int new_severity = static_cast<int>(SlotError::Severity::INFO);
    slot_error_state(slot, new_has_error, new_severity);
    if (lv_subject_get_int(&slot_has_error_[slot_index]) != (new_has_error ? 1 : 0)) {
        lv_subject_set_int(&slot_has_error_[slot_index], new_has_error ? 1 : 0);
        changed = true;
    }
    if (lv_subject_get_int(&slot_error_severity_[slot_index]) != new_severity) {
        lv_subject_set_int(&slot_error_severity_[slot_index], new_severity);
        changed = true;
    }

    // Fill percent in the canonical display_fill_pct() encoding. The ams_slot
    // widget observes this, so spool fill renders from state on every panel.
    int new_fill = slot.display_fill_pct();
    if (lv_subject_get_int(&slot_fills_[slot_index]) != new_fill) {
        lv_subject_set_int(&slot_fills_[slot_index], new_fill);
        changed = true;
    }

    // Multi-colour list and finish: a swatch beside the colour repaints on it.
    const int new_paint = slot.paint_key();
    if (lv_subject_get_int(&slot_paints_[slot_index]) != new_paint) {
        lv_subject_set_int(&slot_paints_[slot_index], new_paint);
        changed = true;
    }

    // What is left on the spool, for the line under the slot's material.
    const std::string remaining = slot.remaining_lane_text();
    if (strcmp(lv_subject_get_string(&slot_remaining_[slot_index]), remaining.c_str()) != 0) {
        // The first line in a unit, or its last gone, lays the unit's labels out again.
        if (remaining.empty() || lv_subject_get_string(&slot_remaining_[slot_index])[0] == '\0') {
            changed = true;
        }
        lv_subject_set_string(&slot_remaining_[slot_index], remaining.c_str());
    }

    // The lane's part in a drying cycle, for the drying badge on its slot.
    const int new_drying = static_cast<int>(slot.drying_state);
    if (lv_subject_get_int(&slot_drying_[slot_index]) != new_drying) {
        lv_subject_set_int(&slot_drying_[slot_index], new_drying);
    }

    // Material type. The ams_slot widget binds this subject directly (its
    // material observer repaints the label), but container-level consumers
    // re-read material through refresh_slots() keyed on slots_version, so a
    // material delta still bumps the version (#1065).
    if (strcmp(lv_subject_get_string(&slot_materials_[slot_index]), slot.material.c_str()) != 0) {
        lv_subject_set_string(&slot_materials_[slot_index], slot.material.c_str());
        changed = true;
    }
    // The tools the lane feeds: the slot's badge reads them.
    std::vector<int> tool_key{slot.mapped_tool};
    tool_key.insert(tool_key.end(), slot.lane_tools.begin(), slot.lane_tools.end());
    if (slot_tool_keys_[slot_index] != tool_key) {
        slot_tool_keys_[slot_index] = std::move(tool_key);
        changed = true;
    }
    // The name the card shows above the material. A different spool of the
    // same material changes only this.
    if (write_slot_name(&slot_names_[slot_index], sizeof(slot_names_buf_[slot_index]), slot)) {
        changed = true;
    }

    // Per-slot LIVE state: path segment, toolhead-present, active-loaded. Read
    // from the backend accessors so the panel observes real-time sensor changes
    // (path redraw and active-lane highlight).
    int new_segment = static_cast<int>(backend.get_slot_filament_segment(slot_index));
    if (lv_subject_get_int(&slot_segments_[slot_index]) != new_segment) {
        lv_subject_set_int(&slot_segments_[slot_index], new_segment);
        changed = true;
    }
    int new_toolhead = backend.slot_has_filament_at_toolhead(slot_index) ? 1 : 0;
    if (lv_subject_get_int(&slot_toolhead_present_[slot_index]) != new_toolhead) {
        lv_subject_set_int(&slot_toolhead_present_[slot_index], new_toolhead);
        changed = true;
    }
    int new_active = backend.slot_is_actively_loaded(slot_index) ? 1 : 0;
    if (lv_subject_get_int(&slot_active_loaded_[slot_index]) != new_active) {
        lv_subject_set_int(&slot_active_loaded_[slot_index], new_active);
        changed = true;
    }

    return changed;
}

void AmsState::update_slot(int slot_index) {
    assert_main_thread();

    auto* backend = get_backend();
    if (!backend || slot_index < 0) {
        return;
    }

    // A slot past kMaxSlots has no subjects of its own, but it can still be
    // the loaded one and still map to a tool.
    SlotInfo slot = backend->get_slot_info(slot_index);
    if (slot.slot_index >= 0) {
        if (write_slot_subjects(*backend, slot_index, slot)) {
            bump_slots_version();
        }

        // "Currently Loaded" shows the loaded slot's colour, label and weight,
        // and nothing but a full sync re-reads them.
        if (backend->is_filament_loaded() && backend->get_current_slot() == slot_index) {
            sync_current_loaded_from_backend();
        }

        if (const auto info = read_system_info(); info && !info->slot_absent(slot_index)) {
            sync_tag_spool_link(*backend, slot_index, slot);
            sync_firmware_spool_link(*backend, slot_index);
        }

        spdlog::trace("[AMS State] Updated slot {} - color=0x{:06X}, status={}", slot_index,
                      slot.color_rgb, slot_status_to_string(slot.status));
    }
}

void AmsState::on_backend_event(const std::string& event, const std::string& data) {
    spdlog::trace("[AMS State] Received event '{}' data='{}'", event, data);

    // The backend's data has moved; readers between here and the queued sync
    // read it again rather than serve the reading from before the event.
    invalidate_system_info();

    auto queue_sync = [](bool full_sync, int slot_index, bool ends_operation = false) {
        helix::ui::queue_update("AmsState::on_backend_event",
                                [full_sync, slot_index, ends_operation]() {
                                    // Skip if shutdown is in progress - AmsState singleton may be
                                    // destroyed
                                    if (ams_state_detail::shutting_down()) {
                                        return;
                                    }

                                    if (ends_operation) {
                                        AmsState::instance().release_optimistic_action();
                                    }

                                    if (full_sync) {
                                        AmsState::instance().sync_from_backend();
                                    } else {
                                        AmsState::instance().update_slot(slot_index);
                                    }

                                    // Wake anything watching for backend data to land. Bumped AFTER
                                    // the sync so an observer that re-reads backend state sees the
                                    // synced values, not the previous ones. Main thread already (we
                                    // are inside the queue_update body), so the subject write is
                                    // safe.
                                    AmsState::instance().bump_data_revision();
                                });
    };

    if (event == AmsBackend::EVENT_STATE_CHANGED) {
        queue_sync(true, -1);
    } else if (event == AmsBackend::kEventSlotChanged) {
        // Parse slot index from data. Fall back to a full sync for ANY case
        // where we can't parse a specific slot — empty data OR non-numeric.
        // Dropping the event silently would leave the UI stale whenever a
        // backend forgot to pass slot_index.
        if (data.empty()) {
            queue_sync(true, -1);
        } else {
            const auto slot_index = helix::text_io::parse_leading<int>(data);
            if (slot_index) {
                queue_sync(false, *slot_index);
            } else {
                queue_sync(true, -1);
            }
        }
    } else if (event == AmsBackend::kEventLoadComplete ||
               event == AmsBackend::kEventUnloadComplete) {
        // The operation is over, so an optimistic action held over the
        // backend's silence ends with it; a busy action the backend still
        // reports keeps the display until its own last frame.
        queue_sync(true, -1, /*ends_operation=*/true);
    } else if (event == AmsBackend::kEventToolChanged) {
        queue_sync(true, -1);
    } else if (event == AmsBackend::kEventError) {
        // Error occurred, sync to get error state. An error ends the operation,
        // so an optimistic action held over the backend's silence ends with it.
        queue_sync(true, -1, /*ends_operation=*/true);
        spdlog::warn("[AMS State] Backend error - {}", data);
    } else if (event == AmsBackend::kEventEndlessSpoolRefused) {
        // The switch flipped itself on the tap; the backend's state never moved,
        // so an unchanged set would not notify. Re-announce it.
        helix::ui::queue_update("AmsState::endless_spool_refused", []() {
            if (ams_state_detail::shutting_down()) {
                return;
            }
            lv_subject_notify(AmsState::instance().get_endless_spool_on_subject());
        });
    }
}

void AmsState::sync_endless_spool_from_backend(AmsBackend* backend, int total_slots) {
    using helix::printer::EndlessSpoolCapabilities;
    using helix::printer::EndlessSpoolEnabled;
    using helix::printer::EndlessSpoolStatus;
    using helix::printer::EndlessSpoolStatusKind;

    // Capabilities take the backend's own mutex_, which is the lock order
    // sync_from_backend() already established with get_system_info().
    const EndlessSpoolCapabilities caps =
        backend != nullptr ? backend->get_endless_spool_capabilities() : EndlessSpoolCapabilities{};
    const EndlessSpoolStatus status =
        backend != nullptr ? helix::printer::endless_spool_status(caps) : EndlessSpoolStatus{};

    const int kind = static_cast<int>(status.kind);
    if (lv_subject_get_int(&ams_endless_state_) != kind) {
        spdlog::debug("[AmsState] endless spool status -> kind={} text='{}'", kind, status.text);
        lv_subject_set_int(&ams_endless_state_, kind);
    }
    const int switchable = caps.available() && caps.switchable ? 1 : 0;
    const int on = (caps.enabled == EndlessSpoolEnabled::On ||
                    caps.enabled == EndlessSpoolEnabled::OnWithoutBackup)
                       ? 1
                       : 0;
    if (lv_subject_get_int(&ams_endless_spool_switchable_) != switchable) {
        lv_subject_set_int(&ams_endless_spool_switchable_, switchable);
    }
    if (lv_subject_get_int(&ams_endless_spool_on_) != on) {
        lv_subject_set_int(&ams_endless_spool_on_, on);
    }

    // The kind can hold while the sentence changes (a CFS box that keeps
    // auto-refill on but gains a restriction reason), so the text is compared
    // independently rather than gated on the kind having moved.
    if (strcmp(lv_subject_get_string(&ams_endless_text_), status.text.c_str()) != 0) {
        lv_subject_set_string(&ams_endless_text_, status.text.c_str());
    }

    const int slot_count = backend != nullptr ? std::min(total_slots, helix::kAmsMaxSlots) : 0;
    const helix::printer::EndlessSpoolConfig config =
        backend != nullptr && status.kind == EndlessSpoolStatusKind::On
            ? backend->get_endless_spool_config()
            : helix::printer::EndlessSpoolConfig{};
    const auto chip =
        helix::printer::endless_spool_chip(status.kind, config, slot_count, [backend](int slot) {
            const int number = helix::spool_display_number(*backend, slot);
            return number >= 0 ? std::to_string(number) : std::string();
        });
    if (strcmp(lv_subject_get_string(&ams_endless_chip_text_), chip.text.c_str()) != 0) {
        lv_subject_set_string(&ams_endless_chip_text_, chip.text.c_str());
    }
    const int tone = static_cast<int>(chip.tone);
    if (lv_subject_get_int(&ams_endless_chip_tone_) != tone) {
        lv_subject_set_int(&ams_endless_chip_tone_, tone);
    }
    if (lv_subject_get_int(&ams_endless_chip_shown_) != (chip.shown ? 1 : 0)) {
        lv_subject_set_int(&ams_endless_chip_shown_, chip.shown ? 1 : 0);
    }
}

void AmsState::bump_slots_version() {
    invalidate_system_info();
    bump_slots_version_from_sync();
}

void AmsState::bump_slots_version_from_sync() {
    int current = lv_subject_get_int(&slots_version_);
    lv_subject_set_int(&slots_version_, current + 1);
}

std::shared_ptr<const AmsSystemInfo> AmsState::read_system_info() const {
    assert_main_thread();
    auto* backend = get_backend();
    if (!backend) {
        return nullptr;
    }
    // Taken before the read: an event raised while the backend is copied
    // advances the generation, and the next system_info() reads again.
    const uint64_t generation = system_info_generation_.load(std::memory_order_acquire);
    auto info = std::make_shared<const AmsSystemInfo>(backend->get_system_info());
    system_info_snapshot_ = {info, generation};
    return info;
}

std::shared_ptr<const AmsSystemInfo> AmsState::system_info() const {
    assert_main_thread();
    if (system_info_snapshot_.info && system_info_snapshot_.generation ==
                                          system_info_generation_.load(std::memory_order_acquire)) {
        return system_info_snapshot_.info;
    }
    return read_system_info();
}

void AmsState::set_detail_env_unit(int unit) {
    assert_main_thread();
    detail_env_unit_ = unit;
    UnitEnvIndicator e;
    if (auto* backend = get_backend()) {
        for (const auto& u : backend->get_system_info().units) {
            if (u.unit_index == detail_env_unit_) {
                e = compute_unit_env_indicator(backend, u);
                break;
            }
        }
    }
    mirror_detail_env_subjects(e);
}

void AmsState::mirror_detail_env_subjects(const UnitEnvIndicator& e) {
    set_string_if_changed(&env_ind_detail_temp_text_, e.temp_text);
    set_string_if_changed(&env_ind_detail_humidity_text_, e.humidity_text);
    lv_subject_set_int(&env_ind_detail_humidity_, e.humidity_x10);
    lv_subject_set_int(&env_ind_detail_humidity_status_, e.humidity_status);
    lv_subject_set_int(&env_ind_detail_humidity_visible_, e.humidity_visible ? 1 : 0);
    lv_subject_set_int(&env_ind_detail_visible_, e.visible ? 1 : 0);
    lv_subject_set_int(&env_ind_detail_drying_active_, e.drying_active ? 1 : 0);
    if (e.drying_active)
        set_string_if_changed(&env_ind_detail_drying_text_, e.drying_text);
}

void AmsState::set_action_detail(const std::string& detail) {
    assert_main_thread();
    // Treat UI-managed detail like a backend-supplied operation_detail: it's
    // the highest-priority source for the displayed string. Empty clears it
    // and falls through to the action/print-state derivation.
    last_operation_detail_ = detail;
    spdlog::debug("[AMS State] Action detail set: {}", detail);
    recompute_action_detail();
}

// Translation hints for AMS status strings looked up dynamically via
// ams_action_to_string() / slot_status_to_string(). These never run — they
// exist so the translation extractor can find the literals. The enum→string
// helpers themselves stay un-translated because they're also used for logs.
// clang-format off
[[maybe_unused]] static void ams_status_translation_hints_() {
    // AmsAction values
    (void)lv_tr("Idle"); (void)lv_tr("Loading"); (void)lv_tr("Unloading");
    (void)lv_tr("Selecting"); (void)lv_tr("Resetting"); (void)lv_tr("Forming Tip");
    (void)lv_tr("Heating"); (void)lv_tr("Checking"); (void)lv_tr("Paused");
    (void)lv_tr("Error"); (void)lv_tr("Cutting"); (void)lv_tr("Purging");
    (void)lv_tr("Preloading");
    // SlotStatus values
    (void)lv_tr("Empty"); (void)lv_tr("Available"); (void)lv_tr("Loaded");
    (void)lv_tr("From Buffer"); (void)lv_tr("Blocked"); (void)lv_tr("Unknown");
}
// clang-format on

void AmsState::track_pause_operation(bool paused, AmsAction action, const char* stop_reason) {
    const bool held = ams_action_holds_system(action);
    if (!paused) {
        pause_seen_ = false;
        stop_reason_before_op_.reset();
    } else if (!pause_seen_) {
        pause_seen_ = true;
    } else if (held && !action_held_) {
        stop_reason_before_op_ = stop_reason;
    }
    action_held_ = held;
}

bool AmsState::update_fault_cause() {
    const auto action = static_cast<AmsAction>(lv_subject_get_int(&ams_action_));
    auto& print = get_printer_state().print_state();
    // RAW_PRINT_STATE_OK: the printer's own pause is what a filament fault
    // stops the print with.
    const bool paused = print.get_print_job_state() == PrintJobState::PAUSED;
    const char* stop_reason = lv_subject_get_string(print.get_print_stop_reason_subject());
    track_pause_operation(paused, action, stop_reason);

    const AmsBackend* backend = get_backend();
    const bool fault =
        action == AmsAction::ERROR || (backend && backend->current_error().has_value());
    if (!fault) {
        const bool had = !fault_cause_.empty();
        fault_cause_.clear();
        return had;
    }
    // The newest cause wins: a second fault while the first stands names its
    // own lane, and recovery acts on the lane the cause names. A load the user
    // runs in a runout pause fails on its own lane, which the runout's stop
    // reason does not name.
    const bool predates_op = stop_reason_before_op_ && *stop_reason_before_op_ == stop_reason;
    std::string cause =
        standing_fault_cause(paused, stop_reason, recent_gcode_error(print, wall_now_s()),
                             predates_op, !last_operation_detail_.empty());
    if (cause.empty() || cause == fault_cause_) {
        return false;
    }
    fault_cause_ = std::move(cause);
    return true;
}

void AmsState::refresh_fault_cause() {
    assert_main_thread();
    if (update_fault_cause()) {
        recompute_action_detail();
    }
}

std::optional<ErrorEvent> AmsState::standing_fault_for(const ErrorEvent& shown) const {
    auto standing = standing_fault();
    if (!standing || standing->source == ErrorSource::GENERIC || standing->source != shown.source ||
        standing->code != shown.code) {
        return std::nullopt;
    }
    return standing;
}

std::optional<ErrorEvent> AmsState::standing_fault() const {
    const AmsBackend* backend = get_backend();
    if (!backend) {
        return std::nullopt;
    }
    if (const auto* lane_faults = backend->as<ILaneFaults>()) {
        return lane_faults->current_error_with_cause(fault_cause_);
    }
    auto fault = backend->current_error();
    if (fault && !fault_cause_.empty()) {
        fault->detail = fault_cause_;
        // An action the firmware aims at one lane must not stand under text
        // about another, or about none.
        keep_lane_actions_named(fault->recovery_actions, backend->lane_named_in(fault_cause_));
    }
    return fault;
}

std::optional<std::string> AmsState::standing_fault_summary(const std::set<int>& tools_used) const {
    constexpr size_t kMaxChars = 90;
    std::string text;
    if (const auto fault = standing_fault()) {
        text = !fault->detail.empty() ? fault->detail : fault->title;
    } else if (const AmsBackend* backend = get_backend()) {
        // The ERROR action is no live report: it can outlast the fault.
        const auto live = backend->live_fault_text(tools_used);
        if (!live) {
            return std::nullopt;
        }
        text = *live;
    } else {
        return std::nullopt;
    }
    if (const auto eol = text.find('\n'); eol != std::string::npos) {
        text.resize(eol);
    }
    while (!text.empty() && (text.back() == '.' || text.back() == ' ')) {
        text.pop_back();
    }
    if (text.size() > kMaxChars) {
        text = std::string(helix::text_io::utf8_prefix(text, kMaxChars)) + "...";
    }
    return text.empty() ? std::string(lv_tr("Filament System Error")) : text;
}

void AmsState::recompute_action_detail() {
    update_fault_cause();
    auto action = static_cast<AmsAction>(lv_subject_get_int(&ams_action_));

    // Priority:
    //   1. Toolchange narration label
    //   2. Action == ERROR with a fault_cause()
    //   3. Backend / UI-supplied operation_detail (non-empty)
    //   4. Action != IDLE → translated action string
    //   5. PrintJobState::PRINTING → "Printing"
    //   6. PrintJobState::PAUSED  → "Paused"
    //   7. idle_system_note()     → a unit switched off, a selector not homed
    //   8. Otherwise              → "Idle"
    // A bowden move then appends its travel to whatever names an action other
    // than IDLE or ERROR.
    //
    // Translation note (L067): the literals "Idle"/"Printing"/"Paused" and
    // the AmsAction strings are user-visible — translate at this UI binding
    // site, not in ams_action_to_string() which is also used for logs.
    const char* new_detail = "";
    std::string composed;
    if (!last_narration_label_.empty()) {
        // Live toolchange narration phase ("Brush nozzle") — finer-grained than
        // the AmsAction enum; wins until the operation ends (IDLE clears it).
        new_detail = last_narration_label_.c_str();
    } else if (action == AmsAction::ERROR && !fault_cause_.empty()) {
        // The backend's own text can belong to an earlier fault.
        new_detail = fault_cause_.c_str();
    } else if (!last_operation_detail_.empty()) {
        // A backend stores a fixed phrase as its untranslated catalog key
        // (TR_NOOP), so it is translated here and again on every language
        // switch. Dynamic or firmware text is not a key, and lv_tr() hands it
        // back unchanged.
        new_detail = lv_tr(last_operation_detail_.c_str());
    } else if (action != AmsAction::IDLE) {
        new_detail = lv_tr(ams_action_to_string(action));
    } else {
        // RAW_PRINT_STATE_OK: a label for what the printer reports. A
        // "Preparing" arm would read better during a pre-print block, but there
        // is no such translation key yet and this is the lowest-priority
        // fallback in the chain - the AmsAction string wins whenever the AMS is
        // doing anything at all.
        auto print_state = get_printer_state().print_state().get_print_job_state();
        switch (print_state) {
        case PrintJobState::PRINTING:
            new_detail = lv_tr("Printing now");
            break;
        case PrintJobState::PAUSED:
            new_detail = lv_tr("Paused");
            break;
        default:
            composed = helix::idle_system_note(last_unit_refused_, last_selector_homed_);
            new_detail = composed.empty() ? lv_tr("Idle") : composed.c_str();
            break;
        }
    }
    // A bowden move adds how far the filament has come to whatever names the move.
    if (last_bowden_travel_ && action != AmsAction::IDLE && action != AmsAction::ERROR) {
        composed = helix::with_bowden_travel(std::string(new_detail), last_bowden_travel_);
        new_detail = composed.c_str();
    }

    // sizeof(action_detail_buf_) - 1 leaves room for the NUL lv_subject_set_string
    // writes; truncating here first (rather than letting it truncate) keeps the
    // cut on a codepoint boundary regardless of which producer overran it.
    const std::string bounded_detail(
        helix::text_io::utf8_prefix(new_detail, sizeof(action_detail_buf_) - 1));
    if (strcmp(lv_subject_get_string(&ams_action_detail_), bounded_detail.c_str()) != 0) {
        lv_subject_set_string(&ams_action_detail_, bounded_detail.c_str());
    }
}

void AmsState::set_action(AmsAction action) {
    assert_main_thread();
    int val = static_cast<int>(action);
    if (lv_subject_get_int(&ams_action_) != val) {
        publish_action(action);
        spdlog::debug("[AMS State] Action set: {}", ams_action_to_string(action));
        // Action change must propagate to the displayed detail string (e.g.
        // LOADING → IDLE while still printing should flip "Loading" → "Printing").
        recompute_action_detail();
    }
}

void AmsState::publish_action(AmsAction action) {
    // Operation ended: clear the narration label + phase index before the
    // action observers run, so they and the next recompute see the cleared
    // state, and the next operation starts from a clean step bar.
    if (action == AmsAction::IDLE) {
        last_narration_label_.clear();
        narration_phase_id_.clear();
        narration_phase_high_water_ = -1;
        clear_heat_hold();
        lv_subject_set_int(&toolchange_step_, -1);
    }
    lv_subject_set_int(&ams_action_, static_cast<int>(action));
    action_mirror_.store(action, std::memory_order_relaxed);
}

void AmsState::hold_optimistic_action(std::chrono::milliseconds budget) {
    assert_main_thread();
    optimistic_action_until_ = std::chrono::steady_clock::now() + budget;
}

void AmsState::release_optimistic_action() {
    assert_main_thread();
    optimistic_action_until_.reset();
}

bool AmsState::optimistic_action_held() const {
    assert_main_thread();
    return optimistic_action_until_.has_value();
}

void AmsState::set_active_step_operation(StepOperationType op) {
    assert_main_thread();
    const StepOperationType prev = active_step_operation_.exchange(op, std::memory_order_relaxed);
    if (prev == op) {
        return;
    }
    // Each operation kind has its own phase template, so an index carried
    // over from the previous one is not comparable with the new one's.
    // (The sidebar re-derives the operation whenever it (re)builds the step
    // bar, so this is also the mid-operation UNLOAD -> LOAD_SWAP upgrade, and
    // the first build of a bar for an operation that narrated before it.)
    narration_phase_high_water_ = -1;
    if (lv_subject_get_int(&toolchange_step_) >= 0) {
        lv_subject_set_int(&toolchange_step_, -1);
    }
    // A live heat hold is re-applied with its target, so it keeps waiting and
    // still resumes its interrupted phase, by id, in the new template.
    if (!narration_phase_id_.empty()) {
        apply_narration_phase_id(std::string(narration_phase_id_),
                                 heat_hold_ ? heat_hold_target_deci_ : std::nullopt);
    }
}

void AmsState::apply_narration_phase_id(const std::string& id,
                                        std::optional<int> heat_target_deci) {
    assert_main_thread();
    auto* backend = get_backend();
    if (!backend) {
        return;
    }
    // A firmware may name the lane before it heats for it (AFC's TOOL_LOAD says
    // "Loading lane0", then waits on the nozzle). The heat wait then interrupts
    // that phase, and the bar returns to it once the nozzle is hot. Any other
    // phase narrated during the wait means the firmware has moved on. Only a
    // wait that names its temperature is held: a heat with none (Happy Hare's
    // HEATING action) is just the step, and the phase before it is finished.
    const bool heat_wait = id == AmsBackend::kHeatPhaseId && heat_target_deci.has_value();
    std::string interrupted;
    if (heat_wait) {
        interrupted = heat_hold_                                  ? heat_resume_phase_id_
                      : lv_subject_get_int(&toolchange_step_) > 0 ? narration_phase_id_
                                                                  : std::string();
    } else {
        clear_heat_hold();
    }
    const auto op = get_active_step_operation();
    const auto tmpl = backend->toolchange_phase_template(op);
    for (size_t k = 0; k < tmpl.size(); ++k) {
        if (tmpl[k].id == id) {
            spdlog::debug("[AMS State] Narration phase '{}' -> step {} ({})", id, k, tmpl[k].label);
            if (publish_narration_phase(static_cast<int>(k), tmpl[k].label)) {
                narration_phase_id_ = id;
                if (heat_wait) {
                    heat_hold_ = true;
                    heat_resume_phase_id_ = std::move(interrupted);
                    heat_hold_target_deci_ = heat_target_deci;
                    check_heat_hold();
                }
            }
            return;
        }
    }
    // No index in this template: hold the id for the operation the step bar
    // settles on.
    spdlog::debug("[AMS State] Narration phase '{}' is not in op {}'s template; held", id,
                  static_cast<int>(op));
    narration_phase_id_ = id;
}

void AmsState::clear_heat_hold() {
    heat_hold_ = false;
    heat_resume_phase_id_.clear();
    heat_hold_target_deci_.reset();
}

void AmsState::check_heat_hold() {
    if (!heat_hold_ || !heat_hold_target_deci_) {
        return;
    }
    // The narrated temperature, not the heater's target: that can still be an
    // older one when the wait is narrated.
    const int target_deci = *heat_hold_target_deci_;
    const int temp_deci = lv_subject_get_int(
        get_printer_state().temperature_state().get_active_extruder_temp_subject());
    if (temp_deci < target_deci - helix::temperature_rules::kPreheatMarginC * 10) {
        return;
    }
    std::string resume = std::move(heat_resume_phase_id_);
    clear_heat_hold();
    spdlog::debug("[AMS State] Nozzle at {}/{} deci-C: heat wait over, resuming '{}'", temp_deci,
                  target_deci, resume);
    if (!resume.empty()) {
        apply_narration_phase_id(resume);
    }
}

void AmsState::set_narration_phase(int index, const std::string& label) {
    assert_main_thread();
    if (publish_narration_phase(index, label)) {
        narration_phase_id_.clear();
    }
}

bool AmsState::publish_narration_phase(int index, const std::string& label) {
    // Firmware narration is not monotonic. AFC runs its wipe macro twice per
    // toolchange, once before and once after the kick (AFC.py
    // do_poop_kick_wipe(), v1.2.0:1390-1413; inline in TOOL_LOAD at
    // v1.1.0:1417-1440), and both emit at the shipped default verbosity. The
    // second one resolves to the same "brush" phase as the first, which sits
    // BEFORE "kick" in the template — publishing it verbatim rewinds the bar.
    //
    // Latch the highest index instead. Reset points are the places an index
    // stops being comparable with its predecessor:
    //   - index < 0        explicit clear (operation over / test baseline)
    //   - index == 0       the template's first phase narrated again, i.e. the
    //                      operation restarted from the top (an AFC retry after
    //                      a resumed error re-runs TOOL_LOAD from the heat)
    //   - action -> IDLE   operation ended (publish_action, from either the UI
    //                      or a backend sync)
    //   - set_active_step_operation() the template itself changed
    //
    // A retry that resumes PAST the first phase (nozzle already hot, so no heat
    // narration) is deliberately not detected: the bar then stays parked at its
    // high-water mark until the operation ends. A stalled bar is a far cheaper
    // wrong than one that ping-pongs, and every path out of the operation
    // clears the latch.
    if (index < 0) {
        narration_phase_high_water_ = -1;
        clear_heat_hold();
    } else if (index == 0) {
        narration_phase_high_water_ = 0;
    } else if (index < narration_phase_high_water_) {
        spdlog::trace("[AMS State] Narration phase {} ('{}') ignored — already past step {}", index,
                      label, narration_phase_high_water_);
        return false;
    } else {
        narration_phase_high_water_ = index;
    }

    lv_subject_set_int(&toolchange_step_, index);
    last_narration_label_ = label;
    recompute_action_detail();
    return true;
}

void AmsState::set_pending_target_slot(int slot) {
    async_lifetime_.defer("AmsState::set_pending_target_slot", [this, slot]() {
        const AmsBackend* backend = get_backend();
        publish_pending_target(backend ? backend->get_system_info() : AmsSystemInfo{}, slot, -1);
    });
}

void AmsState::set_active_tool_port_present(bool present) {
    // Marshal to the main thread — callable from the backend's WS status handler.
    async_lifetime_.defer("AmsState::set_active_tool_port_present", [this, present]() {
        int v = present ? 1 : 0;
        lv_subject_set_int(&active_tool_port_present_, v);
    });
}

bool AmsState::consume_post_unload_runout_grace() {
    return runout_grace_.consume();
}

bool AmsState::post_unload_runout_grace_armed() {
    return runout_grace_.armed();
}

bool AmsState::is_filament_operation_active() {
    // Called from the WebSocket thread; lv_subject_t is main-thread only.
    const auto action = action_mirror_.load(std::memory_order_relaxed);
    // Only suppress during states that actively move filament past sensors.
    // Heating, tip forming, cutting, and purging are stationary — a sensor
    // change in those states would indicate a real problem.
    switch (action) {
    case AmsAction::LOADING:
    case AmsAction::UNLOADING:
    case AmsAction::SELECTING:
        return true;
    default:
        return false;
    }
}

void AmsState::mark_slot_unloaded(int slot_index) {
    runout_grace_.mark_slot_unloaded(slot_index);
}

bool AmsState::was_slot_recently_unloaded(int slot_index) const {
    return runout_grace_.was_slot_recently_unloaded(slot_index);
}

void AmsState::set_current_material_text(const char* text) {
    if (strcmp(lv_subject_get_string(&current_material_text_), text) != 0) {
        lv_subject_set_string(&current_material_text_, text);
    }
    const int has_material = (text[0] != '\0' && strcmp(text, "---") != 0) ? 1 : 0;
    if (lv_subject_get_int(&current_has_material_) != has_material) {
        lv_subject_set_int(&current_has_material_, has_material);
    }
}

void AmsState::set_current_loaded_defaults(bool write_header) {
    // The card is back to empty, so the next real load is a change worth logging.
    last_synced_loaded_slot_ = -1;
    last_synced_filament_loaded_ = false;

    set_current_material_text("---");
    const char* default_slot = lv_tr("Currently Loaded");
    if (write_header && strcmp(lv_subject_get_string(&current_slot_text_), default_slot) != 0) {
        lv_subject_set_string(&current_slot_text_, default_slot);
    }
    if (strcmp(lv_subject_get_string(&current_weight_text_), "") != 0) {
        lv_subject_set_string(&current_weight_text_, "");
    }
    lv_subject_set_int(&current_has_weight_, 0);
    set_current_paint(kNoFilamentPaint);
    lv_subject_set_int(&current_fill_pct_, 0);
}

void AmsState::set_current_paint(uint32_t rgb, const std::string& multi_color_hexes,
                                 const std::string& finish_name, bool translucent) {
    if (lv_subject_get_int(&current_translucent_) != (translucent ? 1 : 0)) {
        lv_subject_set_int(&current_translucent_, translucent ? 1 : 0);
    }
    if (strcmp(lv_subject_get_string(&current_colors_), multi_color_hexes.c_str()) != 0) {
        lv_subject_set_string(&current_colors_, multi_color_hexes.c_str());
    }
    if (strcmp(lv_subject_get_string(&current_finish_), finish_name.c_str()) != 0) {
        lv_subject_set_string(&current_finish_, finish_name.c_str());
    }
    lv_subject_set_int(&current_color_, static_cast<int>(rgb));
}

void AmsState::sync_current_loaded_from_backend() {
    assert_main_thread();

    if (registry_.count() == 0) {
        set_current_loaded_defaults();
        // With no AMS the external spool, which Spoolman's active spool feeds, is what is loaded.
        if (const auto ext = get_external_spool_info();
            ext && ext->color_rgb != kAmsDefaultSlotColor) {
            set_current_paint(ext->color_rgb, ext->multi_color_hexes,
                              filament_finish_name(ext->finish()), ext->translucent);
        }
        return;
    }

    if (const auto snapshot = read_system_info()) {
        sync_current_loaded_from_backend(*snapshot);
    }
}

void AmsState::set_current_slot_header(AmsBackend& backend, const AmsSystemInfo& sys,
                                       int slot_index) {
    std::string text;
    if (is_tool_changer(sys.type) && sys.units.empty()) {
        // Pure tool changer with no AMS units: name the toolhead the slot is
        text = helix::ui::active_slot_head_name_label(backend, slot_index);
    } else {
        std::string unit_display;
        for (const auto& unit : sys.units) {
            if (slot_index >= unit.first_slot_global_index &&
                slot_index < unit.first_slot_global_index + unit.slot_count) {
                unit_display = !unit.display_name.empty() ? unit.display_name : unit.name;
                std::replace(unit_display.begin(), unit_display.end(), '_', ' ');
                break;
            }
        }
        // A position that is a toolhead names the head, with the G-code name it
        // answers to where that is another number ("Tool 2 (T1)").
        const helix::ui::LaneNoun noun = helix::lane_noun_for(backend, slot_index);
        const std::string slot_label =
            ams_state_detail::positions_are_heads(backend)
                ? helix::ui::active_slot_head_label(backend, sys, slot_index,
                                                    helix::ui::ToolLabelForm::Full)
                : helix::ui::active_tool_lane_label(noun, slot_index);
        // A lane fed from another unit's lane is named with that lane, where its
        // spool lives ("Toolhead 1 · MMU 2 Slot 1"), and by that lane alone
        // where the mounted line above already names the head. A toolhead
        // needs no unit name in front of it.
        const std::string source = helix::ui::upstream_lane_caption(
            sys, backend, slot_index, helix::ui::UpstreamLaneForm::Label);
        if (!source.empty()) {
            text = ams_state_detail::mounted_line_names_head(backend, slot_index)
                       ? source
                       : helix::ui::unit_scoped_label(slot_label, source);
        } else if (!unit_display.empty() && sys.units.size() > 1 &&
                   noun != helix::ui::LaneNoun::Toolhead) {
            text = helix::ui::unit_scoped_label(unit_display, slot_label);
        } else {
            text = slot_label;
        }
    }
    // A lane that carries several tools says so, as its badge does: the tool in use and a
    // count of the rest. The lane's menu names them all.
    if (const SlotInfo* slot = sys.get_slot_global(slot_index); slot && slot->lane_tools.size() > 1)
        text += " · " + helix::ui::lane_tool_badge_text(slot->mapped_tool, slot->lane_tools);
    if (text != lv_subject_get_string(&current_slot_text_)) {
        lv_subject_set_string(&current_slot_text_, text.c_str());
    }
}

void AmsState::sync_current_loaded_from_backend(const AmsSystemInfo& primary_info) {
    assert_main_thread();

    if (registry_.count() == 0) {
        set_current_loaded_defaults();
        return;
    }

    // While a load/unload works a head, the header names THAT head. Only the
    // header: the card, filament_loaded and the Spoolman active spool describe
    // the carriage, so they read the loaded lane below. The backend owns the
    // classification (operation_working_slot); this side only formats it.
    AmsBackend* const backend = get_backend();
    AmsBackend* working_backend = nullptr;
    int working_slot = -1;
    if (backend && primary_info.operation_working_slot >= 0) {
        working_backend = backend;
        working_slot = primary_info.operation_working_slot;
    }

    AmsBackend* const loaded_backend = backend;
    const int slot_index = primary_info.current_slot;
    const bool filament_loaded = primary_info.filament_loaded;
    // While the unit winds a lane back off the path (an eject), the card shows that lane's
    // spool: the carriage's own takes no part in it. The Spoolman active spool stays the
    // carriage's.
    const int ejecting_slot =
        working_backend && working_slot != slot_index &&
                working_backend->get_slot_info(working_slot).motion == LaneMotion::TowardUnit
            ? working_slot
            : -1;

    if (!loaded_backend) {
        set_current_loaded_defaults();
        return;
    }

    // Every subject write below is guarded against a no-op, and the log line
    // has to be too: this runs once per backend status frame, several times a
    // second, and an unguarded line crowds every other subsystem out of the
    // debug-bundle ring.
    const bool loaded_identity_changed =
        slot_index != last_synced_loaded_slot_ || filament_loaded != last_synced_filament_loaded_;
    last_synced_loaded_slot_ = slot_index;
    last_synced_filament_loaded_ = filament_loaded;
    // Each load re-asserts its spool: the server's active spool may have been
    // cleared since this lane last loaded (a print's end, another client).
    // Whatever else switches the spool moves it, so the load is asserted again once it stops.
    if (loaded_identity_changed || helix::printer_switches_active_spool_now()) {
        last_synced_spoolman_id_ = 0;
    }

    if (slot_index == -2 && loaded_backend->is_bypass_active()) {
        const char* bypass_text = lv_tr("Bypass");
        if (strcmp(lv_subject_get_string(&current_slot_text_), bypass_text) != 0) {
            lv_subject_set_string(&current_slot_text_, bypass_text);
        }

        auto ext_spool = get_external_spool_info();
        if (ext_spool.has_value()) {
            const auto& ext = ext_spool.value();
            set_current_paint(ext.color_rgb, ext.multi_color_hexes,
                              filament_finish_name(ext.finish()), ext.translucent);
            lv_subject_set_int(&current_fill_pct_, ext.display_fill_pct());

            // Build label from spool info — same resolver as the loaded-slot
            // card below. Precedence and brand/material dedup live in
            // helix::resolve_filament_label(); the last resort stays the
            // translated "External" this card has always shown.
            auto ext_identity = SpoolmanManager::find_identity(ext.spoolman_id);
            std::string label = helix::resolve_filament_label(
                ext, ext_identity ? &*ext_identity : nullptr,
                helix::ams::slot_color_name(ext.color_rgb, ext.translucent), lv_tr("External"));
            set_current_material_text(label.c_str());
            // The bypass feeding is its spool's load: assert it as the active
            // spool the way a lane load does. A link saved while the bypass
            // was not feeding set nothing, and no backend switches a spool it
            // has no lane for.
            if (api_ && filament_loaded && ext.spoolman_id > 0 &&
                ext.spoolman_id != last_synced_spoolman_id_ &&
                helix_sets_active_spool_on_edit(loaded_backend, /*external_spool=*/true)) {
                last_synced_spoolman_id_ = ext.spoolman_id;
                spdlog::info("[AMS State] Setting active Spoolman spool to {} (bypass)",
                             ext.spoolman_id);
                api_->spoolman().set_active_spool(
                    ext.spoolman_id, []() {}, [](const MoonrakerError&) {});
            }

            if (ext.total_weight_g > 0.0f && ext.remaining_weight_g >= 0.0f) {
                // The loaded card's line is narrow: the percent alone.
                const std::string remaining =
                    helix::format_spool_remaining_short(ext.remaining_weight_g, ext.total_weight_g);
                const char* wt = remaining.c_str();
                if (strcmp(lv_subject_get_string(&current_weight_text_), wt) != 0) {
                    lv_subject_set_string(&current_weight_text_, wt);
                }
                lv_subject_set_int(&current_has_weight_, 1);
            } else {
                if (strcmp(lv_subject_get_string(&current_weight_text_), "") != 0) {
                    lv_subject_set_string(&current_weight_text_, "");
                }
                lv_subject_set_int(&current_has_weight_, 0);
            }
        } else {
            const char* ext_text = lv_tr("External");
            set_current_material_text(ext_text);
            if (strcmp(lv_subject_get_string(&current_weight_text_), "") != 0) {
                lv_subject_set_string(&current_weight_text_, "");
            }
            lv_subject_set_int(&current_has_weight_, 0);
            set_current_paint(0x888888);
            lv_subject_set_int(&current_fill_pct_, -1);
        }
    } else if ((slot_index >= 0 && filament_loaded) || ejecting_slot >= 0) {
        if (loaded_identity_changed) {
            spdlog::debug("[AmsState] sync_current_loaded: slot={}, filament_loaded={}", slot_index,
                          filament_loaded);
        }
        const int card_slot = ejecting_slot >= 0 ? ejecting_slot : slot_index;
        SlotInfo slot_info = loaded_backend->get_slot_info(card_slot);

        // Sync Spoolman active spool when slot with spoolman_id is loaded,
        // unless something else switches it (the backend, as AFC does on tool
        // load, the printer's firmware, or its T<n> macros). A linked spool
        // means Spoolman is in use.
        const int spool =
            slot_index >= 0 && filament_loaded ? spool_to_activate(loaded_backend, slot_index) : 0;
        if (api_ && spool > 0 && spool != last_synced_spoolman_id_) {
            last_synced_spoolman_id_ = spool;
            spdlog::info("[AMS State] Setting active Spoolman spool to {} (slot {})", spool,
                         slot_index);
            api_->spoolman().set_active_spool(spool, []() {}, [](const MoonrakerError&) {});
        }

        set_current_paint(slot_info.color_rgb, slot_info.multi_color_hexes,
                          filament_finish_name(slot_info.finish()), slot_info.translucent);
        lv_subject_set_int(&current_fill_pct_, slot_info.display_fill_pct());

        // Build the material label. The slot's own name/brand/material win, the
        // cached Spoolman identity fills the gaps (it is the only source of a
        // brand for AFC), and the algorithmic colour name is the last naming
        // layer. AFC never populates color_name, so a guard on it alone falls
        // through to "Light Pink PLA" while the real name sits unread in
        // slot_info.spool_name.
        // Where the position is a toolhead the sidebar's mounted line names it,
        // so the card is the filament alone: its name over its colour.
        const bool card_is_filament = ams_state_detail::positions_are_heads(*loaded_backend);
        auto identity = SpoolmanManager::find_identity(slot_info.spoolman_id);
        if (card_is_filament) {
            const auto [top, colour] =
                ams_state_detail::head_card_lines(slot_info, identity ? &*identity : nullptr);
            set_current_material_text(colour.c_str());
            if (!working_backend &&
                strcmp(lv_subject_get_string(&current_slot_text_), top.c_str()) != 0) {
                lv_subject_set_string(&current_slot_text_, top.c_str());
            }
        } else {
            std::string label = helix::resolve_filament_label(
                slot_info, identity ? &*identity : nullptr,
                helix::ams::slot_color_name(slot_info.color_rgb, slot_info.translucent));
            set_current_material_text(label.c_str());
        }

        // The header is written once per sync: an operation's working head
        // below takes it, so the carriage slot does not flash in first.
        if (!working_backend && !card_is_filament) {
            set_current_slot_header(*loaded_backend, primary_info, slot_index);
        }

        // Remaining weight (Spoolman or backend) and measured length, either or both
        const std::string remaining = slot_info.remaining_summary();
        if (!remaining.empty()) {
            if (strcmp(lv_subject_get_string(&current_weight_text_), remaining.c_str()) != 0) {
                lv_subject_set_string(&current_weight_text_, remaining.c_str());
            }
            lv_subject_set_int(&current_has_weight_, 1);
        } else {
            if (strcmp(lv_subject_get_string(&current_weight_text_), "") != 0) {
                lv_subject_set_string(&current_weight_text_, "");
            }
            lv_subject_set_int(&current_has_weight_, 0);
        }
    } else {
        set_current_loaded_defaults(/*write_header=*/!working_backend);
    }

    if (working_backend) {
        set_current_slot_header(*working_backend, primary_info, working_slot);
    }

    spdlog::trace("[AMS State] Synced current loaded - slot={}, has_weight={}", slot_index,
                  lv_subject_get_int(&current_has_weight_));
}

// Slot edit commit (single authority for spool assignment changes)

void AmsState::clear_active_spool_if(int spool_id) {
    // A component that reports it switches the active spool clears it itself (SPEC.md §6.3).
    if (api_ == nullptr || spool_id <= 0 || helix::component_switches_active_spool_now()) {
        return;
    }
    api_->spoolman().get_spoolman_status(
        [spool_id](bool /*connected*/, int active) {
            if (active != spool_id) {
                return;
            }
            helix::ui::queue_update("AmsState::clear_active_spool_if", [spool_id]() {
                if (ams_state_detail::shutting_down()) {
                    return;
                }
                IMoonrakerAPI* api = AmsState::instance().api_;
                if (api == nullptr) {
                    return;
                }
                api->spoolman().set_active_spool(
                    0, []() {},
                    [spool_id](const MoonrakerError& err) {
                        spdlog::warn("[AmsState] Failed to clear active spool {}: {}", spool_id,
                                     err.message);
                    });
            });
        },
        [](const MoonrakerError& err) {
            spdlog::debug("[AmsState] Spoolman status unavailable: {}", err.message);
        },
        /*silent=*/true);
}

bool AmsState::external_spool_feeds() const {
    const AmsBackend* backend = get_backend();
    if (backend == nullptr || backend->is_bypass_active()) {
        return true;
    }
    return !(backend->is_filament_loaded() && backend->get_current_slot() >= 0);
}

AmsError AmsState::commit_slot_edit(int slot_index, const SlotInfo& original, const SlotInfo& info,
                                    SlotEditOrigin origin) {
    if (origin == SlotEditOrigin::User) {
        tag_moves_.erase(slot_index);
        // A record belongs to the pick that wrote it; another edit of the lane's spool ends it.
        if (undoing_slot_ != slot_index && info.spoolman_id != original.spoolman_id) {
            tag_undos_.erase(slot_index);
        }
    }
    AmsError err = commit_slot_edit_unrecorded(slot_index, original, info);
    // Before the result is kept: the listener may take the spool off another lane, which
    // commits an edit of its own.
    if (lane_edit_listener_ && (err.success() || err.partially_applied)) {
        lane_edit_listener_(slot_index, original, info, origin);
    }
    last_slot_edit_ = std::make_pair(slot_index, err);
    if (origin == SlotEditOrigin::User && tag_pairings_ && undoing_slot_ == slot_index) {
        if (err.success() || err.partially_applied) {
            restore_tag_pairing(slot_index, original.spoolman_id);
        }
        return err;
    }
    // A spool the user links while a tag is seated says which spool carries it.
    if (origin == SlotEditOrigin::User && tag_pairings_ && info.spoolman_id > 0 &&
        info.spoolman_id != original.spoolman_id && (err.success() || err.partially_applied)) {
        const std::string uid = tag_pairing_tracker_.lane_uid(slot_index);
        if (const auto pick = tag_pairing_tracker_.user_picked(slot_index, info.spoolman_id)) {
            if (!hold_tag_move(slot_index, uid, *pick)) {
                store_tag_pairing(slot_index, uid, *pick);
            }
        }
    }
    return err;
}

AmsError AmsState::drop_slot_record(int slot_index) {
    assert_main_thread();
    AmsBackend* backend = get_backend();
    if (!backend || connection_lost_ || !backend->lane_records_ready()) {
        return AmsErrorHelper::not_connected();
    }
    const int spool = backend->get_slot_info(slot_index).spoolman_id;
    if (backend->slot_is_actively_loaded(slot_index)) {
        clear_active_spool_if(spool);
    }
    if (spool > 0) {
        SpoolmanManager::invalidate_identity(spool);
    }
    backend->clear_slot_override(slot_index);
    backend->on_spool_replaced(slot_index);
    sync_from_backend();
    return AmsErrorHelper::success();
}

AmsError AmsState::undo_slot_edit(int slot_index, const SlotInfo& after, const SlotInfo& before) {
    undoing_slot_ = slot_index;
    // The filament goes back; the tool the lane serves is not the edit's to restore.
    SlotInfo restored = before;
    restored.mapped_tool = after.mapped_tool;
    const AmsError err = commit_slot_edit(slot_index, after, restored, SlotEditOrigin::User);
    undoing_slot_ = -1;
    return err;
}

std::optional<AmsError> AmsState::take_slot_edit_result(int slot_index) {
    assert_main_thread();
    if (!last_slot_edit_ || last_slot_edit_->first != slot_index) {
        return std::nullopt;
    }
    std::optional<AmsError> out = last_slot_edit_->second;
    last_slot_edit_.reset();
    return out;
}

AmsError AmsState::commit_slot_edit_unrecorded(int slot_index, const SlotInfo& original,
                                               const SlotInfo& info) {
    assert_main_thread();
    AmsBackend* backend = get_backend();
    if (!backend) {
        return AmsError(AmsResult::NO_AMS_DETECTED, "no AMS backend",
                        lv_tr("Multi-Filament System not available"));
    }
    // A lane holds only what Moonraker holds, so an edit with no printer to
    // write it to is refused rather than kept here.
    if (connection_lost_) {
        return AmsErrorHelper::not_connected();
    }
    // The editor is disabled until the lane records are read; this refuses an
    // edit that reaches here another way.
    if (!backend->lane_records_ready()) {
        return AmsError(AmsResult::NOT_CONNECTED, "lane records not read yet",
                        lv_tr("Loading lane details. Try again in a moment."));
    }

    // Read before the write below, which may move what the lane reports.
    const bool on_loaded_lane = backend->slot_is_actively_loaded(slot_index);

    // S6 — stale identity otherwise survives until a server 404
    if (original.spoolman_id > 0 && original.spoolman_id != info.spoolman_id) {
        SpoolmanManager::invalidate_identity(original.spoolman_id);
    }

    // S3 and the lane model: the backend slot write, with firmware gcode riding
    // inside it, and the user's declaration on the lane, through the same
    // method a test's edit runs.
    AmsError err = backend->commit_user_edit(slot_index, original, info);
    // A partly applied edit still changed what it applied, so it syncs; the
    // error still returns below, so the caller's toast still shows.
    if (!err.success() && !err.partially_applied) {
        return err;
    }

    // S1 — server-side active spool (fire-and-forget, warn on failure). The
    // active spool is the one feeding the toolhead, so only an edit on the
    // loaded lane sets or clears it, and only once the backend takes the edit: a
    // refused one changes nothing. It sets one unless the printer takes the
    // link itself (helix_sets_active_spool_on_edit). An unlink clears the
    // spool it unlinked whoever switches spools, since no firmware drops a
    // link Moonraker holds.
    if (api_ && on_loaded_lane) {
        if (info.spoolman_id > 0 && helix_sets_active_spool_on_edit(backend)) {
            api_->spoolman().set_active_spool(
                info.spoolman_id, []() {},
                [](const MoonrakerError& err) {
                    spdlog::warn("[AmsState] Failed to set active spool: {}", err.message);
                });
        } else if (info.spoolman_id == 0) {
            clear_active_spool_if(original.spoolman_id);
        }
    }

    // S4 + S7
    sync_from_backend();
    return err;
}

bool AmsState::external_feeds_print() const {
    return helix::ui::clear_spool_blocked_by_print(
        get_printer_state().print_state().get_print_lifecycle(), external_spool_feeds());
}

AmsState::SpoolLink AmsState::link_spool_to_slot(int slot_index, const SpoolInfo& spool,
                                                 SlotEditOrigin origin) {
    assert_main_thread();
    SpoolLink link;
    if (AmsBackend* backend = get_backend()) {
        link.original = backend->get_slot_info(slot_index);
    }
    link.linked = link.original;
    apply_spool_to_slot(link.linked, spool);
    link.error = commit_slot_edit(slot_index, link.original, link.linked, origin);
    // A spool is in one place: the external spool gives up the one a lane takes.
    const std::optional<SlotInfo> external = get_external_spool_info();
    if ((link.error.success() || link.error.partially_applied) && external &&
        spool_link_of(*external) == spool.link() && !external_feeds_print()) {
        clear_external_spool({});
    }
    return link;
}

// Tag-declared Spoolman links

void AmsState::sync_tag_spool_link(AmsBackend& backend, int slot_index, const SlotInfo& slot) {
    // A lane whose occupancy is unknown says nothing about an insert.
    const std::optional<bool> occupied = slot_status_reports_filament(slot.status);
    if (!occupied) {
        return;
    }
    const std::optional<helix::ams::TagReading> tag = backend.tag_reading(slot_index);
    helix::ams::TagSpoolSighting sighting;
    sighting.occupied = *occupied;
    sighting.tag_spool_id = tag ? tag->spoolman_id : std::nullopt;
    // A tag that names no spool may still be one the user paired with a spool.
    const std::optional<int> paired =
        sync_tag_pairing(backend, slot_index, *occupied && !sighting.tag_spool_id.has_value());
    if (!sighting.tag_spool_id) {
        sighting.tag_spool_id = paired;
    }
    sighting.lane_spoolman_id = slot.spoolman_id;
    sighting.lane_holds_local = spool_link_of(slot).local_spool_id > 0;
    const std::optional<int> want = tag_link_tracker_.observe(slot_index, sighting);
    if (!want) {
        return;
    }
    const int spool_id = *want;
    if (!SettingsManager::instance().get_ams_tag_links_spoolman()) {
        tag_link_tracker_.settle(slot_index, spool_id);
        return;
    }
    // Offered again on a later frame, once Spoolman is reachable.
    if (!api_ || !get_printer_state().is_spoolman_available()) {
        return;
    }
    look_up_wanted_spool(&AmsState::tag_link_tracker_, slot_index, spool_id, slot.spoolman_id,
                         "tag", &AmsState::finish_tag_spool_link);
}

void AmsState::look_up_wanted_spool(helix::ams::TagSpoolLinkTracker AmsState::*tracker,
                                    int slot_index, int spool_id, int lane_spoolman_id,
                                    const char* source,
                                    void (AmsState::*finish)(int, int,
                                                             const std::optional<SpoolInfo>&)) {
    (this->*tracker).begin_lookup(slot_index, spool_id, lane_spoolman_id);
    spdlog::info("[AMS State] Slot {} {} names Spoolman spool {}; looking it up", slot_index,
                 source, spool_id);
    auto tok = async_lifetime_.token();
    api_->spoolman().get_spoolman_spool(
        spool_id,
        [tok, slot_index, spool_id, finish](const std::optional<SpoolInfo>& spool) {
            tok.defer("AmsState::wanted_spool", [slot_index, spool_id, spool, finish]() {
                (AmsState::instance().*finish)(slot_index, spool_id, spool);
            });
        },
        [tok, slot_index, spool_id, source, tracker](const MoonrakerError& err) {
            spdlog::warn("[AMS State] Slot {} {} names Spoolman spool {}, and the lookup "
                         "failed: {}",
                         slot_index, source, spool_id, err.message);
            tok.defer("AmsState::wanted_spool_failed", [slot_index, spool_id, tracker]() {
                (AmsState::instance().*tracker).lookup_failed(slot_index, spool_id);
            });
        },
        /*silent=*/true);
}

void AmsState::sync_firmware_spool_link(AmsBackend& backend, int slot_index) {
    const auto* links = backend.as<helix::IFirmwareSpoolLink>();
    if (links == nullptr) {
        return;
    }
    // Shown to the tracker as a lane linked to nothing: the backend already
    // judged that the firmware's spool replaces the lane's.
    helix::ams::TagSpoolSighting sighting;
    sighting.tag_spool_id = links->firmware_spool_to_link(slot_index);
    sighting.occupied = sighting.tag_spool_id.has_value();
    const std::optional<int> want = firmware_link_tracker_.observe(slot_index, sighting);
    if (!want || !api_ || !get_printer_state().is_spoolman_available()) {
        return;
    }
    look_up_wanted_spool(&AmsState::firmware_link_tracker_, slot_index, *want,
                         sighting.lane_spoolman_id, "firmware",
                         &AmsState::finish_firmware_spool_link);
}

void AmsState::finish_firmware_spool_link(int slot_index, int spool_id,
                                          const std::optional<SpoolInfo>& spool) {
    assert_main_thread();
    AmsBackend* backend = get_backend();
    const auto* links = backend ? backend->as<helix::IFirmwareSpoolLink>() : nullptr;
    // The firmware moved on, or the user linked the lane, while the lookup ran.
    if (!links || links->firmware_spool_to_link(slot_index) != spool_id) {
        firmware_link_tracker_.settle(slot_index, spool_id);
        return;
    }
    if (!spool) {
        spdlog::warn("[AMS State] Slot {} firmware names Spoolman spool {}, which doesn't exist",
                     slot_index, spool_id);
        firmware_link_tracker_.settle(slot_index, spool_id);
        return;
    }
    const SpoolLink link = link_spool_to_slot(slot_index, *spool);
    if (!link.error.success() && !link.error.partially_applied) {
        spdlog::warn("[AMS State] Slot {} could not follow the firmware to Spoolman spool {}: {}",
                     slot_index, spool_id, link.error.technical_msg);
        firmware_link_tracker_.lookup_failed(slot_index, spool_id);
    }
}

void AmsState::set_spool_tag_pairings(std::shared_ptr<helix::ams::ISpoolTagPairings> pairings) {
    assert_main_thread();
    tag_pairings_ = std::move(pairings);
    ++tag_pairings_generation_;
    tag_pairing_tracker_.clear();
    tag_moves_.clear();
    tag_undos_.clear();
}

std::optional<int> AmsState::sync_tag_pairing(AmsBackend& backend, int slot_index, bool reads_uid) {
    // Pairings name Spoolman spools; with Spoolman away there is nothing to link.
    if (!tag_pairings_ || !get_printer_state().is_spoolman_available()) {
        return std::nullopt;
    }
    std::string uid;
    if (reads_uid) {
        // A reader shared by several lanes reports its tag on all of them, so
        // no one lane can claim it.
        if (const auto lane_tag = backend.lane_tag(slot_index);
            lane_tag && lane_tag->present && !lane_tag->shared_reader) {
            uid = helix::spoolman_tags::normalize_uid(lane_tag->uid);
        }
    }
    if (tag_pairing_tracker_.needs_lookup(uid)) {
        tag_pairing_tracker_.begin_lookup(uid);
        auto tok = async_lifetime_.token();
        const unsigned generation = tag_pairings_generation_;
        tag_pairings_->lookup(
            uid, [tok, uid, generation](const helix::ams::TagPairingLookup& lookup) {
                tok.defer("AmsState::tag_pairing_lookup", [uid, lookup, generation]() {
                    auto& ams = AmsState::instance();
                    if (generation != ams.tag_pairings_generation_) {
                        return;
                    }
                    ams.tag_pairing_tracker_.finish_lookup(uid, lookup);
                    if (!lookup.answered) {
                        spdlog::warn("[AMS State] Pairing of tag {} could not be read", uid);
                        return;
                    }
                    // The answer is for a lane that may not report another frame
                    // soon, so the lanes read it now.
                    ams.sync_from_backend();
                });
            });
    }
    if (const std::optional<int> pick = tag_pairing_tracker_.observe(slot_index, uid)) {
        if (hold_tag_move(slot_index, uid, *pick)) {
            // The pick was the user's, made before the pairing answer came.
            if (tag_move_listener_) {
                tag_move_listener_(slot_index, backend.get_slot_info(slot_index));
            }
        } else {
            store_tag_pairing(slot_index, uid, *pick);
        }
    }
    return tag_pairing_tracker_.lane_spool(slot_index);
}

bool AmsState::hold_tag_move(int slot_index, const std::string& uid, int spool_id) {
    const std::optional<int> from = tag_pairing_tracker_.paired_spool(uid);
    if (!from || *from == spool_id) {
        return false;
    }
    tag_moves_[slot_index] = TagMove{uid, *from, spool_id, false};
    return true;
}

std::optional<int> AmsState::tag_move_question(int slot_index, int spool_id) {
    const auto it = tag_moves_.find(slot_index);
    if (it == tag_moves_.end() || it->second.asked || it->second.to != spool_id) {
        return std::nullopt;
    }
    it->second.asked = true;
    return it->second.from;
}

bool AmsState::confirm_tag_move(int slot_index, int spool_id) {
    const auto it = tag_moves_.find(slot_index);
    if (it == tag_moves_.end() || it->second.to != spool_id) {
        return false;
    }
    const TagMove move = it->second;
    tag_moves_.erase(it);
    const AmsBackend* backend = get_backend();
    if (!tag_pairings_ || backend == nullptr ||
        tag_pairing_tracker_.lane_uid(slot_index) != move.uid ||
        backend->get_slot_info(slot_index).spoolman_id != spool_id ||
        tag_pairing_tracker_.paired_spool(move.uid) == spool_id) {
        return false;
    }
    store_tag_pairing(slot_index, move.uid, spool_id);
    return true;
}

void AmsState::restore_tag_pairing(int slot_index, int undone_spool) {
    const auto it = tag_undos_.find(slot_index);
    if (it == tag_undos_.end()) {
        return;
    }
    const TagUndo undo = it->second;
    tag_undos_.erase(it);
    if (undo.pick != undone_spool || tag_pairing_tracker_.lane_uid(slot_index) != undo.uid ||
        tag_pairing_tracker_.paired_spool(undo.uid) != undo.pick) {
        return;
    }
    if (undo.prior > 0) {
        write_tag_pairing(slot_index, undo.uid, undo.prior);
        return;
    }
    // The store is asked first: a pairing someone else moved since is not this pick's to remove.
    auto tok = async_lifetime_.token();
    const unsigned generation = tag_pairings_generation_;
    const std::string uid = undo.uid;
    const int pick = undo.pick;
    tag_pairings_->lookup(
        uid, [tok, uid, pick, generation, slot_index](const helix::ams::TagPairingLookup& lookup) {
            tok.defer("AmsState::tag_unpair", [uid, pick, generation, slot_index, lookup]() {
                auto& ams = AmsState::instance();
                if (generation != ams.tag_pairings_generation_ || !lookup.answered) {
                    return;
                }
                if (lookup.spool_id != pick) {
                    ams.tag_pairing_tracker_.finish_lookup(uid, lookup);
                    return;
                }
                ams.tag_pairing_tracker_.paired(uid, 0);
                spdlog::info("[AMS State] Slot {} tag {} unpaired", slot_index, uid);
                ams.tag_pairings_->unpair(
                    uid, [tok = ams.async_lifetime_.token(), uid,
                          generation](helix::ams::PairResult result, const std::string& err) {
                        if (result == helix::ams::PairResult::Done) {
                            return;
                        }
                        spdlog::warn("[AMS State] Tag {} not unpaired: {}", uid, err);
                        tok.defer("AmsState::tag_unpair_failed", [uid, generation]() {
                            if (generation == AmsState::instance().tag_pairings_generation_) {
                                AmsState::instance().tag_pairing_tracker_.pair_failed(uid);
                            }
                        });
                    });
            });
        });
}

void AmsState::store_tag_pairing(int slot_index, const std::string& uid, int spool_id) {
    tag_undos_[slot_index] =
        TagUndo{uid, tag_pairing_tracker_.paired_spool(uid).value_or(0), spool_id};
    write_tag_pairing(slot_index, uid, spool_id);
}

void AmsState::write_tag_pairing(int slot_index, const std::string& uid, int spool_id) {
    helix::usage::count(helix::usage::Action::SpoolTagPaired);
    tag_pairing_tracker_.paired(uid, spool_id);
    spdlog::info("[AMS State] Slot {} tag {} paired with Spoolman spool {}", slot_index, uid,
                 spool_id);
    auto tok = async_lifetime_.token();
    const unsigned generation = tag_pairings_generation_;
    tag_pairings_->pair(
        uid, spool_id,
        [tok, uid, spool_id, generation](helix::ams::PairResult result, const std::string& err) {
            if (result == helix::ams::PairResult::Done) {
                return;
            }
            const bool conflict = result == helix::ams::PairResult::Conflict;
            // The lane keeps the pick either way; only the pairing is not kept.
            spdlog::warn("[AMS State] Tag {} not paired with Spoolman spool {}{}: {}", uid,
                         spool_id, conflict ? " (Spoolman links the tag elsewhere)" : "", err);
            tok.defer("AmsState::tag_pairing_not_stored", [uid, conflict, generation]() {
                if (generation != AmsState::instance().tag_pairings_generation_) {
                    return;
                }
                auto& tracker = AmsState::instance().tag_pairing_tracker_;
                if (conflict) {
                    tracker.pair_conflict(uid);
                } else {
                    tracker.pair_failed(uid);
                }
            });
        });
}

void AmsState::finish_tag_spool_link(int slot_index, int spool_id,
                                     const std::optional<SpoolInfo>& spool) {
    assert_main_thread();
    // The tag changed or the lane emptied while the lookup ran.
    if (!tag_link_tracker_.wants(slot_index, spool_id)) {
        return;
    }
    const bool inserted = tag_link_tracker_.want_is_insert(slot_index);
    tag_link_tracker_.settle(slot_index, spool_id);
    AmsBackend* backend = get_backend();
    if (!backend) {
        return;
    }
    const std::string lane =
        helix::ui::active_tool_lane_label(helix::lane_noun_for(*backend, slot_index), slot_index);
    if (!spool) {
        // A spool seated across a restart warned when it was put in.
        if (!inserted) {
            spdlog::info("[AMS State] Slot {} tag names Spoolman spool {}, which doesn't exist",
                         slot_index, spool_id);
            return;
        }
        NOTIFY_WARNING(lv_tr("{}: the tag names Spoolman spool #{}, which doesn't exist"), lane,
                       spool_id);
        return;
    }
    const SpoolLink link = link_spool_to_slot(slot_index, *spool);
    if (!link.error.success() && !link.error.partially_applied) {
        spdlog::warn("[AMS State] Slot {} could not be linked to Spoolman spool {} from its "
                     "tag: {}",
                     slot_index, spool_id, link.error.technical_msg);
        return;
    }
    NOTIFY_INFO(lv_tr("{} linked to Spoolman spool #{} from its tag"), lane, spool_id);
}

int AmsState::path_lane_motion_value(const AmsSystemInfo& info) {
    for (int i = 0; i < info.total_slots; ++i) {
        const SlotInfo* slot = info.get_slot_global(i);
        if (slot && slot->motion != LaneMotion::None)
            return i * 3 + static_cast<int>(slot->motion);
    }
    return -1;
}
} // namespace helix
