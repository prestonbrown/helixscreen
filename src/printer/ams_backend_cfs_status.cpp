// SPDX-License-Identifier: GPL-3.0-or-later
#if HELIX_HAS_CFS

// AmsBackendCfs status: a `box` frame and its sibling objects applied to the system it describes.

#include "ams_backend_cfs.h"
#include "ams_backend_cfs_internal.h"
#include "cfs_status_parse.h"
#include "filament_catalog.h"
#include "filament_op_dispatch.h"
#include "filament_variants.h"
#include "i_moonraker_api.h"
#include "json_utils.h"
#include "lane_source_store.h"
#include "lvgl.h"
#include "moonraker_error.h"
#include "notice.h"
#include "print_lifecycle_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "translation_loader.h"
#include "unit_conversions.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>

#include "hv/json.hpp"

namespace helix::printer {

void AmsBackendCfs::handle_status(const nlohmann::json& params) {
    bool changed = false;
    // unit number -> bay bitmask, filled under mutex_ and dispatched after it.
    std::map<int, int> insert_probes;

    // Main thread, so the subject can be read here. With no API the lifecycle is unknown and holds
    // nothing.
    bool print_holds_machine = false;
    if (api_) {
        print_holds_machine =
            job_holds_machine(api_->printer_state().print_state().get_print_lifecycle());
    }

    // Everything below reads what the firmware said, not the derived LOADED stamp.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        clear_seated_slot_stamp_locked();
    }

    if (const json* box = helix::json_util::find_object(params, "box")) {
        handle_box_frame(*box, print_holds_machine, insert_probes);
        // Partial updates (measuring_wheel, etc.) change no state but still
        // re-pump the downstream sync.
        changed = true;
    }

    // The firmware does not read a tag on insert, so an inserted spool stays "unknown" (#1077).
    // BOX_INFO_REFRESH does the whole sequence: a read alone, without its pre-load, reads nothing
    // (CREALITY_CFS_K2_INTERNALS.md). The new fingerprint then clears a stale record by itself.
    for (const auto& [unit, mask] : insert_probes) {
        spdlog::info("{} Bay insert on unit {} (NUM={}) — refreshing RFID", backend_log_tag(), unit,
                     mask);
        execute_gcode("BOX_INFO_REFRESH ADDR=" + std::to_string(unit) +
                      " NUM=" + std::to_string(mask));
    }

    if (const auto sensor = cfs::parse_filament_sensor(params)) {
        apply_filament_sensor(*sensor);
        changed = true;
    }

    if (const auto extruder = cfs::parse_extruder(params)) {
        // Extruder telemetry is high-frequency; only emit when action actually
        // moved, otherwise we'd thrash the UI on every temp tick.
        if (apply_extruder_telemetry(*extruder)) {
            changed = true;
        }
    }

    if (const auto motor = cfs::parse_motor_control(params)) {
        apply_motor_control(*motor);
        changed = true;
    }

    // The bay letter and the toolhead switch often come in separate frames, so what needs both is
    // settled after either.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        apply_seated_slot_stamp_locked();
        derive_stock_bypass_locked();
    }

    if (changed) {
        emit_event(EVENT_STATE_CHANGED);
    }
}

void AmsBackendCfs::handle_box_frame(const nlohmann::json& reported, bool print_holds_machine,
                                     std::map<int, int>& insert_probes) {
    spdlog::trace("[AMS CFS] Received box data with {} keys", reported.size());

    // A versioned flat box mirrors its trays as T{n} objects. Only a stock box sends `map`,
    // `filament` or `auto_refill`, so a frame with one is a change of firmware.
    const bool mirrors_trays =
        (is_versioned_flat(reported) || is_versioned_flat(flat_box_state_)) &&
        !helix::json_util::has_member(reported, "map") &&
        !helix::json_util::has_member(reported, "filament") &&
        !helix::json_util::has_member(reported, "auto_refill");
    nlohmann::json own_fields;
    if (mirrors_trays) {
        own_fields = reported;
        for (int n = 1; n <= 4; ++n) {
            own_fields.erase("T" + std::to_string(n));
        }
    }
    const nlohmann::json& box = mirrors_trays ? own_fields : reported;

    // The module sends `operation` whole whenever it changes, null between
    // commands; a frame without the key leaves it as it was.
    if (const auto* operation = helix::json_util::find_member(box, "operation")) {
        apply_box_operation(*operation);
    }

    // 1 with no filament at the box gate (before a load, after a runout), 0 while it feeds.
    if (const auto filament_useup = helix::json_util::read_field<int>(box, "filament_useup")) {
        int useup = *filament_useup;
        if (useup != last_filament_useup_) {
            // The top-level fields, which are ints, not a unit's `filament` letter.
            spdlog::debug("[AMS CFS] filament_useup {} -> {} (box.filament={}, "
                          "auto_refill={}, enable={})",
                          last_filament_useup_, useup,
                          helix::json_util::safe_int(box, "filament", -1),
                          helix::json_util::safe_int(box, "auto_refill", -1),
                          helix::json_util::safe_int(box, "enable", -1));
            const int prev_useup = last_filament_useup_;
            last_filament_useup_ = useup;
            if (prev_useup == 0 && useup == 1) {
                box_fault_reported_ = true;
            }

            bool toolhead_has_filament = false;
            std::string slot_name;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                toolhead_has_filament = filament_sensor_seen_ && last_filament_detected_;
                slot_name = CfsMaterialDb::slot_to_tnn(system_info_.current_slot);
            }
            if (box_runout_needs_notice(prev_useup, useup, print_holds_machine,
                                        toolhead_has_filament)) {
                spdlog::info("[AMS CFS] box ran out of filament on {} mid-job; toolhead still fed",
                             slot_name.empty() ? "?" : slot_name);
                const std::string msg =
                    slot_name.empty()
                        ? std::string(lv_tr("The CFS ran out of filament. Printing continues on "
                                            "what is left in the tube."))
                        : fmt::format(fmt::runtime(lv_tr("The CFS ran out of filament in {}. "
                                                         "Printing continues on what is left "
                                                         "in the tube.")),
                                      slot_name);
                // handle_status runs on the main thread, where the UI subscriber shows the notice.
                publish_notice({NoticeSeverity::WARNING, msg, 10000});
            }
        }
    }

    const auto shape = cfs::classify_box_frame(box);
    const bool has_unit_data = shape.has_unit_data;
    // `slots` or a T{n} unit names the frame's schema; a frame with neither is a delta of the last
    // one. A box speaking stock again takes back the model's own dialect.
    if (has_unit_data && schema_ != CfsSchema::Stock) {
        schema_ = CfsSchema::Stock;
        if (macro_variant_ == CfsMacroVariant::Fork) {
            macro_variant_ = model_macro_variant_;
        }
        fork_select_slot_ = false;
        fork_print_map_ = false;
        fork_box_links_ = false;
        box_api_revision_ = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            drop_box_operation_locked();
        }
        spdlog::info("[AMS CFS] Stock box schema reported, flat state dropped");
    }
    const bool is_flat =
        detect_schema(box) == CfsSchema::Flat || (schema_ == CfsSchema::Flat && !has_unit_data);
    const bool is_full_update = shape.has_top_level || has_unit_data || is_flat;

    // The parse reads every frame merged. A stock frame may name only the unit fields that changed,
    // so it merges recursively. Klipper sends each changed flat field whole, so it replaces the old
    // one: merging would keep a deleted `materials` entry and drop an explicit null.
    if (is_flat) {
        if (!stock_box_state_.empty()) {
            stock_box_state_ = nlohmann::json::object();
        }
        if (!flat_box_state_.is_object()) {
            flat_box_state_ = nlohmann::json::object();
        }
        helix::json_util::for_each_member(box,
                                          [&](const std::string& key, const nlohmann::json& value) {
                                              flat_box_state_[key] = value;
                                          });
    } else {
        if (!flat_box_state_.empty()) {
            flat_box_state_ = nlohmann::json::object();
        }
        if (!stock_box_state_.is_object()) {
            stock_box_state_ = nlohmann::json::object();
        }
        stock_box_state_.merge_patch(box);
    }
    const nlohmann::json& state = is_flat ? flat_box_state_ : stock_box_state_;
    if (is_flat) {
        box_api_revision_ = fork_api_revision(state);
    }

    if (is_flat && schema_ != CfsSchema::Flat) {
        schema_ = CfsSchema::Flat;
        // Select the command dialect from the explicit API version, not by
        // assuming every `slots[]` payload implements the same commands.
        if (detect_fork_dialect(state)) {
            macro_variant_ = CfsMacroVariant::Fork;
            spdlog::info("[AMS CFS] Flat box schema + fork dialect detected "
                         "(community box.py, API v{}) — Fork control enabled",
                         helix::json_util::safe_int(state, "api_version", 0));
        } else {
            spdlog::warn("[AMS CFS] Flat box schema without a supported API version — "
                         "slot display active, control paths disabled (no verified "
                         "command dialect)");
        }
    }

    if (is_flat && macro_variant_ == CfsMacroVariant::Fork) {
        const bool select_slot = fork_has_print_mapping(state);
        if (fork_select_slot_.exchange(select_slot) != select_slot) {
            spdlog::info("[AMS CFS] Fork print mapping {} (API revision {}): manual loads "
                         "send {}",
                         select_slot ? "present" : "absent", fork_api_revision(state),
                         select_slot ? "BOX_SELECT_SLOT" : "T<n>");
        }
        fork_box_links_ = fork_api_revision(state) >= 2 &&
                          helix::json_util::find_array(state, "boxes") != nullptr;
        const bool print_map = fork_has_print_map(state);
        if (fork_print_map_.exchange(print_map) != print_map) {
            spdlog::info("[AMS CFS] Fork BOX_PRINT_MAP {} (API revision {}): tool remap {}",
                         print_map ? "present" : "absent", fork_api_revision(state),
                         print_map ? "sent before each print" : "unavailable");
        }
    }

    if (const auto* flag = helix::json_util::find_member(state, "unload_after_print_enabled")) {
        const int unload = helix::json_util::as_bool(*flag, true) ? 1 : 0;
        if (unload_after_print_.exchange(unload) != unload) {
            spdlog::info("[AMS CFS] Firmware unload after print: {}", unload ? "on" : "off");
        }
    }

    // Partial updates (measuring_wheel, etc.): skip — don't touch state.
    // A flat session has nothing to parse until the box has stated its slots.
    if (!is_full_update || (is_flat && detect_schema(state) != CfsSchema::Flat)) {
        return;
    }

    if (is_flat) {
        watch_flat_runout_episode(state);
    } else {
        flat_runout_open_ = false;
    }

    // A copy, since an edit writes it on the UI thread and the parse runs without the lock.
    std::unordered_map<int, std::string> own_labels;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        own_labels = pushed_material_codes_;
    }
    auto new_info = parse_box_status(state, &own_labels);

    BoxFrame frame;
    for (const auto& unit : new_info.units) {
        for (const auto& slot : unit.slots) {
            if (helix::ams::lane_sources(lane_id(slot.global_index)).pending.has_value()) {
                frame.edits_in_flight.insert(slot.global_index);
            }
        }
    }

    file_box_readings(new_info, state);

    frame.is_flat = is_flat;
    using helix::json_util::has_member;
    frame.states_refill_enable =
        has_member(box, "auto_refill") || (is_flat && has_member(box, "runout_swap_enabled"));
    frame.states_runout = has_member(box, "filament_useup") ||
                          (is_flat && flat_gate_filament_present(box).has_value());
    frame.states_runout_plan = is_flat && has_member(box, "runout");
    if (frame.states_runout_plan) {
        frame.flat_runout_edges = parse_flat_runout_edges(state);
    }
    frame.bus_state = helix::json_util::safe_string(state, "state", "");
    frame.box_fault = is_flat ? cfs::parse_fatal_box_fault(state) : std::nullopt;
    frame.bay_venders = cfs::parse_bay_venders(box);
    frame.has_unit_data = has_unit_data;
    frame.print_holds_machine = print_holds_machine;
    frame.insert_probes = &insert_probes;
    frame.new_info = std::move(new_info);

    // Payload reads happen before the lock; the values converge under it with
    // everything else below.
    frame.external_index = is_flat ? find_external_slot_index(state) : -1;
    frame.external_reading = is_flat ? find_external_slot_reading(state) : std::nullopt;

    // The box's own word on the mapping: a remap comes back as a one-key delta in about 0.7 s. It
    // confirms a restore, which the optimistic write cannot (#1270).
    if (helix::json_util::find_object(box, "map")) {
        ++firmware_map_generation_;
    }

    // Merged under mutex_ later.
    frame.observed_codes =
        collect_observed_material_codes(box, *FilamentCatalog::load_codes_cached("cfs"));

    // A bay this frame did not describe has none, which changes nothing.
    auto& observed_uids = frame.observed_uids;
    if (is_flat) {
        // The parse's own numbering, so a fingerprint cannot land on another bay than its spool.
        const auto bay_indices = flat_bay_indices(box);
        auto* slots_it = helix::json_util::find_array(box, "slots");
        if (slots_it != nullptr) {
            size_t bay_ordinal = 0;
            for (const auto& slot_json : *slots_it) {
                if (!slot_json.is_object() ||
                    helix::json_util::safe_bool(slot_json, "external", false)) {
                    continue;
                }
                if (bay_ordinal >= bay_indices.size()) {
                    break;
                }
                observed_uids[bay_indices[bay_ordinal++]] = build_cfs_flat_slot_uid(slot_json);
            }
        }
    } else {
        for (int n = 1; n <= 4; ++n) {
            std::string key = "T" + std::to_string(n);
            const json* unit_obj = helix::json_util::find_object(box, key.c_str());
            if (!unit_obj)
                continue;
            const auto& unit_json = *unit_obj;
            std::string state = helix::json_util::safe_string(unit_json, "state", "None");
            if (state == "None" || state == "-1")
                continue;
            for (int i = 0; i < 4; ++i) {
                int global_idx = (n - 1) * 4 + i;
                observed_uids[global_idx] = build_cfs_slot_uid(unit_json, i);
            }
        }
    }
    std::lock_guard<std::mutex> lock(mutex_);
    apply_box_frame_locked(frame);
}

void AmsBackendCfs::apply_box_frame_locked(BoxFrame& f) {
    // Insert-if-absent so a key's first-observed code stays stable.
    for (const auto& [k, v] : f.observed_codes.by_id)
        observed_material_id_codes_.emplace(k, v);
    for (const auto& [k, v] : f.observed_codes.by_brand_type)
        observed_material_codes_.emplace(k, v);
    for (const auto& [k, v] : f.observed_codes.by_type)
        observed_material_type_codes_.emplace(k, v);

    apply_box_units_locked(f);

    // Sent by the caller, without the lock.
    *f.insert_probes = collect_insert_probes_locked(f.bay_venders);

    converge_box_bypass_locked(f);
    // Every frame parses the merged box, so its clog detector is whole. A stock
    // box has none, which clears what a flat session left.
    system_info_.encoder_info = f.new_info.encoder_info;
    const bool runout_field_present = apply_box_runout_locked(f);
    gate_insert_probes_locked(f);
    apply_box_active_slot_locked(f);

    // After the active slot, which names the lane that ran out, and before the lanes, which drop
    // its link (#1390).
    if (runout_field_present) {
        update_runout_episode_locked();
    }

    converge_box_lanes_locked(f);
    apply_box_fault_locked(f);
}

void AmsBackendCfs::apply_box_units_locked(BoxFrame& f) {
    const bool is_flat = f.is_flat;
    AmsSystemInfo& new_info = f.new_info;

    // Whether or not a unit is up: the box sends the bit once, often before any unit has answered,
    // and again only when it changes. A frame without it says nothing.
    if (f.states_refill_enable) {
        system_info_.endless_spool_enabled = new_info.endless_spool_enabled;
        endless_spool_enable_reported_ = true;
    }

    // "None" is the box before discovery, which says nothing of the bus: the last reading stands.
    if (is_flat || f.bus_state == "connect") {
        bus_reported_empty_ = false;
    } else if (f.bus_state == "disconnect") {
        bus_reported_empty_ = true;
    }

    if (!new_info.units.empty()) {
        system_info_.units = std::move(new_info.units);
        system_info_.total_slots = new_info.total_slots;
        system_info_.tool_to_slot_map = std::move(new_info.tool_to_slot_map);
        // Only a frame that states the grouping replaces it, or a delta would turn OnWithoutBackup
        // back into On. A flat box never states one, so changing to it clears it. The flat swap
        // plan follows the same rule: absent keeps it, null clears it.
        if (is_flat) {
            system_info_.endless_spool_group_ids.clear();
            system_info_.endless_spool_groups_reported = false;
            if (f.states_runout_plan) {
                flat_backup_edges_ = std::move(f.flat_runout_edges);
            }
        } else {
            flat_backup_edges_.reset();
            if (new_info.endless_spool_groups_reported) {
                system_info_.endless_spool_group_ids = std::move(new_info.endless_spool_group_ids);
                system_info_.endless_spool_groups_reported = true;
            }
        }
    }

    converge_external_spool_only_locked();
}

bool AmsBackendCfs::converge_external_spool_only_locked() {
    // Stock firmware publishes `box` with no CFS attached too, as "disconnect" (#1904). One with a
    // CFS says the same until discovery reaches its unit, so while printer.cfg registers a unit the
    // frames decide nothing before kRegisteredUnitSettle (#1933). A unit once seen keeps its place
    // in the list.
    const bool bus_settled = unit_registration_ == UnitRegistration::None || unit_settle_expired_;
    const bool bus_empty = bus_reported_empty_ && system_info_.units.empty();
    const bool external_spool_only = bus_empty && bus_settled;
    if (bus_empty && !bus_settled && !empty_bus_wait_logged_) {
        empty_bus_wait_logged_ = true;
        spdlog::debug("[AMS CFS] Empty bus reported; waiting for {} unit",
                      unit_registration_ == UnitRegistration::Registered ? "the registered"
                                                                         : "printer.cfg on any");
    }
    if (system_info_.external_spool_only == external_spool_only) {
        return false;
    }
    spdlog::info("[AMS CFS] external_spool_only {} -> {} ({})", system_info_.external_spool_only,
                 external_spool_only,
                 external_spool_only ? "no CFS unit on the bus" : "a CFS unit is connected");
    system_info_.external_spool_only = external_spool_only;
    // The sentinel stood for "the only path is loaded"; with a unit up it
    // is the declaration's to claim, and nothing has declared it.
    if (!external_spool_only && !bypass_declared_ &&
        system_info_.current_slot == helix::ui::kExternalSpoolSlot) {
        system_info_.current_slot = -1;
        system_info_.current_tool = -1;
    }
    return true;
}

void AmsBackendCfs::converge_stock_supports_bypass_locked() {
    if (system_info_.supports_bypass != system_info_.external_spool_only) {
        return;
    }
    // With no unit there is nothing to bypass: the external spool is the
    // only path, so the toggle would have no other side.
    const bool stock_bypass = !system_info_.external_spool_only;
    spdlog::info("[AMS CFS] supports_bypass -> {} (stock: {})", stock_bypass,
                 stock_bypass ? "external holder + toolhead sensor rule"
                              : "external spool only, no unit");
    system_info_.supports_bypass = stock_bypass;
}

void AmsBackendCfs::refresh_external_spool_only() {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        changed = converge_external_spool_only_locked();
        if (changed && schema_ != CfsSchema::Flat) {
            converge_stock_supports_bypass_locked();
            derive_stock_bypass_locked();
        }
    }
    if (changed) {
        emit_event(EVENT_STATE_CHANGED);
    }
}

void AmsBackendCfs::begin_unit_settle() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        unit_settle_expired_ = false;
        empty_bus_wait_logged_ = false;
    }
    // The guard cancels the timer when the backend is destroyed.
    if (lv_is_initialized()) {
        unit_settle_timer_.reset(lv_timer_create(
            [](lv_timer_t* timer) {
                static_cast<AmsBackendCfs*>(lv_timer_get_user_data(timer))->finish_unit_settle();
            },
            static_cast<uint32_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(kRegisteredUnitSettle)
                    .count()),
            this));
        lv_timer_set_repeat_count(unit_settle_timer_.get(), 1);
    }
    if (!client_) {
        return;
    }
    // configfile has no sub-field selector in Moonraker: this is the whole
    // resolved config, once per settle window.
    const nlohmann::json params = helix::json_util::configfile_params({"settings"});
    client_->send_jsonrpc(
        "printer.objects.query", params,
        [this, token = lifetime_.token()](const nlohmann::json& response) {
            // WS thread: parse only.
            const nlohmann::json* settings = nullptr;
            if (const auto* result = helix::json_util::find_member(response, "result")) {
                if (const auto* status = helix::json_util::find_member(*result, "status")) {
                    if (const auto* cfg = helix::json_util::find_member(*status, "configfile")) {
                        settings = helix::json_util::find_member(*cfg, "settings");
                    }
                }
            }
            const UnitRegistration registration = settings && cfs::has_registered_unit(*settings)
                                                      ? UnitRegistration::Registered
                                                      : UnitRegistration::None;
            const std::optional<ChuteWiperLine> wiper =
                settings ? cfs::parse_chute_wiper(*settings) : std::nullopt;
            const bool chute = settings && cfs::has_chute_extrude_pos(*settings);
            const std::optional<bool> cut =
                settings ? cfs::has_cut_position(*settings) : std::nullopt;
            token.defer("AmsBackendCfs::unit_registration",
                        [this, registration, wiper, chute, cut]() {
                            apply_chute_config(wiper, chute);
                            {
                                std::lock_guard<std::mutex> lock(mutex_);
                                configured_cut_position_ = cut;
                            }
                            apply_unit_registration(registration);
                        });
        },
        [this, token = lifetime_.token()](const MoonrakerError& err) {
            spdlog::warn("[AMS CFS] configfile query failed, no registered unit assumed: {}",
                         err.message);
            token.defer("AmsBackendCfs::unit_registration_failed",
                        [this]() { apply_unit_registration(UnitRegistration::None); });
        });
}

void AmsBackendCfs::apply_unit_registration(UnitRegistration registration) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        unit_registration_ = registration;
    }
    spdlog::info("[AMS CFS] printer.cfg {} a CFS unit",
                 registration == UnitRegistration::Registered ? "registers" : "registers no");
    refresh_external_spool_only();
}

void AmsBackendCfs::finish_unit_settle() {
    // Cancelling is safe from inside the timer's own callback.
    unit_settle_timer_.reset();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        unit_settle_expired_ = true;
    }
    refresh_external_spool_only();
}

void AmsBackendCfs::converge_box_bypass_locked(BoxFrame& f) {
    const bool is_flat = f.is_flat;
    const int external_index = f.external_index;
    const AmsSystemInfo& new_info = f.new_info;

    // A flat box has bypass only in the Fork dialect with an external entry to select. A stock box
    // has it once a unit is attached: every such machine pairs a holder with the toolhead switch.
    external_spool_reading_ = f.external_reading;
    if (is_flat) {
        external_slot_index_ = external_index;
        // Only stock keeps a declaration.
        bypass_declared_ = false;
        const bool fork_bypass =
            macro_variant_ == CfsMacroVariant::Fork && external_slot_index_ >= 0;
        if (system_info_.supports_bypass != fork_bypass) {
            spdlog::info("[AMS CFS] supports_bypass {} -> {} (flat, fork dialect={}, "
                         "external slot index={})",
                         system_info_.supports_bypass, fork_bypass,
                         macro_variant_ == CfsMacroVariant::Fork, external_slot_index_);
            system_info_.supports_bypass = fork_bypass;
        }
    } else {
        converge_stock_supports_bypass_locked();
    }

    // A bay named active means the CFS took the feed back. `enable` does not: on a K2 Plus it
    // returned to 1 by itself across a restart, with the external spool still feeding.
    if (bypass_declared_ && new_info.current_slot >= 0) {
        bypass_declared_ = false;
        persist_bypass_declared_locked(false);
        spdlog::info("[AMS CFS] Bypass declaration dropped — bay {} is loaded, the "
                     "CFS has the feed back",
                     new_info.current_slot);
    }
}

bool AmsBackendCfs::apply_box_runout_locked(BoxFrame& f) {
    const AmsSystemInfo& new_info = f.new_info;

    // filament_loaded is not set here: box.filament is a selection, and only the toolhead switch
    // says whether filament arrived.

    // A frame without a reading leaves the latch alone.
    if (f.states_runout) {
        system_info_.filament_runout = new_info.filament_runout;
    }
    return f.states_runout;
}

void AmsBackendCfs::gate_insert_probes_locked(BoxFrame& f) {
    auto& insert_probes = *f.insert_probes;
    const bool print_holds_machine = f.print_holds_machine;

    // A busy box answers a tag read with key843 and pins the bay's remain_len at 255 (#1387), so a
    // probe waits for the first idle frame and is then sent once. Busy is the runout latch or a
    // print holding the machine; the action says nothing of a pause.
    if (!insert_probes.empty() || !deferred_probes_.empty()) {
        if (system_info_.filament_runout || print_holds_machine) {
            if (!insert_probes.empty()) {
                for (const auto& [unit, mask] : insert_probes)
                    deferred_probes_[unit] |= mask;
                spdlog::debug("{} Box busy (runout={} print_holds={}) - deferring "
                              "RFID insert probe",
                              backend_log_tag(), system_info_.filament_runout, print_holds_machine);
                insert_probes.clear();
            }
        } else {
            // A bay emptied meanwhile has nothing left to probe.
            for (const auto& [unit, mask] : deferred_probes_) {
                int live_mask = 0;
                for (int bay = 0; bay < 4; ++bay) {
                    if ((mask & (1 << bay)) == 0) {
                        continue;
                    }
                    auto occupied = bay_occupied_.find((unit - 1) * 4 + bay);
                    if (occupied != bay_occupied_.end() && occupied->second) {
                        live_mask |= (1 << bay);
                    }
                }
                if (live_mask != 0) {
                    insert_probes[unit] |= live_mask;
                }
            }
            deferred_probes_.clear();
        }
    }
}

void AmsBackendCfs::apply_box_active_slot_locked(BoxFrame& f) {
    const bool is_flat = f.is_flat;
    const bool has_unit_data = f.has_unit_data;
    const AmsSystemInfo& new_info = f.new_info;

    // From a unit's own `filament` letter, so only a frame with units may clear it; box.filament is
    // a selection that goes stale. -2 is a flat box feeding its external slot.
    if (new_info.current_slot >= 0 || new_info.current_slot == -2) {
        system_info_.current_slot = new_info.current_slot;
        system_info_.current_tool = new_info.current_tool;
    } else if ((has_unit_data || is_flat) && !keeps_optimistic_slot_locked()) {
        system_info_.current_slot = -1;
        system_info_.current_tool = -1;
    }
}

void AmsBackendCfs::apply_filament_sensor(const cfs::FilamentSensorDelta& sensor) {
    // null until the sensor's first reading, which is no reading, not "no filament".
    if (!sensor.filament_detected) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const bool detected = *sensor.filament_detected;
    system_info_.filament_loaded = detected;

    // The switch trips when the feed arrives, about 3 minutes before the purge ends, so it does not
    // end a load.

    if (detected != last_filament_detected_) {
        on_filament_transition_locked(detected);
    }
    last_filament_detected_ = detected;
    filament_sensor_seen_ = true;
}

bool AmsBackendCfs::apply_extruder_telemetry(const cfs::ExtruderTempDelta& extruder) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (extruder.target_c) {
        last_extruder_target_deci_ = helix::units::to_decidegrees(*extruder.target_c);
    }
    if (extruder.temperature_c) {
        last_extruder_temp_deci_ = helix::units::to_decidegrees(*extruder.temperature_c);
    }
    const AmsAction before = system_info_.action;
    on_extruder_temp_change_locked(last_extruder_temp_deci_, last_extruder_target_deci_);
    return system_info_.action != before;
}

void AmsBackendCfs::apply_motor_control(const cfs::MotorControlDelta& motor) {
    if (motor.motor_ready) {
        std::lock_guard<std::mutex> lock(mutex_);
        motor_ready_ = *motor.motor_ready;
    }
}

void AmsBackendCfs::clear_seated_slot_stamp_locked() {
    // Caller holds mutex_.
    if (seated_stamp_slot_ < 0) {
        return;
    }

    SlotInfo* slot = system_info_.get_slot_global(seated_stamp_slot_);
    // A rebuilt slot vector has already written firmware truth here, so the
    // saved status is stale — only restore over a stamp we can still see.
    if (slot != nullptr && slot->status == SlotStatus::LOADED) {
        slot->status = seated_stamp_prev_;
    }

    seated_stamp_slot_ = -1;
    seated_stamp_prev_ = SlotStatus::UNKNOWN;
}

void AmsBackendCfs::apply_seated_slot_stamp_locked() {
    // Caller holds mutex_.
    clear_seated_slot_stamp_locked();

    // The box names a bay it has only selected or, on a K1, staged in the cassette (#968), so the
    // seat needs the toolhead switch too.
    if (!system_info_.filament_loaded || system_info_.current_slot < 0) {
        return;
    }

    SlotInfo* slot = system_info_.get_slot_global(system_info_.current_slot);
    if (slot == nullptr) {
        return;
    }

    seated_stamp_slot_ = system_info_.current_slot;
    seated_stamp_prev_ = slot->status;
    slot->status = SlotStatus::LOADED;
}

void AmsBackendCfs::derive_stock_bypass_locked() {
    // Filament at the toolhead with no active bay is also what a box shows when it drops its lane
    // report with filament still threaded (#1199), so only the user's declaration, or a bus with no
    // unit, makes it the external spool. A flat box reports that slot itself. Mid-action the rise
    // is the bay's own feed.
    const bool armed =
        system_info_.external_spool_only || (bypass_declared_ && system_info_.supports_bypass);
    if (!armed || schema_ == CfsSchema::Flat || system_info_.action != AmsAction::IDLE) {
        return;
    }
    if (system_info_.filament_loaded && system_info_.current_slot == -1) {
        system_info_.current_slot = -2;
        system_info_.current_tool = -2;
        spdlog::info("[AMS CFS] Bypass engaged: toolhead filament with no active CFS lane");
    } else if (!system_info_.filament_loaded && system_info_.current_slot == -2) {
        system_info_.current_slot = -1;
        system_info_.current_tool = -1;
        spdlog::info("[AMS CFS] Bypass filament no longer detected");
    }
}

bool AmsBackendCfs::adopt_bypass_declaration_locked(bool declared, uint64_t read) {
    if (bypass_declared_unconfirmed_) {
        // A read issued after this client's write was acked saw that write or a
        // later one, so its answer stands even when it differs.
        const bool after_ack = bypass_write_acked_at_read_ && read > *bypass_write_acked_at_read_;
        if (*bypass_declared_unconfirmed_ != declared && !after_ack) {
            return false;
        }
        bypass_declared_unconfirmed_.reset();
        bypass_write_acked_at_read_.reset();
    }
    if (declared == bypass_declared_ || schema_ == CfsSchema::Flat) {
        return false;
    }
    spdlog::info("[AMS CFS] Bypass declaration {} in Moonraker", declared ? "made" : "withdrawn");
    bypass_declared_ = declared;
    derive_stock_bypass_locked();
    return true;
}

} // namespace helix::printer

#endif // HELIX_HAS_CFS
