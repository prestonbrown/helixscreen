// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_backend_mock.h"

#include "afc_defaults.h"
#include "ams_backend_happy_hare.h"
#include "ams_bypass_policy.h"
#include "display_numbering.h"
#include "filament_database.h"
#include "helix_thread.h"
#include "hh_defaults.h"
#include "lane_source_store.h"
#include "lane_translation.h"
#include "mock_persona.h"
#include "runtime_config.h"
#include "simulated_clock.h"
#include "translation_loader.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdlib>
#include <sstream>
#include <thread>

namespace helix {

// Sample filament colors for mock slots
namespace {
struct MockFilament {
    uint32_t color;
    const char* color_name;
    const char* material;
    const char* brand;
    float remaining_g; // matches MockSpoolmanServer::init_mock_spools()
    float total_g;
};

// Predefined sample filaments matching Spoolman mock spools 1-8 (moonraker_api_mock.cpp)
// IMPORTANT: Keep in sync with MockSpoolmanServer::init_mock_spools()
// (guarded by tests/unit/test_mock_spool_consistency.cpp)
constexpr MockFilament kSampleFilaments[] = {
    {0x1A1A2E, "Jet Black", "PLA", "Polymaker", 850.0f, 1000.0f},        // Spool #1
    {0x26DCD9, "Silk Blue", "Silk PLA", "eSUN", 750.0f, 1000.0f},        // Spool #2
    {0x00AEFF, "Pop Blue", "ASA", "Elegoo", 500.0f, 1000.0f},            // Spool #3
    {0xD20000, "Fire Engine Red", "ABS", "Flashforge", 100.0f, 1000.0f}, // Spool #4
    {0xF4E111, "Signal Yellow", "PETG", "Kingroon", 1000.0f, 1000.0f},   // Spool #5
    {0xE8E8E8, "Clear", "TPU", "Overture", 600.0f, 1000.0f},             // Spool #6
    {0x8A949E, "Gray ASA", "ASA", "Bambu Lab", 1000.0f, 1000.0f},        // Spool #7
    {0xA2AAAD, "PolyMax PC Grey", "PC", "Polymaker", 500.0f, 750.0f},    // Spool #8
};
constexpr int kNumSampleFilaments = sizeof(kSampleFilaments) / sizeof(kSampleFilaments[0]);

// Timing constants for realistic mode (milliseconds at 1x speed)
// These values simulate real AMS/MMU timing behavior
constexpr int kHeatingBaseMs = 3000;           // 3 seconds to heat nozzle
constexpr int kCuttingBaseMs = 2000;           // 2 seconds for filament cut
constexpr int kPurgingBaseMs = 3000;           // 3 seconds for purge after load
constexpr int kCheckingBaseMs = 1500;          // 1.5 seconds for recovery check
constexpr int kSelectingBaseMs = 1000;         // 1 second for slot/tool selection
constexpr int kSegmentAnimationBaseMs = 15000; // 15 seconds for full segment animation

// Variance factors (±percentage) for natural timing variation
constexpr float kHeatingVariance = 0.3f;    // ±30%
constexpr float kTipVariance = 0.2f;        // ±20%
constexpr float kLoadingVariance = 0.2f;    // ±20%
constexpr float kPurgingVariance = 0.2f;    // ±20%
constexpr float kCheckingVariance = 0.2f;   // ±20% (for recovery)
constexpr float kSelectingVariance = 0.15f; // ±15%
} // namespace

AmsBackendMock::AmsBackendMock(int slot_count) {
    // Up to one backend's block of lane ids, so a mock can exceed kAmsMaxSlots.
    slot_count = std::clamp(slot_count, 1, helix::ams::kLanesPerBackend);

    system_info_.type = AmsType::HAPPY_HARE;
    system_info_.type_name = "Happy Hare (Mock)";
    system_info_.version = "2.7.0-mock";
    system_info_.current_tool = -1;
    system_info_.current_slot = -1;
    system_info_.filament_loaded = false;
    system_info_.action = AmsAction::IDLE;
    system_info_.total_slots = slot_count;
    auto caps = helix::printer::afc_default_capabilities();
    system_info_.endless_spool_enabled = caps.supports_endless_spool;
    system_info_.supports_bypass = caps.supports_bypass;
    system_info_.supports_purge = caps.supports_purge;
    system_info_.tip_method = caps.tip_method;
    system_info_.has_hardware_bypass_sensor = false; // Mock default: virtual toggle

    std::vector<std::string> slot_names;
    slot_names.reserve(slot_count);
    for (int i = 0; i < slot_count; ++i) {
        slot_names.push_back(std::to_string(i));
    }
    slots_.initialize("Mock MMU", slot_names);

    for (int i = 0; i < slot_count; ++i) {
        auto* entry = slots_.get_mut(i);
        if (!entry)
            continue;

        entry->info.slot_index = i;
        entry->info.global_index = i;
        entry->info.status = SlotStatus::AVAILABLE;
        entry->info.mapped_tool = i;

        // Assign sample filament data (cycle through samples)
        const auto& sample = kSampleFilaments[i % kNumSampleFilaments];
        entry->info.color_rgb = sample.color;
        entry->info.color_name = sample.color_name;
        entry->info.material = sample.material;
        // No brand, for the same reason the AFC lanes carry none: Happy Hare's
        // gate map "has no concept of brand / spool_name / total weight / colour
        // name" (ams_backend_happy_hare.cpp), so a real lane's brand comes only
        // from the user's override store or the Spoolman identity cache -- never
        // from firmware. The vendor in kSampleFilaments is what Spoolman
        // supplies for these lanes, which is why the ids below line up with
        // init_mock_spools().

        // Mock Spoolman link — weights mirror init_mock_spools() so the slot
        // editor and Spoolman views agree (spec §9).
        entry->info.spoolman_id = i + 1;
        // Shaped like the real thing: apply_spool_to_slot() puts the Spoolman
        // filament name in spool_name, with the vendor and material in their
        // own fields. Seeding "Polymaker PLA" here makes mock mode render a
        // label real hardware never produces.
        entry->info.spool_name = sample.color_name;
        entry->info.total_weight_g = sample.total_g;
        entry->info.remaining_weight_g = sample.remaining_g;

        auto mat_info = filament::find_material(sample.material);
        if (mat_info) {
            entry->info.nozzle_temp_min = mat_info->nozzle_min;
            entry->info.nozzle_temp_max = mat_info->nozzle_max;
            entry->info.bed_temp = mat_info->bed_temp;
        } else {
            auto pla_info = filament::find_material("PLA");
            if (pla_info) {
                entry->info.nozzle_temp_min = pla_info->nozzle_min;
                entry->info.nozzle_temp_max = pla_info->nozzle_max;
                entry->info.bed_temp = pla_info->bed_temp;
            } else {
                entry->info.nozzle_temp_min = 190;
                entry->info.nozzle_temp_max = 220;
                entry->info.bed_temp = 60;
            }
        }
    }

    std::vector<int> tool_map(slot_count);
    for (int i = 0; i < slot_count; ++i) {
        tool_map[i] = i;
    }
    slots_.set_tool_map(tool_map);

    // Unit-level metadata stored in system_info_ for overlay
    AmsUnit unit_meta;
    unit_meta.unit_index = 0;
    unit_meta.name = "Mock MMU";
    unit_meta.slot_count = slot_count;
    unit_meta.first_slot_global_index = 0;
    unit_meta.connected = true;
    unit_meta.firmware_version = "mock-1.0";
    unit_meta.has_encoder = true;
    unit_meta.has_toolhead_sensor = true;
    unit_meta.has_slot_sensors = true;
    system_info_.units.push_back(unit_meta);

    // Mock sync feedback (proportional sensor, slight compression)
    system_info_.sync_feedback_state = "compressed";
    system_info_.system_buffer_motion = BufferMotion::Compressed;
    system_info_.sync_feedback_bias = 0.15f;
    system_info_.sync_feedback_bias_raw = 0.18f;
    system_info_.sync_feedback_flow_rate = 98.5f;
    system_info_.espooler_state = "assist";
    system_info_.spool_motor = SpoolMotorAction::Assisting;
    system_info_.sync_drive = true;

    // Mock encoder clog detection (auto mode, 85% flow, realistic headroom values)
    system_info_.clog_detection = 2; // Auto mode
    system_info_.encoder_flow_rate = 85;
    system_info_.encoder_info = {
        true,  // enabled
        85,    // flow_rate (%)
        2,     // detection_mode (auto)
        5.0f,  // desired_headroom (mm)
        12.4f, // detection_length (mm)
        8.0f,  // headroom (mm)
        4.2f,  // min_headroom (mm)
    };

    // Start with slot 0 loaded for realistic demo appearance
    if (slot_count > 0) {
        auto* entry = slots_.get_mut(0);
        if (entry) {
            entry->info.status = SlotStatus::LOADED;
        }
        system_info_.current_slot = 0;
        system_info_.current_tool = 0;
        system_info_.filament_loaded = true;
        filament_segment_ = PathSegment::NOZZLE;
    }

    // Make slot index 3 (4th slot) empty for realistic demo
    if (slot_count > 3) {
        auto* entry = slots_.get_mut(3);
        if (entry) {
            entry->info.status = SlotStatus::EMPTY;
        }
    }

    // Initialize default device sections/actions for Happy Hare mode (constructor default)
    mock_device_sections_ = helix::printer::hh_default_sections();
    mock_device_actions_ = helix::printer::hh_default_actions();

    spdlog::debug("[AmsBackendMock] Created with {} slots", slot_count);
}

AmsBackendMock::~AmsBackendMock() {
    shutdown_requested_ = true;
    dryer_stop_requested_ = true;
    shutdown_cv_.notify_all();
    wait_for_operation_thread();

    // Always join if joinable — the atomic flags are unreliable here because
    // threads clear them before exiting, but the thread object remains joinable.
    // Destroying a joinable std::thread calls std::terminate().
    if (scenario_thread_.joinable()) {
        scenario_thread_.join();
    }

    if (dryer_thread_.joinable()) {
        dryer_thread_.join();
    }

    // Don't call stop() - it would try to lock the mutex which may be invalid
    // during static destruction. The running_ flag doesn't matter at this point.
}

void AmsBackendMock::wait_for_operation_thread() {
    // Use atomic exchange to prevent double-join race condition
    // Only one caller can "win" the exchange and actually join
    if (operation_thread_running_.exchange(false)) {
        if (operation_thread_.joinable()) {
            operation_thread_.join();
        }
    }
}

AmsError AmsBackendMock::start() {
    bool should_emit = false;
    std::string scenario;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (running_) {
            return AmsErrorHelper::success();
        }

        running_ = true;
        should_emit = true;
        scenario = initial_state_scenario_;
        spdlog::debug("[AmsBackendMock] Started");
    }

    // Emit initial state event OUTSIDE the lock to avoid deadlock
    // (emit_event also acquires mutex_ to safely copy the callback)
    if (should_emit) {
        emit_event(EVENT_STATE_CHANGED);
    }

    // A rig can declare a cycle already under way (see set_environment_mode). It starts
    // here, not at configuration time: start_drying() spawns the simulation thread and
    // takes the same lock the rig is configured under.
    int pending_unit = -1;
    float pending_temp = 0.0f;
    int pending_duration = 0;
    int pending_elapsed = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pending_unit = pending_drying_unit_;
        pending_temp = pending_drying_temp_c_;
        pending_duration = pending_drying_duration_min_;
        pending_elapsed = pending_drying_elapsed_min_;
        pending_drying_unit_ = -1;
    }
    if (pending_unit >= 0) {
        set_dryer_initial_elapsed_min(pending_elapsed);
        start_drying(pending_temp, pending_duration, -1, pending_unit);
    }

    // Apply deferred state scenario (requires running_ = true)
    if (!scenario.empty() && scenario != "idle") {
        if (scenario == "error") {
            inject_mock_errors();
            spdlog::info("[AMS Mock] Applied initial state scenario: error");
        } else if (scenario == "loading") {
            set_realistic_mode(true);
            // Schedule a load after a short delay so the UI has time to initialize
            scenario_thread_running_ = true;
            scenario_thread_ = helix::make_thread([this]() {
                {
                    std::unique_lock<std::mutex> lk(shutdown_mutex_);
                    shutdown_cv_.wait_for(lk, std::chrono::milliseconds(500),
                                          [this] { return shutdown_requested_.load(); });
                }
                if (running_ && !shutdown_requested_) {
                    load_filament(1);
                }
                scenario_thread_running_ = false;
            });
            spdlog::info("[AMS Mock] Applied initial state scenario: loading");
        } else if (scenario == "bypass") {
            // Schedule bypass after a short delay so the UI has time to initialize
            scenario_thread_running_ = true;
            scenario_thread_ = helix::make_thread([this]() {
                {
                    std::unique_lock<std::mutex> lk(shutdown_mutex_);
                    shutdown_cv_.wait_for(lk, std::chrono::milliseconds(500),
                                          [this] { return shutdown_requested_.load(); });
                }
                if (running_ && !shutdown_requested_) {
                    // Bypass needs an empty toolhead on a persona that refuses
                    // it loaded, so the scenario unloads first.
                    if (unload_active_filament().success()) {
                        wait_for_operation_thread();
                    }
                    enable_bypass();
                }
                scenario_thread_running_ = false;
            });
            spdlog::info("[AMS Mock] Applied initial state scenario: bypass");
        } else if (scenario == "grade") {
            // EVERY lane holds a filled grade of PLA. Same compat group as
            // plain PLA, so FilamentMapper routes a PLA tool exactly as it did
            // before and the print-start grade pass is the only thing that
            // speaks up.
            //
            // All four rather than one on purpose: which lane a tool lands on
            // is decided by colour match and then by POSITIONAL fallback over
            // the file's full palette, so a single-tool file whose used tool is
            // T2 lands on lane 3, not lane 1. Pinning one lane would make the
            // scenario depend on which fixture is opened; filling every lane
            // makes it hold for any PLA file, whichever lane wins.
            {
                std::lock_guard<std::mutex> lock(mutex_);
                const auto mat = filament::find_material("PLA-CF");
                for (int i = 0; i < slots_.slot_count(); ++i) {
                    auto* entry = slots_.get_mut(i);
                    if (!entry) {
                        continue;
                    }
                    entry->info.material = "PLA-CF";
                    // Temperatures follow the material, as they do everywhere
                    // else a slot's filament changes; leaving PLA's numbers on
                    // a PLA-CF lane would make the dialog's own temperature
                    // block disagree with the material it names.
                    if (mat) {
                        entry->info.nozzle_temp_min = mat->nozzle_min;
                        entry->info.nozzle_temp_max = mat->nozzle_max;
                        entry->info.bed_temp = mat->bed_temp;
                    }
                }
            }
            emit_event(kEventSlotChanged);
            spdlog::info("[AMS Mock] Applied initial state scenario: grade (all lanes -> PLA-CF)");
        } else if (scenario == "finishes") {
            // One lane per swatch finish, and two multi-colour lanes, so every
            // surface that paints a spool shows each one. The finish comes from
            // the material or product name, the colour name is only a colour,
            // and the lanes are unlinked so no Spoolman record renames them.
            struct FinishLane {
                const char* material;
                const char* product;
                const char* color_name;
                uint32_t rgb;
                const char* multi;
            };
            static constexpr FinishLane kLanes[] = {
                {"Silk PLA", "Silk PLA", "Gold", 0xD4AF37, ""},
                {"Silk PLA", "Silk Tri-Colour", "Gold Silver Copper", 0xD4AF37,
                 "#D4AF37,#C0C0C0,#B87333"},
                {"PLA", "PLA Marble", "White", 0xE8E4DC, ""},
                {"PETG", "Galaxy PETG", "Black", 0x1C1C2A, ""},
                {"PLA Matte", "PLA Matte", "Charcoal", 0x3A3A3A, ""},
                {"PLA", "PLA Dual-Colour", "Red Blue", 0xE53935, "#E53935,#1E88E5"},
            };
            {
                std::lock_guard<std::mutex> lock(mutex_);
                for (int i = 0; i < slots_.slot_count(); ++i) {
                    auto* entry = slots_.get_mut(i);
                    if (!entry) {
                        continue;
                    }
                    const FinishLane& lane = kLanes[static_cast<size_t>(i) % std::size(kLanes)];
                    entry->info.material = lane.material;
                    entry->info.product_name = lane.product;
                    entry->info.color_name = lane.color_name;
                    entry->info.color_rgb = lane.rgb;
                    entry->info.multi_color_hexes = lane.multi;
                    set_spool_link(entry->info, LinkedSpool{});
                    entry->info.spool_name.clear();
                }
            }
            emit_event(kEventSlotChanged);
            spdlog::info("[AMS Mock] Applied initial state scenario: finishes");
        } else if (scenario == "multicolor") {
            // Lane 1 holds a three-color coaxial spool, lane 2 a three-color gradient and lane 3
            // a two-color coaxial one, each in its tube and on its spool.
            struct MultiLane {
                const char* color_name;
                uint32_t rgb;
                const char* multi;
                const char* mode;
            };
            static constexpr MultiLane kLanes[] = {
                {"Green Purple Red", 0x129153, "#129153,#6C2DA2,#C83D30", "coaxial"},
                {"Green Purple Red", 0x129153, "#129153,#6C2DA2,#C83D30", "gradient"},
                {"Red Blue", 0xE53935, "#E53935,#1E88E5", "coaxial"},
            };
            {
                std::lock_guard<std::mutex> lock(mutex_);
                for (int i = 0; i < slots_.slot_count(); ++i) {
                    auto* entry = slots_.get_mut(i);
                    if (!entry) {
                        continue;
                    }
                    const MultiLane& lane = kLanes[static_cast<size_t>(i) % std::size(kLanes)];
                    entry->info.material = "PLA";
                    entry->info.product_name = "PLA Multi-Color";
                    entry->info.color_name = lane.color_name;
                    entry->info.color_rgb = lane.rgb;
                    entry->info.multi_color_hexes = lane.multi;
                    entry->info.color_mode = lane.mode;
                    set_spool_link(entry->info, LinkedSpool{});
                    entry->info.spool_name.clear();
                }
            }
            emit_event(kEventSlotChanged);
            spdlog::info("[AMS Mock] Applied initial state scenario: multicolor");
        } else if (scenario == "translucent") {
            // The loaded lane holds a translucent red and the next a clear
            // filament, so every surface that paints a spool shows the
            // checkerboard beside opaque lanes. Unlinked, so no Spoolman record
            // repaints them.
            {
                std::lock_guard<std::mutex> lock(mutex_);
                const struct {
                    int slot;
                    const char* product;
                    const char* color_name;
                    uint32_t rgb;
                } kLanes[] = {{0, "PETG Translucent", "Red", 0xD32F2F},
                              {1, "PETG Clear", "Clear", 0xE8E8FF}};
                for (const auto& lane : kLanes) {
                    auto* entry = slots_.get_mut(lane.slot);
                    if (!entry) {
                        continue;
                    }
                    entry->info.material = "PETG";
                    entry->info.product_name = lane.product;
                    entry->info.color_name = lane.color_name;
                    entry->info.color_rgb = lane.rgb;
                    entry->info.multi_color_hexes.clear();
                    entry->info.translucent = true;
                    set_spool_link(entry->info, LinkedSpool{});
                    entry->info.spool_name.clear();
                }
            }
            emit_event(kEventSlotChanged);
            spdlog::info("[AMS Mock] Applied initial state scenario: translucent (slots 0, 1)");
        } else if (scenario == "feeder") {
            // Lane 3's filament waits at its feeder, short of its toolhead.
            set_slot_at_feeder(2);
            emit_event(kEventSlotChanged);
            spdlog::info("[AMS Mock] Applied initial state scenario: feeder (slot 2)");
        } else if (scenario == "blocked") {
            // A jammed lane with no error object, as the QIDI Box reports one.
            force_slot_status(1, SlotStatus::BLOCKED);
            emit_event(kEventSlotChanged);
            spdlog::info("[AMS Mock] Applied initial state scenario: blocked (slot 1)");
        } else if (scenario == "disconnected") {
            // The last unit is on the bus map but reports itself offline.
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (!system_info_.units.empty()) {
                    system_info_.units.back().connected = false;
                }
            }
            emit_event(EVENT_STATE_CHANGED);
            spdlog::info("[AMS Mock] Applied initial state scenario: disconnected (last unit)");
        } else if (scenario == "absent") {
            // The last unit's bays are reserved but its box is not on the bus.
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (!system_info_.units.empty()) {
                    system_info_.units.back().absent = true;
                }
            }
            emit_event(EVENT_STATE_CHANGED);
            spdlog::info("[AMS Mock] Applied initial state scenario: absent (last unit)");
        } else if (scenario == "unaccounted") {
            // Filament at the toolhead with no lane accounting for it — drives
            // the unaccounted_toolhead_filament print-start gate (hand-fed /
            // removed-bypass-filament states).
            {
                std::lock_guard<std::mutex> lock(mutex_);
                system_info_.filament_loaded = true;
                system_info_.current_slot = -1;
                mock_toolhead_unaccounted_ = true;
            }
            spdlog::info("[AMS Mock] Applied initial state scenario: unaccounted");
        }
    }

    // The rig is fully staged by now: every mode setter runs before the factory
    // hands the backend over, and the scenarios above have applied. This is the
    // first point past registration, so it is where the simulated population
    // becomes lane readings.
    publish_lane_observations();

    return AmsErrorHelper::success();
}

void AmsBackendMock::publish_lane_observations() {
    struct Reading {
        int slot_index;
        SlotInfo info;
    };

    std::vector<Reading> readings;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const int count = slots_.slot_count();
        readings.reserve(static_cast<size_t>(std::max(0, count)));
        for (int i = 0; i < count; ++i) {
            if (const auto* entry = slots_.get(i)) {
                readings.push_back({i, entry->info});
            }
        }
    }

    // Outside the lock, like every other event this backend publishes. The
    // simulated firmware holds every identity field a write gives it, so its
    // reading is also the echo of an edit.
    for (const auto& r : readings) {
        // A record with present unset is the machine declining to state, which
        // retracts whatever an earlier frame established; the other backends
        // file UNKNOWN the same way.
        helix::ams::Observation sensed(helix::ams::ObservationSource::Sensed);
        sensed.present = slot_status_reports_filament(r.info.status);
        helix::ams::ingest(lane_id(r.slot_index), sensed);

        helix::ams::Observation firmware(helix::ams::ObservationSource::Firmware);
        const auto text = [](std::optional<std::string>& field, const std::string& value) {
            if (!value.empty()) {
                field = value;
            }
        };
        text(firmware.material, r.info.material);
        text(firmware.brand, r.info.brand);
        text(firmware.spool_name, r.info.spool_name);
        if (helix::ams::is_declarable_color(r.info.color_rgb)) {
            firmware.color_rgb = r.info.color_rgb;
        }
        if (r.info.spoolman_id > 0) {
            firmware.spoolman_id = r.info.spoolman_id;
        }
        helix::ams::ingest(lane_id(r.slot_index), firmware);
    }
}

void AmsBackendMock::stop() {
    std::lock_guard<std::mutex> lock(mutex_);

    if (!running_) {
        return;
    }

    running_ = false;
    mock_toolhead_unaccounted_ = false;
    // Note: Don't log here - this may be called during static destruction
    // when spdlog's logger has already been destroyed (causes SIGSEGV)
}

bool AmsBackendMock::is_running() const {
    return running_;
}

void AmsBackendMock::set_event_callback(EventCallback callback) {
    std::lock_guard<std::mutex> lock(mutex_);
    event_callback_ = std::move(callback);
}

AmsSystemInfo AmsBackendMock::get_system_info() const {
    std::lock_guard<std::mutex> lock(mutex_);

    if (!slots_.is_initialized()) {
        return system_info_;
    }

    // Slot data comes from the registry, everything else from system_info_.
    //
    // BOTH tool-map directions come from build_system_info() — SlotInfo::mapped_tool
    // per slot and AmsSystemInfo::tool_to_slot_map — and nothing below overwrites
    // either. system_info_.tool_to_slot_map is therefore NOT a field of this
    // struct that the mock maintains: any mode setup that writes it is writing to
    // a value no reader ever sees. Route mapping through slots_.set_tool_map() /
    // slots_.set_tool_mapping() instead, which keeps the two directions in step.
    auto info = slots_.build_system_info(system_info_);

    // The sync feedback set up in the constructor is Happy Hare's. Every other
    // simulated type publishes its units' pressure sensors, as AFC and OpenAMS do.
    if (info.type != AmsType::HAPPY_HARE) {
        info.sync_feedback_bias = info.pressure_sensor_bias();
        info.system_buffer_motion.reset();
    }

    populate_environment_data(info);

    return info;
}

AmsType AmsBackendMock::get_type() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return system_info_.type;
}

std::string AmsBackendMock::loaded_lane_key(int slot, int tool) const {
    switch (get_type()) {
    case AmsType::AFC:
        return tag_lane_name(slot);
    case AmsType::HAPPY_HARE:
    case AmsType::CFS:
        return std::to_string(slot);
    case AmsType::ACE:
        return tool >= 0 ? std::to_string(tool) : std::string();
    default:
        return {};
    }
}

SlotInfo AmsBackendMock::get_slot_info(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);

    const auto* entry = slots_.get(slot_index);
    if (entry) {
        return entry->info;
    }

    SlotInfo empty;
    empty.slot_index = -1;
    empty.global_index = -1;
    return empty;
}

AmsAction AmsBackendMock::get_current_action() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return system_info_.action;
}

int AmsBackendMock::get_current_tool() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return system_info_.current_tool;
}

void AmsBackendMock::on_simulated_gcode_tool_changed(int tool_index, uint32_t slicer_color_rgb) {
    // Called from MoonrakerClientMock at print start with the gcode's dominant
    // tool. Mirrors what Klipper would set on printer.mmu.tool. Negative means
    // "no print active / no per-tool data" — clear back to -1.
    bool changed = false;
    bool overrode_slot_color = false;
    int virtual_slot_color_slot = -1;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (system_info_.current_tool == tool_index) {
            return;
        }
        spdlog::info("[AmsBackendMock] Active tool updated by simulator: T{} → T{}",
                     system_info_.current_tool, tool_index);
        system_info_.current_tool = tool_index;

        // Read tool→slot map fresh from slot registry (system_info_ is stale —
        // set_tool_mapping writes to slots_ registry, not the cached struct).
        auto fresh_map = slots_.build_system_info().tool_to_slot_map;
        spdlog::debug("[AmsBackendMock] notify: tool_to_slot_map size={}, T{}={}", fresh_map.size(),
                      tool_index,
                      (tool_index >= 0 && tool_index < static_cast<int>(fresh_map.size()))
                          ? fresh_map[tool_index]
                          : -99);
        if (tool_index >= 0 && tool_index < static_cast<int>(fresh_map.size())) {
            int mapped_slot = fresh_map[tool_index];
            if (mapped_slot >= 0 && slots_.is_valid_index(mapped_slot)) {
                // Mapped: follow the user's mapping.
                system_info_.current_slot = mapped_slot;
            } else if (slicer_color_rgb != 0) {
                // Unmapped: show the slicer's intended color for this tool by
                // temporarily overriding current_slot's color. Without this,
                // the swatch falls back to whatever current_slot was last
                // (often slot 0 = PLA) and looks wrong (the "midnight blue"
                // bug). #959 tracks the real fix; this patches the current
                // slot's color meanwhile, and AmsState picks it up.
                int cs = system_info_.current_slot;
                if (cs >= 0 && slots_.is_valid_index(cs)) {
                    auto* entry = slots_.get_mut(cs);
                    if (entry) {
                        entry->info.color_rgb = slicer_color_rgb;
                        overrode_slot_color = true;
                        virtual_slot_color_slot = cs;
                    }
                }
            }
        }
        changed = true;
    }
    if (changed) {
        if (overrode_slot_color) {
            spdlog::debug("[AmsBackendMock] T{} unmapped — using slicer color "
                          "0x{:06X} on slot {}",
                          tool_index, slicer_color_rgb, virtual_slot_color_slot);
        }
        emit_event(EVENT_STATE_CHANGED);
    }
}

int AmsBackendMock::get_current_slot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return system_info_.current_slot;
}

bool AmsBackendMock::is_filament_loaded() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return system_info_.filament_loaded;
}

std::optional<bool> AmsBackendMock::toolhead_filament_unaccounted() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!mock_toolhead_unaccounted_) {
        return std::nullopt;
    }
    return true;
}

PathTopology AmsBackendMock::get_topology() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return topology_;
}

PathSegment AmsBackendMock::get_filament_segment() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return filament_segment_;
}

PathSegment AmsBackendMock::get_slot_filament_segment(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);

    if (slot_index == system_info_.current_slot && system_info_.filament_loaded) {
        return filament_segment_;
    }

    const auto* entry = slots_.get(slot_index);
    if (!entry) {
        return PathSegment::NONE;
    }
    if (slot_index == slot_at_feeder_) {
        return PathSegment::PREP;
    }
    // Loaded but not current: seated in its own extruder while another one is selected.
    if (entry->info.status == SlotStatus::LOADED) {
        return PathSegment::NOZZLE;
    }

    if (entry->info.status != SlotStatus::AVAILABLE &&
        entry->info.status != SlotStatus::FROM_BUFFER) {
        return PathSegment::NONE;
    }

    // Determine filament position based on the slot's unit topology.
    // PARALLEL: each lane has its own toolhead, filament loaded to nozzle.
    // HUB/LINEAR: non-active slots have filament sitting at prep sensor.
    const auto* unit = system_info_.get_unit_for_slot(slot_index);
    const bool is_parallel = unit && unit->topology == PathTopology::PARALLEL;
    return is_parallel ? PathSegment::NOZZLE : PathSegment::PREP;
}

PathSegment AmsBackendMock::infer_error_segment() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return error_segment_;
}

AmsError AmsBackendMock::load_filament(int slot_index) {
    if (const HeadFilamentOps ops = head_filament_ops(std::max(slot_index, 0));
        ops.load != FilamentOpSupport::Automatic) {
        return AmsError(AmsResult::NOT_SUPPORTED, "No automatic filament load", ops.load_reason,
                        "");
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!running_) {
            return AmsErrorHelper::not_connected("Mock backend not started");
        }

        if (system_info_.action != AmsAction::IDLE) {
            return AmsErrorHelper::busy(ams_action_to_string(system_info_.action));
        }

        if (!slots_.is_valid_index(slot_index)) {
            return AmsErrorHelper::invalid_slot(lane_noun_locked(), slot_index,
                                                slots_.slot_count() - 1);
        }

        const auto* entry = slots_.get(slot_index);
        if (!entry || entry->info.status == SlotStatus::EMPTY) {
            return AmsErrorHelper::slot_not_available(lane_noun_locked(), slot_index);
        }

        // The firmware unloads the lane it had seated before loading another, so
        // one load never leaves two lanes reading LOADED.
        const int prior = system_info_.current_slot;
        if (prior >= 0 && prior != slot_index) {
            auto* prior_entry = slots_.get_mut(prior);
            if (prior_entry && prior_entry->info.status == SlotStatus::LOADED) {
                prior_entry->info.status = SlotStatus::AVAILABLE;
            }
        }

        // Start loading. Status string is 1-based to match the slot numbering
        // shown on the panel (slot circles 1..N); slot_index is 0-based.
        system_info_.action = AmsAction::LOADING;
        system_info_.operation_detail =
            "Loading from slot " + std::to_string(helix::ui::lane_number(slot_index));
        filament_segment_ = PathSegment::SPOOL;
        spdlog::info("[AmsBackendMock] Loading from slot {}", slot_index);
    }

    emit_event(EVENT_STATE_CHANGED);
    schedule_completion(AmsAction::LOADING, kEventLoadComplete, slot_index);

    return AmsErrorHelper::success();
}

AmsError AmsBackendMock::unload_filament(int slot_index) {
    if (const HeadFilamentOps ops = head_filament_ops(std::max(slot_index, 0));
        ops.unload != FilamentOpSupport::Automatic) {
        return AmsError(AmsResult::NOT_SUPPORTED, "No automatic filament unload", ops.unload_reason,
                        "");
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!running_) {
            return AmsErrorHelper::not_connected("Mock backend not started");
        }

        if (system_info_.action != AmsAction::IDLE) {
            return AmsErrorHelper::busy(ams_action_to_string(system_info_.action));
        }

        if (!system_info_.filament_loaded) {
            return AmsErrorHelper::not_loaded();
        }

        last_unload_slot_ = slot_index;
        system_info_.action = AmsAction::UNLOADING;
        system_info_.operation_detail = TR_NOOP("Unloading filament");
        filament_segment_ = PathSegment::NOZZLE; // Start at nozzle (working backwards)
        spdlog::info("[AmsBackendMock] Unloading filament");
    }

    emit_event(EVENT_STATE_CHANGED);
    schedule_completion(AmsAction::UNLOADING, kEventUnloadComplete);

    return AmsErrorHelper::success();
}

BackendTraits AmsBackendMock::traits() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return traits_locked();
}

BackendTraits AmsBackendMock::traits_locked() const {
    BackendTraits t;
    switch (system_info_.type) {
    case AmsType::HAPPY_HARE:
        t = AmsBackendHappyHare::kTraits;
        break;
    default:
        break;
    }
    // A test hook: no real backend tracks consumption natively, and the paths
    // that do need a backend that says so.
    t.tracks_consumption_natively = tracks_consumption_natively_;
    t.firmware_owns_lane_identity = firmware_owns_lane_identity_;
    t.bypass_is_virtual = t.bypass_is_virtual || bypass_is_virtual_;
    // No firmware stands behind the mock's slot table, so nothing it is told
    // survives a restart: ToolState has to save the assignments itself.
    // Environment data is faked for every persona (HELIX_MOCK_AMS_ENV) so the
    // environment UI is drivable in --test whatever the emulated firmware has.
    // An empty mode resolves to "dryer" or "passive", both of which have sensors.
    const std::string& mode = environment_mode_;
    t.has_environment_sensors =
        mode.empty() || mode == "passive" || mode == "dryer" || mode == "emu_dryer";
    return t;
}

AmsError AmsBackendMock::select_slot(int slot_index) {
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!running_) {
            return AmsErrorHelper::not_connected("Mock backend not started");
        }

        if (system_info_.action != AmsAction::IDLE) {
            return AmsErrorHelper::busy(ams_action_to_string(system_info_.action));
        }

        if (!slots_.is_valid_index(slot_index)) {
            return AmsErrorHelper::invalid_slot(lane_noun_locked(), slot_index,
                                                slots_.slot_count() - 1);
        }

        // Immediate selection (no filament movement)
        system_info_.current_slot = slot_index;
        spdlog::info("[AmsBackendMock] Selected slot {}", slot_index);
    }

    emit_event(EVENT_STATE_CHANGED);
    return AmsErrorHelper::success();
}

AmsError AmsBackendMock::change_tool(int tool_number) {
    int target_slot = 0; // Captured inside lock, used after
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!running_) {
            return AmsErrorHelper::not_connected("Mock backend not started");
        }

        if (system_info_.action != AmsAction::IDLE) {
            return AmsErrorHelper::busy(ams_action_to_string(system_info_.action));
        }

        int mapped_slot = slots_.slot_for_tool(tool_number);
        if (mapped_slot < 0) {
            return AmsErrorHelper::tool_out_of_range(tool_number);
        }

        // Start tool change (unload + load sequence)
        system_info_.action = AmsAction::UNLOADING;
        system_info_.operation_detail = fmt::format(lv_tr("Tool change to T{}"), tool_number);
        target_slot = mapped_slot; // Capture while locked
        system_info_.pending_target_slot = target_slot;
        spdlog::info("[AmsBackendMock] Tool change to T{}", tool_number);
    }

    emit_event(EVENT_STATE_CHANGED);
    schedule_completion(AmsAction::LOADING, kEventToolChanged, target_slot);

    return AmsErrorHelper::success();
}

AmsError AmsBackendMock::recover() {
    bool use_realistic;
    bool is_hh;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!running_) {
            return AmsErrorHelper::not_connected("Mock backend not started");
        }

        use_realistic = realistic_mode_;
        is_hh = (system_info_.type == AmsType::HAPPY_HARE);

        if (!use_realistic) {
            // Simple mode: clear the error and reset to IDLE. (Happy Hare then
            // surfaces a brief "Recovering" status below via the transient helper.)
            system_info_.action = AmsAction::IDLE;
            system_info_.operation_detail.clear();
            error_segment_ = PathSegment::NONE;
            spdlog::info("[AmsBackendMock] Recovery complete (simple mode)");
        } else {
            // Realistic mode: schedule recovery sequence (ERROR → CHECKING → IDLE)
            spdlog::info("[AmsBackendMock] Starting recovery sequence (realistic mode)");
        }
    }

    if (!use_realistic) {
        if (is_hh) {
            // Show a brief "Recovering" state in the AMS status display (matching
            // the other HH quick commands — status surface, not a toast); the
            // transient helper returns the action to IDLE afterward.
            return simulate_transient_action(AmsAction::RESETTING, "Recovering");
        }
        emit_event(EVENT_STATE_CHANGED);
        return AmsErrorHelper::success();
    }

    emit_event(EVENT_STATE_CHANGED);
    schedule_recovery_sequence();

    return AmsErrorHelper::success();
}

AmsError AmsBackendMock::reset() {
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!running_) {
            return AmsErrorHelper::not_connected("Mock backend not started");
        }

        if (system_info_.action != AmsAction::IDLE) {
            return AmsErrorHelper::busy(ams_action_to_string(system_info_.action));
        }

        system_info_.action = AmsAction::RESETTING;
        // For Happy Hare, reset()==MMU_HOME — a selector home, not a system
        // reset. Surface "Homing selector" so the status cascade shows the
        // operation_detail instead of the shared RESETTING enum string
        // ("Resetting"), which still applies to non-HH backends.
        if (system_info_.type == AmsType::HAPPY_HARE) {
            system_info_.operation_detail = TR_NOOP("Homing selector");
            spdlog::info("[AMS Mock] Executing G-code: MMU_HOME");
        } else {
            system_info_.operation_detail = TR_NOOP("Resetting system");
        }
        spdlog::info("[AmsBackendMock] Resetting");
    }

    emit_event(EVENT_STATE_CHANGED);

    // Use schedule_completion for thread-safe operation
    // RESETTING action will be handled by the "else" branch which just waits and completes
    schedule_completion(AmsAction::RESETTING, EVENT_STATE_CHANGED);

    return AmsErrorHelper::success();
}

AmsError AmsBackendMock::simulate_transient_action(AmsAction action, const std::string& detail) {
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!running_) {
            return AmsErrorHelper::not_connected("Mock backend not started");
        }

        if (system_info_.action != AmsAction::IDLE) {
            return AmsErrorHelper::busy(ams_action_to_string(system_info_.action));
        }

        system_info_.action = action;
        system_info_.operation_detail = detail;
        spdlog::info("[AmsBackendMock] Transient action {} ({})", ams_action_to_string(action),
                     detail);
    }

    emit_event(EVENT_STATE_CHANGED);

    // schedule_completion's "else" branch waits operation_delay_ms_ then clears
    // back to IDLE and re-emits EVENT_STATE_CHANGED — the same mechanism reset()
    // uses for its RESETTING->IDLE transition.
    schedule_completion(action, EVENT_STATE_CHANGED);

    return AmsErrorHelper::success();
}

AmsError AmsBackendMock::cancel() {
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (system_info_.action == AmsAction::IDLE) {
            return AmsErrorHelper::success(); // Nothing to cancel
        }

        system_info_.action = AmsAction::IDLE;
        system_info_.operation_detail.clear();
        spdlog::info("[AmsBackendMock] Operation cancelled");
    }

    cancel_requested_ = true;
    shutdown_cv_.notify_all();

    emit_event(EVENT_STATE_CHANGED);
    return AmsErrorHelper::success();
}

AmsError AmsBackendMock::clear_fault(int slot_index) {
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!slots_.is_valid_index(slot_index)) {
            return AmsErrorHelper::invalid_slot(lane_noun_locked(), slot_index,
                                                slots_.slot_count() - 1);
        }

        auto* entry = slots_.get_mut(slot_index);
        if (!entry) {
            return AmsErrorHelper::invalid_slot(lane_noun_locked(), slot_index,
                                                slots_.slot_count() - 1);
        }

        entry->info.error = std::nullopt;
        if (entry->info.status == SlotStatus::BLOCKED) {
            entry->info.status = SlotStatus::AVAILABLE;
        }

        spdlog::info("[AmsBackendMock] Cleared fault on lane {}", slot_index);
    }

    emit_event(EVENT_STATE_CHANGED);
    return AmsErrorHelper::success();
}

AmsError AmsBackendMock::select_gate(int slot_index) {
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!slots_.is_valid_index(slot_index)) {
            return AmsErrorHelper::invalid_slot(lane_noun_locked(), slot_index,
                                                slots_.slot_count() - 1);
        }

        spdlog::info("[AMS Mock] Executing G-code: MMU_SELECT GATE={}", slot_index);
    }

    if (system_info_.type == AmsType::HAPPY_HARE) {
        return simulate_transient_action(AmsAction::SELECTING,
                                         "Selecting slot " +
                                             std::to_string(helix::ui::lane_number(slot_index)));
    }

    return AmsErrorHelper::success();
}

AmsError AmsBackendMock::move_selector(int delta) {
    if (system_info_.type != AmsType::HAPPY_HARE) {
        return AmsErrorHelper::not_supported("Selector jog");
    }

    int target = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        const int count = slots_.slot_count();
        if (count <= 0) {
            return AmsErrorHelper::not_supported("Selector jog");
        }

        int base = system_info_.current_slot;
        if (base < 0) {
            base = 0; // No current / bypass (-1, -2) -> treat as gate 0.
        }
        target = std::clamp(base + delta, 0, count - 1);

        spdlog::info("[AMS Mock] Executing G-code: MMU_SELECT GATE={}", target);
    }

    return simulate_transient_action(AmsAction::SELECTING,
                                     "Selecting slot " + std::to_string(target + 1));
}

AmsError AmsBackendMock::recover_with_state(const RecoverStateRequest& request) {
    spdlog::info("[AMS Mock] Executing G-code: {}",
                 AmsBackendHappyHare::build_recover_command(request));
    return recover();
}

AmsError AmsBackendMock::preload_lane(int slot_index) {
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!slots_.is_valid_index(slot_index)) {
            return AmsErrorHelper::invalid_slot(lane_noun_locked(), slot_index,
                                                slots_.slot_count() - 1);
        }

        spdlog::info("[AMS Mock] Executing G-code: MMU_PRELOAD GATE={}", slot_index);
    }
    return AmsErrorHelper::success();
}

bool AmsBackendMock::gate_marked_empty(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto* entry = slots_.get(slot_index);
    return entry && entry->info.status == SlotStatus::EMPTY;
}

AmsError AmsBackendMock::mark_gate_available(int slot_index) {
    {
        std::lock_guard<std::mutex> lock(mutex_);

        auto* entry = slots_.get_mut(slot_index);
        if (!entry) {
            return AmsErrorHelper::invalid_slot(lane_noun_locked(), slot_index,
                                                slots_.slot_count() - 1);
        }
        spdlog::info("[AMS Mock] Executing G-code: {}",
                     AmsBackendHappyHare::mark_available_command(slot_index));
        entry->info.status = SlotStatus::AVAILABLE;
    }
    emit_event(kEventSlotChanged, std::to_string(slot_index));
    return AmsErrorHelper::success();
}

AmsError AmsBackendMock::check_gate(int slot_index) {
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!slots_.is_valid_index(slot_index)) {
            return AmsErrorHelper::invalid_slot(lane_noun_locked(), slot_index,
                                                slots_.slot_count() - 1);
        }

        spdlog::info("[AMS Mock] Executing G-code: MMU_CHECK_GATE GATE={}", slot_index);
    }

    if (system_info_.type == AmsType::HAPPY_HARE) {
        return simulate_transient_action(AmsAction::CHECKING,
                                         "Checking slot " +
                                             std::to_string(helix::ui::lane_number(slot_index)));
    }

    return AmsErrorHelper::success();
}

AmsError AmsBackendMock::check_all_gates() {
    spdlog::info("[AMS Mock] Executing G-code: MMU_CHECK_GATE");

    if (system_info_.type == AmsType::HAPPY_HARE) {
        return simulate_transient_action(AmsAction::CHECKING, "Checking all slots");
    }

    return AmsErrorHelper::success();
}

AmsError AmsBackendMock::apply_user_edit(int slot_index, const SlotInfo& info) {
    AmsError err = write_slot(slot_index, info);
    if (err.success()) {
        // What the simulated firmware does not hold (a colour's name, the
        // catalog pick, Spoolman's other ids, weights) lands in a lane record,
        // the way a record-backed printer keeps it, so every edited field
        // echoes and the edit's Pending record retires.
        helix::ams::ingest(lane_id(slot_index),
                           helix::ams::record_observation(
                               helix::ams::user_override_from_slot_info(info, nullptr)));
    }
    return err;
}

void AmsBackendMock::clear_slot_override(int slot_index) {
    // The slot table was wiped by the edit this clear rides behind; what can
    // still outlive it is the lane's pending edit, so the clear resets the lane
    // to machine readings and lets the resync announce the slot.
    helix::ams::reset_lane_to_machine_readings(lane_id(slot_index));
    emit_event(kEventSlotChanged, std::to_string(slot_index));
}

void AmsBackendMock::update_slot_weight_impl(int slot_index, float remaining_weight_g,
                                             float total_weight_g, bool persist) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto* entry = slots_.get_mut(slot_index);
        if (!entry) {
            return;
        }
        entry->info.remaining_weight_g = remaining_weight_g;
        if (total_weight_g >= 0.0f) {
            entry->info.total_weight_g = total_weight_g;
        }
    }
    publish_lane_observations();
    if (persist) {
        persist_slot_weight(slot_index, remaining_weight_g, total_weight_g);
    }
    emit_event(kEventSlotChanged, std::to_string(slot_index));
}

AmsError AmsBackendMock::write_slot(int slot_index, const SlotInfo& info) {
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!slots_.is_valid_index(slot_index)) {
            return AmsErrorHelper::invalid_slot(lane_noun_locked(), slot_index,
                                                slots_.slot_count() - 1);
        }

        auto* entry = slots_.get_mut(slot_index);
        if (!entry) {
            return AmsErrorHelper::invalid_slot(lane_noun_locked(), slot_index,
                                                slots_.slot_count() - 1);
        }

        int old_mapped_tool = entry->info.mapped_tool;

        // SlotStatus is deliberately NOT copied, matching every real backend's
        // slot write (CFS, ToolChanger, AD5X IFS): status is firmware-derived
        // — who is seated, which bay is empty — and this call is the user
        // editing a lane's FILAMENT metadata. Honouring it here would make the
        // mock accept a write no real backend accepts, and a test built on that
        // would pass against behaviour that cannot ship.
        //
        // A status write dropped silently reads as an implementation bug: a
        // test helper that sets status through here sees nothing happen. So the
        // drop is logged loudly, naming the path that works.
        // UNKNOWN is the default-constructed value, i.e. "caller expressed no
        // opinion" — not a request.
        if (info.status != SlotStatus::UNKNOWN && info.status != entry->info.status) {
            spdlog::warn("[AmsBackendMock] slot {} write IGNORED status {} "
                         "(slot stays {}) — status is not user-settable on any backend; "
                         "use force_slot_status() to stage a mock slot state",
                         slot_index, slot_status_to_string(info.status),
                         slot_status_to_string(entry->info.status));
        }

        entry->info.assign_filament_fields(info);
        entry->info.multi_color_hexes = info.multi_color_hexes;
        // Tool mapping change goes through registry so reverse maps stay consistent.
        if (info.mapped_tool != old_mapped_tool && info.mapped_tool >= 0) {
            slots_.set_tool_mapping(slot_index, info.mapped_tool);
        }

        spdlog::trace("[AmsBackendMock] Updated slot {} info", slot_index);
    }

    publish_lane_observations();
    // Emit event OUTSIDE the lock to avoid deadlock
    emit_event(kEventSlotChanged, std::to_string(slot_index));
    return AmsErrorHelper::success();
}

AmsError AmsBackendMock::can_set_tool_mapping(int tool_number, int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return can_set_tool_mapping_locked(tool_number, slot_index);
}

AmsError AmsBackendMock::can_set_tool_mapping_locked(int tool_number, int slot_index) const {
    // Tools can have a higher index than the number of slots — multi-tool
    // slicer files often reference T0..T7 even when only 4 lanes exist. The
    // sentinel for "too large" is arbitrary; 64 is generous and matches the
    // production slot_registry behavior of growing on demand.
    constexpr int kMaxToolIndex = 64;
    if (tool_number < 0 || tool_number >= kMaxToolIndex) {
        return AmsErrorHelper::tool_out_of_range(tool_number);
    }
    if (!slots_.is_valid_index(slot_index)) {
        return AmsErrorHelper::invalid_slot(lane_noun_locked(), slot_index,
                                            slots_.slot_count() - 1);
    }
    return AmsErrorHelper::success();
}

AmsError AmsBackendMock::set_tool_mapping_impl(int tool_number, int slot_index) {
    std::lock_guard<std::mutex> lock(mutex_);

    if (auto err = can_set_tool_mapping_locked(tool_number, slot_index); !err.success()) {
        return err;
    }

    auto current_info = slots_.build_system_info();
    if (tool_number >= static_cast<int>(current_info.tool_to_slot_map.size())) {
        current_info.tool_to_slot_map.resize(tool_number + 1, -1);
    }

    // Mock allows multiple tools to map to the same slot (lenient behavior) —
    // pinned by test_ams_tool_mapping.cpp, and the one place this backend does
    // NOT go through slots_.set_tool_mapping(), which enforces one tool per lane
    // and would evict the other claimant. The reverse direction cannot express
    // sharing (a lane has a single mapped_tool), so the tie is broken
    // explicitly below in favour of the tool just assigned, instead of falling
    // out of set_tool_map()'s ascending iteration order.
    current_info.tool_to_slot_map[tool_number] = slot_index;
    slots_.set_tool_map(current_info.tool_to_slot_map);

    // Also update the target slot's mapped_tool — see the sharing note above.
    auto* entry = slots_.get_mut(slot_index);
    if (entry) {
        entry->info.mapped_tool = tool_number;
    }

    spdlog::info("[AmsBackendMock] Mapped T{} to slot {}", tool_number, slot_index);
    return AmsErrorHelper::success();
}

AmsError AmsBackendMock::enable_bypass() {
    // Asked before taking mutex_: traits() takes it, and a subclass may answer.
    const bool chains = traits().allows_implicit_chaining;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!running_) {
            return AmsErrorHelper::not_connected("Mock backend not started");
        }

        if (!helix::bypass_available_for(system_info_)) {
            return AmsError(AmsResult::WRONG_STATE, "Bypass not supported",
                            lv_tr("This system does not support bypass mode"), "");
        }

        if (system_info_.action != AmsAction::IDLE) {
            return AmsErrorHelper::busy(ams_action_to_string(system_info_.action));
        }

        // A system that does not chain an unload in front of bypass refuses
        // bypass with filament at the toolhead itself, as Happy Hare and AFC do.
        if (!chains && system_info_.filament_loaded && system_info_.current_slot != -2) {
            return AmsError(AmsResult::WRONG_STATE, "Unload filament first",
                            lv_tr("Filament is loaded at the toolhead. Unload it before enabling "
                                  "bypass."),
                            "");
        }

        // Enable bypass mode: current_slot = -2 indicates bypass
        system_info_.current_slot = -2;
        system_info_.filament_loaded = true;
        filament_segment_ = PathSegment::NOZZLE;
        spdlog::info("[AmsBackendMock] Bypass mode enabled");
    }

    emit_event(EVENT_STATE_CHANGED);
    return AmsErrorHelper::success();
}

AmsError AmsBackendMock::disable_bypass() {
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!running_) {
            return AmsErrorHelper::not_connected("Mock backend not started");
        }

        if (system_info_.current_slot != -2) {
            return AmsError(AmsResult::WRONG_STATE, "Bypass not active",
                            lv_tr("Bypass mode is not currently active"), "");
        }

        system_info_.current_slot = -1;
        system_info_.filament_loaded = false;
        filament_segment_ = PathSegment::NONE;
        spdlog::info("[AmsBackendMock] Bypass mode disabled");
    }

    emit_event(EVENT_STATE_CHANGED);
    return AmsErrorHelper::success();
}

bool AmsBackendMock::is_bypass_active() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return system_info_.current_slot == -2;
}

void AmsBackendMock::simulate_error(AmsResult error) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        system_info_.action = AmsAction::ERROR;
        system_info_.operation_detail = ams_result_to_string(error);

        if (error == AmsResult::FILAMENT_JAM || error == AmsResult::ENCODER_ERROR) {
            error_segment_ = PathSegment::HUB; // Jam typically in selector/hub
        } else if (error == AmsResult::SENSOR_ERROR || error == AmsResult::LOAD_FAILED) {
            error_segment_ = PathSegment::TOOLHEAD; // Detection issues at toolhead
        } else if (error == AmsResult::SLOT_BLOCKED || error == AmsResult::SLOT_NOT_AVAILABLE) {
            error_segment_ = PathSegment::PREP; // Slot issues at prep/entry
        } else {
            error_segment_ = filament_segment_; // Error at current position
        }
    }

    emit_event(kEventError, ams_result_to_string(error));
    emit_event(EVENT_STATE_CHANGED);
}

void AmsBackendMock::simulate_pause() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        system_info_.action = AmsAction::PAUSED;
        system_info_.operation_detail = TR_NOOP("User intervention required");
        spdlog::info("[AmsBackendMock] Simulated pause state");
    }

    emit_event(EVENT_STATE_CHANGED);
}

AmsError AmsBackendMock::resume() {
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!running_) {
            return AmsErrorHelper::not_connected("Mock backend not started");
        }

        if (system_info_.action == AmsAction::IDLE) {
            return AmsErrorHelper::success();
        }

        if (system_info_.action != AmsAction::PAUSED) {
            return AmsError(
                AmsResult::WRONG_STATE, "Cannot resume - not in PAUSED state",
                fmt::format(lv_tr("System is {}"), ams_action_to_string(system_info_.action)),
                lv_tr("Wait for current operation to complete or use cancel"));
        }

        system_info_.action = AmsAction::IDLE;
        system_info_.operation_detail.clear();
        spdlog::info("[AmsBackendMock] Resumed from pause");
    }

    emit_event(EVENT_STATE_CHANGED);
    return AmsErrorHelper::success();
}

void AmsBackendMock::hold_operations(bool held) {
    operations_held_ = held;
    shutdown_cv_.notify_all();
}

void AmsBackendMock::set_operation_delay(int delay_ms) {
    operation_delay_ms_ = std::max(0, delay_ms);
}

void AmsBackendMock::force_slot_status(int slot_index, SlotStatus status) {
    std::lock_guard<std::mutex> lock(mutex_);

    auto* entry = slots_.get_mut(slot_index);
    if (entry) {
        entry->info.status = status;
        spdlog::debug("[AmsBackendMock] Forced slot {} status to {}", slot_index,
                      slot_status_to_string(status));
    }
}

void AmsBackendMock::force_slot_cleared(int slot_index) {
    bool unloaded = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto* entry = slots_.get_mut(slot_index);
        if (!entry)
            return;
        // A bare bay holds no filament, so it cannot be the lane in the toolhead.
        if (system_info_.current_slot == slot_index) {
            system_info_.current_slot = -1;
            system_info_.current_tool = -1;
            system_info_.filament_loaded = false;
            filament_segment_ = PathSegment::NONE;
            unloaded = true;
        }
        entry->info.status = SlotStatus::EMPTY;
        entry->info.material.clear();
        entry->info.brand.clear();
        entry->info.spool_name.clear();
        entry->info.color_name.clear();
        entry->info.color_rgb = 0;
        set_spool_link(entry->info, LinkedSpool{});
        entry->info.total_weight_g = 0.0f;
        entry->info.remaining_weight_g = -1.0f;
    }
    emit_event(kEventSlotChanged, std::to_string(slot_index));
    if (unloaded)
        emit_event(EVENT_STATE_CHANGED);
}

void AmsBackendMock::force_slot_remaining(int slot_index, float remaining_m) {
    std::lock_guard<std::mutex> lock(mutex_);

    auto* entry = slots_.get_mut(slot_index);
    if (entry) {
        entry->info.remaining_length_m = remaining_m;
        spdlog::debug("[AmsBackendMock] Forced slot {} remaining length to {}", slot_index,
                      remaining_m);
    }
}

void AmsBackendMock::force_slot_scan(int slot_index, uint32_t rgb, float td) {
    std::lock_guard<std::mutex> lock(mutex_);

    if (auto* entry = slots_.get_mut(slot_index)) {
        entry->info.scanned_color_rgb = rgb;
        entry->info.scanned_td = td;
    }
}

void AmsBackendMock::set_slot_error(int slot_index, std::optional<SlotError> error) {
    std::lock_guard<std::mutex> lock(mutex_);

    auto* entry = slots_.get_mut(slot_index);
    if (entry) {
        entry->info.error = std::move(error);
        spdlog::debug("[AmsBackendMock] Slot {} error {}", slot_index,
                      entry->info.error.has_value() ? entry->info.error->message : "cleared");
    }
}

void AmsBackendMock::set_unit_buffer_health(int unit_index, std::optional<BufferHealth> health) {
    std::lock_guard<std::mutex> lock(mutex_);

    if (unit_index >= 0 && unit_index < static_cast<int>(system_info_.units.size())) {
        system_info_.units[unit_index].buffer_health = std::move(health);
        spdlog::debug("[AmsBackendMock] Unit {} buffer health {}", unit_index,
                      system_info_.units[unit_index].buffer_health.has_value() ? "set" : "cleared");
    }
}

void AmsBackendMock::set_encoder_clog_info(EncoderClogInfo info, int detection_mode_flag) {
    std::lock_guard<std::mutex> lock(mutex_);
    system_info_.encoder_info = info;
    system_info_.clog_detection = detection_mode_flag;
    // encoder_flow_rate is the legacy top-level mirror of the same reading; the
    // legacy fallback branch in sync_clog_meter_from_info() reads it when there
    // is no encoder_info, so leaving it stale shows two different flow numbers.
    system_info_.encoder_flow_rate = info.enabled ? info.flow_rate : -1;
    spdlog::debug("[AmsBackendMock] Encoder clog: enabled={} flow={}% headroom={:.1f}/{:.1f}mm "
                  "min={:.1f} desired={:.1f} detection={}",
                  info.enabled, info.flow_rate, info.headroom, info.detection_length,
                  info.min_headroom, info.desired_headroom, detection_mode_flag);
}

void AmsBackendMock::set_flowguard_info(FlowguardInfo info) {
    std::lock_guard<std::mutex> lock(mutex_);
    system_info_.flowguard_info = info;
    spdlog::debug("[AmsBackendMock] Flowguard: enabled={} active={} level={:.2f} trigger='{}' "
                  "max_clog={:.2f} max_tangle={:.2f}",
                  info.enabled, info.active, info.level, info.trigger, info.max_clog,
                  info.max_tangle);
}

void AmsBackendMock::set_tangle_prevention(TanglePreventionInfo info) {
    std::lock_guard<std::mutex> lock(mutex_);
    system_info_.tangle_prevention = info;
}

void AmsBackendMock::set_sync_feedback_bias(float bias) {
    std::lock_guard<std::mutex> lock(mutex_);
    system_info_.sync_feedback_bias = bias;
    spdlog::debug("[AmsBackendMock] Sync feedback bias: {:.2f}", bias);
}

void AmsBackendMock::inject_mock_errors() {
    std::lock_guard<std::mutex> lock(mutex_);

    for (int u = 0; u < slots_.unit_count(); ++u) {
        auto [first, end] = slots_.unit_slot_range(u);
        int last_slot = end - 1;

        if (first < end) {
            auto* entry = slots_.get_mut(last_slot);
            if (entry) {
                SlotError err;
                err.message = fmt::format("Lane {} load failed",
                                          helix::ui::lane_number(entry->info.slot_index));
                err.severity = SlotError::ERROR;
                entry->info.error = err;
            }
        }
    }

    spdlog::info("[AmsBackendMock] Injected mock error states on {} units", slots_.unit_count());
}

void AmsBackendMock::set_has_hardware_bypass_sensor(bool has_sensor) {
    std::lock_guard<std::mutex> lock(mutex_);
    system_info_.has_hardware_bypass_sensor = has_sensor;
    spdlog::debug("[AmsBackendMock] Hardware bypass sensor set to {}", has_sensor);
}

void AmsBackendMock::set_toolchange_progress(int current, int total) {
    std::lock_guard<std::mutex> lock(mutex_);
    system_info_.current_toolchange = current;
    system_info_.number_of_toolchanges = total;
    spdlog::debug("[AmsBackendMock] Toolchange progress set to {}/{}", current, total);
}

// Environment sensor simulation

void AmsBackendMock::set_environment_mode(const std::string& mode) {
    std::lock_guard<std::mutex> lock(mutex_);
    environment_mode_ = mode;
    spdlog::info("[AmsBackendMock] Environment mode set to '{}'", mode.empty() ? "(auto)" : mode);

    // Units already exist here: HELIX_MOCK_AMS is read before HELIX_MOCK_AMS_ENV.
    const size_t unit_count = std::max<size_t>(system_info_.units.size(), 1);

    // Real boxes do not agree on a range: a Box Turtle-class dryer tops out around 65C
    // while a QIDI box reports 90 from its Klipper config. Taking the range as an
    // argument lets a rig give its boxes different ones, which is what makes a per-box
    // ceiling visible as something that follows the selection rather than a constant.
    auto heated = [](float min_c = 35.0f, float max_c = 65.0f) {
        DryerInfo d;
        d.supported = true;
        d.min_temp_c = min_c;
        d.max_temp_c = max_c;
        d.max_duration_min = 720;
        d.supports_live_temp = true;
        return d;
    };

    if (mode == "emu_dryer") {
        // A heater per lane, an eSpooler per spool, and a cycle part-way through on the
        // first unit: lane 1 heating, lane 2 waiting its turn, lane 3 finished.
        DryerInfo d = heated();
        d.supports_gate_selection = true;
        d.supports_rotation = true;
        unit_dryers_.assign(unit_count, d);
        int gate_count = 0;
        for (const auto& u : system_info_.units) {
            gate_count += u.slot_count;
        }
        gate_drying_.assign(static_cast<size_t>(std::max(gate_count, 0)),
                            helix::printer::ZoneDryingState::Idle);
        begin_gate_cycle_locked({0, 1, 2});
        if (gate_drying_.size() > 2) {
            gate_drying_[2] = helix::printer::ZoneDryingState::Complete;
        }
        pending_drying_unit_ = 0;
        pending_drying_temp_c_ = 55.0f;
        pending_drying_duration_min_ = 240;
        pending_drying_elapsed_min_ = 40;
    } else if (mode == "mixed") {
        unit_dryers_.assign(unit_count, DryerInfo{});
        unit_dryers_[0] = heated();
    } else if (mode == "capped") {
        // One box already part-way through a cycle when the user walks up, the rest
        // waiting on the single heater.
        constexpr float kCycleTempC = 55.0f;
        constexpr int kCycleDurationMin = 240;
        constexpr int kCycleElapsedMin = 56;

        // Deliberately unequal ceilings. With both boxes at one range, nothing on screen
        // can tell a ceiling that tracks the selected box from a hardcoded number.
        unit_dryers_.assign(unit_count, heated(40.0f, 90.0f));

        DryerInfo running = heated();
        running.active = true;
        running.target_temp_c = kCycleTempC;
        running.current_temp_c = kCycleTempC;
        running.duration_min = kCycleDurationMin;
        running.remaining_min = kCycleDurationMin - kCycleElapsedMin;
        unit_dryers_[0] = running;

        // The same cycle, declared so start() can hand it to the ordinary drying path.
        // The state above is what a caller that never starts the backend reads; this is
        // what makes the countdown tick for one that does.
        pending_drying_unit_ = 0;
        pending_drying_temp_c_ = kCycleTempC;
        pending_drying_duration_min_ = kCycleDurationMin;
        pending_drying_elapsed_min_ = kCycleElapsedMin;
    }
}

std::string AmsBackendMock::resolve_environment_mode() const {
    // Caller must hold mutex_
    if (!environment_mode_.empty()) {
        return environment_mode_;
    }
    // Auto-detect: dryer enabled → "dryer", otherwise "passive"
    // Environment data is always populated by default for UI testing
    return dryer_enabled_ ? "dryer" : "passive";
}

void AmsBackendMock::populate_environment_data(AmsSystemInfo& info) const {
    // Caller must hold mutex_
    // Test override: simulate a unit with no humidity sensor (e.g. Happy Hare dryer)
    // to exercise the temp-only overlay layout. See HELIX_MOCK_NO_HUMIDITY.
    const bool no_humidity = std::getenv("HELIX_MOCK_NO_HUMIDITY") != nullptr;
    auto mode = resolve_environment_mode();
    // A unit configured with a sensor whose first reading has not come yet.
    if (mode == "configured") {
        for (auto& unit : info.units)
            unit.reports_climate = true;
        return;
    }
    if (mode != "passive" && mode != "dryer" && mode != "emu_dryer" && mode != "mixed" &&
        mode != "capped") {
        return;
    }

    // A cycle that has ended leaves its waiting and heating gates finished.
    if (mode == "emu_dryer") {
        for (auto& unit : info.units) {
            const bool running = static_cast<size_t>(unit.unit_index) < unit_dryers_.size() &&
                                 unit_dryers_[static_cast<size_t>(unit.unit_index)].active;
            for (auto& slot : unit.slots) {
                const auto gate =
                    static_cast<size_t>(unit.first_slot_global_index + slot.slot_index);
                if (gate >= gate_drying_.size()) {
                    continue;
                }
                auto state = gate_drying_[gate];
                if (!running && (state == helix::printer::ZoneDryingState::Active ||
                                 state == helix::printer::ZoneDryingState::Queued)) {
                    state = helix::printer::ZoneDryingState::Complete;
                }
                slot.drying_state = state;
            }
        }
    }

    // One reading per unit, as every real backend reports it. The heated unit of the
    // "mixed", "capped" and "emu_dryer" rigs reads warm and dry.
    const bool first_unit_heated = mode == "mixed" || mode == "capped" || mode == "emu_dryer";
    for (size_t u = 0; u < info.units.size(); ++u) {
        if (u == 0) {
            info.units[u].environment = EnvironmentData{
                .temperature_c = first_unit_heated ? 55.0f : 24.5f,
                .humidity_pct = first_unit_heated ? 22.0f : 42.0f,
                .has_humidity = !no_humidity,
            };
        } else {
            // Higher humidity on subsequent units to test yellow/red thresholds
            info.units[u].environment = EnvironmentData{
                .temperature_c = mode == "capped" ? 24.0f : 26.1f,
                .humidity_pct = mode == "capped" ? 48.0f : 58.0f,
                .has_humidity = !no_humidity,
            };
        }
    }
}

void AmsBackendMock::set_dryer_enabled(bool enabled) {
    std::lock_guard<std::mutex> lock(mutex_);
    dryer_enabled_ = enabled;

    dryer_state_.supported = enabled;
    dryer_state_.active = false;
    dryer_state_.allows_during_print = true;
    dryer_state_.current_temp_c = 25.0f; // Room temperature
    dryer_state_.target_temp_c = 0.0f;
    dryer_state_.duration_min = 0;
    dryer_state_.remaining_min = 0;
    dryer_state_.fan_pct = 0;
    dryer_state_.min_temp_c = 35.0f;
    dryer_state_.max_temp_c = 70.0f;
    dryer_state_.max_duration_min = 720;
    dryer_state_.supports_fan_control = true;

    const char* speed_env = std::getenv("HELIX_MOCK_DRYER_SPEED");
    if (speed_env) {
        dryer_speed_x_ = std::max(1, std::atoi(speed_env));
        spdlog::info("[AmsBackendMock] Dryer speed override: {}x", dryer_speed_x_);
    }

    spdlog::info("[AmsBackendMock] Dryer simulation {}", enabled ? "enabled" : "disabled");
}

void AmsBackendMock::set_dryer_initial_elapsed_min(int min) {
    std::lock_guard<std::mutex> lock(mutex_);
    dryer_initial_elapsed_min_ = std::max(0, min);
}

void AmsBackendMock::set_dryer_speed(int speed_x) {
    std::lock_guard<std::mutex> lock(mutex_);
    dryer_speed_x_ = std::max(1, speed_x);
    spdlog::info("[AmsBackendMock] Dryer speed set to {}x", dryer_speed_x_);
}

void AmsBackendMock::set_dryer_humidity_target(bool enabled) {
    std::lock_guard<std::mutex> lock(mutex_);
    dryer_humidity_target_ = enabled;
    spdlog::info("[AmsBackendMock] Dryer humidity target {}", enabled ? "enabled" : "disabled");
}

void AmsBackendMock::set_dryer_default_humidity(std::optional<float> pct) {
    std::lock_guard<std::mutex> lock(mutex_);
    dryer_default_humidity_ = pct;
    spdlog::info("[AmsBackendMock] Dryer default humidity target {}",
                 pct ? fmt::format("{:.0f}%", *pct) : std::string("unset"));
}

DryerInfo AmsBackendMock::get_dryer_info(int unit) const {
    std::lock_guard<std::mutex> lock(mutex_);
    DryerInfo out = (unit >= 0 && static_cast<size_t>(unit) < unit_dryers_.size())
                        ? unit_dryers_[static_cast<size_t>(unit)]
                        : dryer_state_;
    out.supports_humidity_target = out.supported && dryer_humidity_target_;
    out.default_humidity_target =
        out.supports_humidity_target ? dryer_default_humidity_ : std::nullopt;
    return out;
}

AmsError AmsBackendMock::start_drying_to_humidity(float temp_c, int duration_min,
                                                  float humidity_pct, int fan_pct, int unit) {
    if (!get_dryer_info(unit).humidity_target(humidity_pct)) {
        return AmsError{AmsResult::NOT_SUPPORTED, "Dryer humidity target not available"};
    }
    spdlog::info("[AmsBackendMock] start_drying_to_humidity: target {}%", humidity_pct);
    return start_drying(temp_c, duration_min, fan_pct, unit);
}

std::vector<helix::printer::EnvironmentZone> AmsBackendMock::get_environment_zones(int unit) const {
    std::string mode;
    {
        // Read the mode under the lock, then release it: get_system_info() and
        // get_dryer_info() below take the same mutex.
        std::lock_guard<std::mutex> lock(mutex_);
        mode = resolve_environment_mode();
    }

    auto zones = AmsBackend::get_environment_zones(unit);
    if (mode == "capped") {
        helix::printer::queue_zones_waiting_for_the_cap(zones);
    }
    return zones;
}

AmsError AmsBackendMock::start_drying(float temp_c, int duration_min, int fan_pct, int unit) {
    spdlog::info("[AmsBackendMock] start_drying: {}°C for {}min, fan {}%, unit {}", temp_c,
                 duration_min, fan_pct, unit);

    int speed_x;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!dryer_enabled_) {
            return AmsError{AmsResult::NOT_SUPPORTED, "Dryer not available"};
        }

        dryer_stop_requested_ = true;
        speed_x = effective_dryer_speed_x();
    }

    if (dryer_thread_running_.exchange(false)) {
        if (dryer_thread_.joinable()) {
            dryer_thread_.join();
        }
    }

    float start_temp;
    int initial_elapsed_min;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        dryer_stop_requested_ = false;

        // Optional one-shot head start so a mock session can begin partway through.
        initial_elapsed_min = std::max(0, std::min(dryer_initial_elapsed_min_, duration_min));
        dryer_initial_elapsed_min_ = 0;

        dryer_state_.active = true;
        dryer_state_.target_temp_c = temp_c;
        dryer_state_.duration_min = duration_min;
        dryer_state_.remaining_min = duration_min - initial_elapsed_min;
        dryer_state_.fan_pct = (fan_pct >= 0) ? fan_pct : 50;
        // If starting past the heat-up ramp, present at target temperature already.
        start_temp = (initial_elapsed_min * 60 > 300) ? temp_c : dryer_state_.current_temp_c;
        dryer_state_.current_temp_c = start_temp;
        drying_unit_ = unit;
        mirror_dryer_to_unit(unit);
    }

    // Mark dryer thread as running BEFORE creating it
    dryer_thread_running_ = true;

    // Start simulation thread
    // speed_x: how many simulated seconds pass per real second
    // At default 60x: 1 real second = 1 simulated minute, so 4h completes in 4min
    dryer_thread_ = helix::make_thread(
        [this, temp_c, duration_min, speed_x, start_temp, initial_elapsed_min, unit]() {
            float current_temp = start_temp;
            int total_sec = duration_min * 60;              // Total simulated seconds
            int elapsed_sim_sec = initial_elapsed_min * 60; // Honor optional head start

            // Update interval: 100ms real time, but simulate speed_x/10 seconds
            // With speed_x=60: each 100ms tick = 6 simulated seconds
            const int tick_ms = 100;
            const int sim_sec_per_tick = std::max(1, speed_x / 10);

            // Temperature ramping: reach 95% of target in first 5 minutes (300 sim sec)
            // Then hold at target. Typical heater behavior.
            const int ramp_time_sec = 300; // 5 minutes to reach target

            spdlog::debug("[AmsBackendMock] Dryer starting: target={}°C, duration={}min, speed={}x",
                          temp_c, duration_min, speed_x);

            while (!dryer_stop_requested_ && elapsed_sim_sec < total_sec) {
                std::this_thread::sleep_for(std::chrono::milliseconds(tick_ms));
                elapsed_sim_sec += sim_sec_per_tick;

                // Temperature simulation: exponential approach to target
                // During ramp phase: aggressive heating
                // After ramp: maintain at target with small fluctuations
                float temp_diff = temp_c - current_temp;
                if (elapsed_sim_sec < ramp_time_sec) {
                    // Ramp phase: approach target quickly (time constant ~60 sec)
                    current_temp += temp_diff * 0.05f * sim_sec_per_tick;
                } else {
                    // Holding phase: maintain with minor fluctuation
                    current_temp = temp_c + (static_cast<float>(std::rand() % 100) / 100.0f - 0.5f);
                }

                current_temp = std::max(25.0f, std::min(current_temp, temp_c + 1.0f));

                int remaining_min = std::max(0, (total_sec - elapsed_sim_sec) / 60);

                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    dryer_state_.current_temp_c = current_temp;
                    dryer_state_.remaining_min = remaining_min;
                    mirror_dryer_to_unit(unit);
                }

                // Emit state change every tick for smooth UI updates
                emit_event(EVENT_STATE_CHANGED);
            }

            // Drying complete or stopped - simulate cool-down
            {
                std::lock_guard<std::mutex> lock(mutex_);
                dryer_state_.active = false;
                dryer_state_.target_temp_c = 0.0f;
                dryer_state_.remaining_min = 0;
                dryer_state_.fan_pct = 0;
                // Start cooling from current temp (not instant)
                drying_unit_ = -1;
                mirror_dryer_to_unit(unit);
            }
            emit_event(EVENT_STATE_CHANGED);

            for (int i = 0; i < 10 && !dryer_stop_requested_; ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(tick_ms));
                float room_temp = 25.0f;
                current_temp = current_temp * 0.8f + room_temp * 0.2f; // Cool towards room temp
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    dryer_state_.current_temp_c = current_temp;
                    mirror_dryer_to_unit(unit);
                }
                emit_event(EVENT_STATE_CHANGED);
            }

            // Final room temp (skip if shutting down)
            if (!dryer_stop_requested_) {
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    dryer_state_.current_temp_c = 25.0f;
                    mirror_dryer_to_unit(unit);
                }
                emit_event(EVENT_STATE_CHANGED);
                spdlog::info("[AmsBackendMock] Drying complete/stopped, cooled to room temp");
            }
        });

    emit_event(EVENT_STATE_CHANGED);
    return AmsError{AmsResult::SUCCESS};
}

void AmsBackendMock::begin_gate_cycle_locked(const std::vector<int>& gates) {
    std::fill(gate_drying_.begin(), gate_drying_.end(), helix::printer::ZoneDryingState::Idle);
    bool first = true;
    for (int gate : gates) {
        if (gate < 0 || static_cast<size_t>(gate) >= gate_drying_.size()) {
            continue;
        }
        gate_drying_[static_cast<size_t>(gate)] = first ? helix::printer::ZoneDryingState::Active
                                                        : helix::printer::ZoneDryingState::Queued;
        first = false;
    }
}

AmsError AmsBackendMock::start_drying_request(const DryingRequest& request) {
    bool per_gate = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        per_gate = resolve_environment_mode() == "emu_dryer";
        if (per_gate) {
            std::vector<int> gates = request.gates;
            if (gates.empty()) {
                for (const auto& u : system_info_.units) {
                    if (u.unit_index == request.unit) {
                        for (int i = 0; i < u.slot_count; ++i) {
                            gates.push_back(u.first_slot_global_index + i);
                        }
                    }
                }
            }
            spdlog::info("[AmsBackendMock] Drying {} gate(s) on unit {}{}", gates.size(),
                         request.unit, request.rotate ? ", rotating spools" : "");
            begin_gate_cycle_locked(gates);
        }
    }
    if (!per_gate) {
        return IDryer::start_drying_request(request);
    }
    return start_drying(request.temp_c, request.duration_min, request.fan_pct, request.unit);
}

AmsError AmsBackendMock::stop_drying_gates(int unit, const std::vector<int>& gates) {
    using helix::printer::ZoneDryingState;
    auto live = [](ZoneDryingState st) {
        return st == ZoneDryingState::Active || st == ZoneDryingState::Queued;
    };
    bool per_gate = false;
    bool any_left = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        per_gate = resolve_environment_mode() == "emu_dryer";
        if (per_gate) {
            for (size_t g = 0; g < gate_drying_.size(); ++g) {
                const bool named = gates.empty() || std::find(gates.begin(), gates.end(),
                                                              static_cast<int>(g)) != gates.end();
                if (named && live(gate_drying_[g])) {
                    gate_drying_[g] = ZoneDryingState::Cancelled;
                }
            }
            any_left = std::any_of(gate_drying_.begin(), gate_drying_.end(), live);
            // The next waiting gate takes the heater.
            if (std::none_of(gate_drying_.begin(), gate_drying_.end(),
                             [](ZoneDryingState st) { return st == ZoneDryingState::Active; })) {
                const auto next =
                    std::find(gate_drying_.begin(), gate_drying_.end(), ZoneDryingState::Queued);
                if (next != gate_drying_.end()) {
                    *next = ZoneDryingState::Active;
                }
            }
        }
    }
    if (!per_gate) {
        return IDryer::stop_drying_gates(unit, gates);
    }
    if (any_left) {
        emit_event(EVENT_STATE_CHANGED);
        return AmsError{AmsResult::SUCCESS};
    }
    return stop_drying(unit);
}

AmsError AmsBackendMock::stop_drying(int unit) {
    spdlog::info("[AmsBackendMock] stop_drying: unit {}", unit);

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!dryer_enabled_) {
            return AmsError{AmsResult::NOT_SUPPORTED, "Dryer not available"};
        }

        if (!dryer_state_.active) {
            return AmsError{AmsResult::SUCCESS}; // Already stopped
        }

        // A box that is not the one running has nothing to stop. Without this a Stop on
        // a queued box would end the cycle in the box beside it.
        if (unit >= 0 && drying_unit_ >= 0 && unit != drying_unit_) {
            return AmsError{AmsResult::SUCCESS};
        }

        dryer_stop_requested_ = true;
    }

    if (dryer_thread_running_.exchange(false)) {
        if (dryer_thread_.joinable()) {
            dryer_thread_.join();
        }
    }

    return AmsError{AmsResult::SUCCESS};
}

// Realistic mode implementation

void AmsBackendMock::set_realistic_mode(bool enabled) {
    std::lock_guard<std::mutex> lock(mutex_);
    realistic_mode_ = enabled;
    spdlog::info("[AmsBackendMock] Realistic mode {}", enabled ? "enabled" : "disabled");
}

bool AmsBackendMock::is_realistic_mode() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return realistic_mode_;
}

void AmsBackendMock::apply_remap_overrides(const std::string& csv) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!slots_.is_initialized()) {
        spdlog::warn("[AmsBackendMock] apply_remap_overrides: registry not initialized; ignoring");
        return;
    }

    // Parse "tool:slot" pairs separated by commas into a FORWARD map. Slot
    // numbers are 0-based global indices, matching SlotInfo::global_index.
    //
    // Collected first and applied in one slots_.set_tool_map() call at the end,
    // for two reasons. It clears every prior mapping as a side effect, so a
    // partial CSV still lands deterministically (unlisted tools fall back to
    // color/positional). And it writes BOTH directions: stamping mapped_tool
    // straight onto the registry entries leaves the registry's forward map
    // untouched, so the UI is handed two mappings that disagree, and a test
    // written against that tests a state no backend can produce.
    std::vector<int> forward;
    std::stringstream ss(csv);
    std::string pair;
    while (std::getline(ss, pair, ',')) {
        auto colon = pair.find(':');
        if (colon == std::string::npos) {
            continue;
        }
        try {
            int tool = std::stoi(pair.substr(0, colon));
            int slot = std::stoi(pair.substr(colon + 1));
            if (tool < 0) {
                spdlog::warn("[AmsBackendMock] Remap: negative tool in '{}'", pair);
                continue;
            }
            if (!slots_.is_valid_index(slot)) {
                spdlog::warn("[AmsBackendMock] Remap: slot {} out of range", slot);
                continue;
            }
            if (tool >= static_cast<int>(forward.size())) {
                forward.resize(static_cast<size_t>(tool) + 1, -1);
            }
            // A slot claimed twice cannot be expressed in the reverse direction
            // (one mapped_tool per lane), so say so rather than silently letting
            // the later pair win the badge while both keep their forward entry.
            auto dup = std::find(forward.begin(), forward.end(), slot);
            if (dup != forward.end()) {
                spdlog::warn("[AmsBackendMock] Remap: slot {} already claimed by T{}; "
                             "T{} will share the forward entry but not the lane badge",
                             slot, std::distance(forward.begin(), dup), tool);
            }
            forward[static_cast<size_t>(tool)] = slot;
            spdlog::info("[AmsBackendMock] Remap: T{} -> slot {}", tool, slot);
        } catch (const std::exception&) {
            spdlog::warn("[AmsBackendMock] Remap: bad pair '{}'", pair);
        }
    }

    slots_.set_tool_map(forward);
}

bool AmsBackendMock::slot_has_prep_sensor(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    // Every persona's lanes carry an entry sensor.
    return slots_.is_valid_index(slot_index);
}

void AmsBackendMock::set_slot_at_feeder(int slot_index) {
    std::lock_guard<std::mutex> lock(mutex_);
    slot_at_feeder_ = slot_index;
}

int AmsBackendMock::effective_dryer_speed_x() const {
    // The dryer's own multiplier composed over --sim-speed, so one flag carries
    // the drying cycle with it.
    return static_cast<int>(helix::sim::SimSpeed::global().composed_with(dryer_speed_x_).factor());
}

void AmsBackendMock::mirror_dryer_to_unit(int unit) {
    if (unit < 0 || static_cast<size_t>(unit) >= unit_dryers_.size()) {
        return;
    }
    DryerInfo& d = unit_dryers_[static_cast<size_t>(unit)];
    d.active = dryer_state_.active;
    d.current_temp_c = dryer_state_.current_temp_c;
    d.target_temp_c = dryer_state_.target_temp_c;
    d.duration_min = dryer_state_.duration_min;
    d.remaining_min = dryer_state_.remaining_min;
    d.fan_pct = dryer_state_.fan_pct;
}

int AmsBackendMock::get_effective_delay_ms(int base_ms, float variance) const {
    int effective = helix::sim::SimSpeed::global().shorten_wait_ms(base_ms);

    if (variance > 0.0f && effective > 0) {
        // Random factor between (1-variance) and (1+variance)
        float random_factor = static_cast<float>(std::rand() % 1000) / 1000.0f; // 0.0-0.999
        float factor = 1.0f + (random_factor - 0.5f) * 2.0f * variance;
        effective = static_cast<int>(effective * factor);
    }

    return std::max(1, effective); // At least 1ms
}

void AmsBackendMock::set_action(AmsAction action, const std::string& detail) {
    std::lock_guard<std::mutex> lock(mutex_);
    system_info_.action = action;
    system_info_.operation_detail = detail;
}

void AmsBackendMock::run_load_segment_animation(int slot_index,
                                                InterruptibleSleep interruptible_sleep) {
    int total_animation_ms = realistic_mode_
                                 ? get_effective_delay_ms(kSegmentAnimationBaseMs, kLoadingVariance)
                                 : get_effective_delay_ms(operation_delay_ms_);
    int segment_delay = total_animation_ms / 6;

    const PathSegment load_sequence[] = {
        PathSegment::SPOOL,  PathSegment::PREP,     PathSegment::LANE,  PathSegment::HUB,
        PathSegment::OUTPUT, PathSegment::TOOLHEAD, PathSegment::NOZZLE};

    for (auto seg : load_sequence) {
        if (shutdown_requested_ || cancel_requested_)
            return;

        {
            std::lock_guard<std::mutex> lock(mutex_);
            filament_segment_ = seg;
            system_info_.current_slot = slot_index; // Set active slot early for visualization
        }
        emit_event(EVENT_STATE_CHANGED);
        if (!interruptible_sleep(segment_delay))
            return;
    }
}

void AmsBackendMock::run_unload_segment_animation(InterruptibleSleep interruptible_sleep) {
    int total_animation_ms = realistic_mode_
                                 ? get_effective_delay_ms(kSegmentAnimationBaseMs, kLoadingVariance)
                                 : get_effective_delay_ms(operation_delay_ms_);
    int segment_delay = total_animation_ms / 6;

    const PathSegment unload_sequence[] = {
        PathSegment::NOZZLE, PathSegment::TOOLHEAD, PathSegment::OUTPUT, PathSegment::HUB,
        PathSegment::LANE,   PathSegment::PREP,     PathSegment::SPOOL,  PathSegment::NONE};

    for (auto seg : unload_sequence) {
        if (shutdown_requested_ || cancel_requested_)
            return;

        {
            std::lock_guard<std::mutex> lock(mutex_);
            filament_segment_ = seg;
        }
        spdlog::debug("[AmsBackendMock] Unload step: segment={}, delay={}ms", static_cast<int>(seg),
                      segment_delay);
        emit_event(EVENT_STATE_CHANGED);
        if (!interruptible_sleep(segment_delay))
            return;
    }
}

void AmsBackendMock::finalize_load_state(int slot_index) {
    std::lock_guard<std::mutex> lock(mutex_);
    system_info_.filament_loaded = true;
    filament_segment_ = PathSegment::NOZZLE;
    if (slot_index >= 0) {
        system_info_.current_slot = slot_index;
        system_info_.current_tool = slot_index;
        auto* entry = slots_.get_mut(slot_index);
        if (entry) {
            entry->info.status = SlotStatus::LOADED;
        }
    }
    system_info_.action = AmsAction::IDLE;
    system_info_.operation_detail.clear();
    system_info_.pending_target_slot = -1;
}

void AmsBackendMock::finalize_unload_state(AmsAction then, const std::string& then_detail) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (system_info_.current_slot >= 0) {
        auto* entry = slots_.get_mut(system_info_.current_slot);
        if (entry) {
            entry->info.status = SlotStatus::AVAILABLE;
        }
    }
    system_info_.filament_loaded = false;
    system_info_.current_slot = -1;
    filament_segment_ = PathSegment::NONE;
    // A cancel that landed mid-unload has already set IDLE; handing over to the
    // next phase would bring the operation back to life.
    if (system_info_.action == AmsAction::IDLE) {
        then = AmsAction::IDLE;
    }
    system_info_.action = then;
    system_info_.operation_detail = then == AmsAction::IDLE ? std::string{} : then_detail;
}

void AmsBackendMock::execute_load_operation(int slot_index,
                                            InterruptibleSleep interruptible_sleep) {
    if (realistic_mode_) {
        spdlog::debug("[AmsBackendMock] Load phase: HEATING");
        set_action(AmsAction::HEATING, "Heating nozzle for load");
        emit_event(EVENT_STATE_CHANGED);
        if (!interruptible_sleep(get_effective_delay_ms(kHeatingBaseMs, kHeatingVariance)))
            return;
        if (shutdown_requested_ || cancel_requested_)
            return;

        // Slot labels are 1-based; slot_index is 0-based.
        spdlog::debug("[AmsBackendMock] Load phase: LOADING (segment animation)");
        set_action(AmsAction::LOADING,
                   "Loading from slot " + std::to_string(helix::ui::lane_number(slot_index)));
        emit_event(EVENT_STATE_CHANGED);
    }

    run_load_segment_animation(slot_index, interruptible_sleep);
    if (shutdown_requested_ || cancel_requested_)
        return;

    if (realistic_mode_ && system_info_.supports_purge) {
        spdlog::debug("[AmsBackendMock] Load phase: PURGING");
        set_action(AmsAction::PURGING, "Purging filament");
        emit_event(EVENT_STATE_CHANGED);
        if (!interruptible_sleep(get_effective_delay_ms(kPurgingBaseMs, kPurgingVariance)))
            return;
        if (shutdown_requested_ || cancel_requested_)
            return;
    }

    finalize_load_state(slot_index);
}

void AmsBackendMock::execute_unload_operation(InterruptibleSleep interruptible_sleep,
                                              AmsAction then, const std::string& then_detail) {
    if (realistic_mode_) {
        // Shorter heat: only enough for a clean cut.
        spdlog::debug("[AmsBackendMock] Unload phase: HEATING");
        set_action(AmsAction::HEATING, "Heating for cut");
        emit_event(EVENT_STATE_CHANGED);
        if (!interruptible_sleep(get_effective_delay_ms(kHeatingBaseMs / 2, kHeatingVariance)))
            return;
        if (shutdown_requested_ || cancel_requested_)
            return;

        spdlog::debug("[AmsBackendMock] Unload phase: CUTTING");
        set_action(AmsAction::CUTTING, "Cutting filament");
        emit_event(EVENT_STATE_CHANGED);
        if (!interruptible_sleep(get_effective_delay_ms(kCuttingBaseMs, kTipVariance)))
            return;
        if (shutdown_requested_ || cancel_requested_)
            return;

        spdlog::debug("[AmsBackendMock] Unload phase: UNLOADING (segment animation)");
        set_action(AmsAction::UNLOADING, "Retracting filament");
        emit_event(EVENT_STATE_CHANGED);
    }

    run_unload_segment_animation(interruptible_sleep);
    if (shutdown_requested_ || cancel_requested_)
        return;

    finalize_unload_state(then, then_detail);
}

void AmsBackendMock::execute_tool_change_operation(int target_slot,
                                                   InterruptibleSleep interruptible_sleep) {
    // Unload the current filament, handing straight over to the next
    // phase. Realistic mode selects the slot first; simple mode goes to
    // LOADING so UI elements (slot pulse, step progress) stay active.
    const std::string lane = std::to_string(helix::ui::lane_number(target_slot));
    if (realistic_mode_) {
        execute_unload_operation(interruptible_sleep, AmsAction::SELECTING,
                                 "Selecting slot " + lane);
    } else {
        execute_unload_operation(interruptible_sleep, AmsAction::LOADING, "Loading slot " + lane);
    }
    if (shutdown_requested_ || cancel_requested_)
        return;
    emit_event(EVENT_STATE_CHANGED);

    if (realistic_mode_) {
        spdlog::debug("[AmsBackendMock] Tool change phase: SELECTING slot {}", target_slot);
        if (!interruptible_sleep(get_effective_delay_ms(kSelectingBaseMs, kSelectingVariance)))
            return;
        if (shutdown_requested_ || cancel_requested_)
            return;
    }

    execute_load_operation(target_slot, interruptible_sleep);
}

void AmsBackendMock::schedule_recovery_sequence() {
    wait_for_operation_thread();

    shutdown_requested_ = false;
    cancel_requested_ = false;

    // Mark thread as running BEFORE creating it (for safe shutdown)
    operation_thread_running_ = true;

    operation_thread_ = helix::make_thread([this]() {
        InterruptibleSleep interruptible_sleep = [this](int ms) -> bool {
            std::unique_lock<std::mutex> lock(shutdown_mutex_);
            return !shutdown_cv_.wait_for(lock, std::chrono::milliseconds(ms), [this] {
                return shutdown_requested_.load() || cancel_requested_.load();
            });
        };

        spdlog::debug("[AmsBackendMock] Recovery phase: CHECKING");
        set_action(AmsAction::CHECKING, "Checking system state");
        emit_event(EVENT_STATE_CHANGED);
        if (!interruptible_sleep(get_effective_delay_ms(kCheckingBaseMs, kCheckingVariance)))
            return;
        if (shutdown_requested_ || cancel_requested_)
            return;

        {
            std::lock_guard<std::mutex> lock(mutex_);
            system_info_.action = AmsAction::IDLE;
            system_info_.operation_detail.clear();
            error_segment_ = PathSegment::NONE;
        }
        emit_event(EVENT_STATE_CHANGED);
        spdlog::info("[AmsBackendMock] Recovery complete (realistic mode)");
    });
}

void AmsBackendMock::emit_event(const std::string& event, const std::string& data) {
    EventCallback cb;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        cb = event_callback_;
    }

    if (cb) {
        cb(event, data);
    }
}

void AmsBackendMock::schedule_completion(AmsAction action, const std::string& complete_event,
                                         int slot_index) {
    wait_for_operation_thread();

    shutdown_requested_ = false;
    cancel_requested_ = false;

    // Mark thread as running BEFORE creating it (for safe shutdown)
    operation_thread_running_ = true;

    // Check if this is a tool change (complete_event signals intent)
    bool is_tool_change = (complete_event == kEventToolChanged);

    operation_thread_ =
        helix::make_thread([this, action, complete_event, slot_index, is_tool_change]() {
            // Helper lambda for interruptible sleep (returns false if cancelled/shutdown)
            InterruptibleSleep interruptible_sleep = [this](int ms) -> bool {
                std::unique_lock<std::mutex> lock(shutdown_mutex_);
                return !shutdown_cv_.wait_for(lock, std::chrono::milliseconds(ms), [this] {
                    return shutdown_requested_.load() || cancel_requested_.load();
                });
            };

            // Sliced so a notify sent between the check and the wait costs one
            // slice instead of the whole hold.
            while (operations_held_ && !shutdown_requested_ && !cancel_requested_) {
                std::unique_lock<std::mutex> lock(shutdown_mutex_);
                shutdown_cv_.wait_for(lock, std::chrono::milliseconds(10));
            }

            if (is_tool_change) {
                // Tool change uses special operation with SELECTING phase
                execute_tool_change_operation(slot_index, interruptible_sleep);
            } else if (action == AmsAction::LOADING) {
                // Use phase executor (handles both realistic and simple modes)
                execute_load_operation(slot_index, interruptible_sleep);
            } else if (action == AmsAction::UNLOADING) {
                // Use phase executor (handles both realistic and simple modes)
                execute_unload_operation(interruptible_sleep);
            } else {
                if (!interruptible_sleep(get_effective_delay_ms(operation_delay_ms_)))
                    return;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    system_info_.action = AmsAction::IDLE;
                    system_info_.operation_detail.clear();
                }
            }

            if (shutdown_requested_ || cancel_requested_)
                return; // Final check before emitting

            emit_event(complete_event, slot_index >= 0 ? std::to_string(slot_index) : "");
            emit_event(EVENT_STATE_CHANGED);
        });
}

// Endless spool implementation

helix::printer::EndlessSpoolCapabilities AmsBackendMock::get_endless_spool_capabilities() const {
    std::lock_guard<std::mutex> lock(mutex_);
    using namespace helix::printer;

    EndlessSpoolCapabilities caps;
    if (!endless_spool_supported_) {
        return caps; // Unsupported / Unknown / ReadOnly
    }
    caps.availability = EndlessSpoolAvailability::Available;
    caps.enabled =
        system_info_.endless_spool_enabled ? EndlessSpoolEnabled::On : EndlessSpoolEnabled::Off;
    if (endless_spool_editable_) {
        caps.editability = EndlessSpoolEditability::PerSlot;
    } else {
        // Read-only-but-present, the shape CFS and a multi-unit MMU have.
        caps.editability = EndlessSpoolEditability::ReadOnly;
        caps.restriction = EndlessSpoolRestriction::FirmwareManaged;
    }
    return caps;
}

helix::printer::EndlessSpoolConfig AmsBackendMock::get_endless_spool_config() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return helix::printer::endless_spool_config_from_edges(slots_.backup_edges());
}

AmsError AmsBackendMock::apply_endless_spool_backup(int slot_index, int backup_slot) {
    std::lock_guard<std::mutex> lock(mutex_);
    slots_.set_backup(slot_index, backup_slot);
    spdlog::info("[AmsBackendMock] Set slot {} backup to {}", slot_index, backup_slot);
    return AmsErrorHelper::success();
}

// Tool mapping implementation

AmsBackendMock::RemapStrategy AmsBackendMock::get_remap_strategy() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return remap_strategy_;
}

bool AmsBackendMock::remap_ready() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return remap_ready_;
}

bool AmsBackendMock::owns_tool_mapping_table() const {
    // Every mode stands in for a lane-multiplexing backend, which owns one.
    return true;
}

void AmsBackendMock::set_remap_strategy(RemapStrategy strategy) {
    std::lock_guard<std::mutex> lock(mutex_);
    remap_strategy_ = strategy;
}

void AmsBackendMock::set_firmware_picks_lanes_at_print(bool picks) {
    std::lock_guard<std::mutex> lock(mutex_);
    firmware_picks_lanes_at_print_ = picks;
}

bool AmsBackendMock::firmware_picks_lanes_at_print() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return firmware_picks_lanes_at_print_;
}

void AmsBackendMock::set_remap_ready(bool ready) {
    std::lock_guard<std::mutex> lock(mutex_);
    remap_ready_ = ready;
}

std::vector<int> AmsBackendMock::get_tool_mapping() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return slots_.build_system_info().tool_to_slot_map;
}

// Factory method implementations (in ams_backend.cpp, but included here for mock)

// Device actions implementation

std::vector<helix::printer::DeviceSection> AmsBackendMock::get_device_sections() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return mock_device_sections_;
}

std::vector<helix::printer::DeviceAction> AmsBackendMock::get_device_actions() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return mock_device_actions_;
}

AmsError AmsBackendMock::execute_device_action(const std::string& action_id,
                                               const std::any& value) {
    std::unique_lock<std::mutex> lock(mutex_);

    last_action_id_ = action_id;
    last_action_value_ = value;

    // Mock calibration wizard: simulate AFC_CALIBRATION action_prompt sequence
    if (action_id == "calibration_wizard") {
        // Copy callback before releasing lock — callback may chain into
        // UI code that queries backend state (would deadlock if lock held)
        auto cb = gcode_response_callback_;
        if (!cb) {
            spdlog::warn("[AMS Mock] Calibration wizard: no gcode response callback, skipping");
            return AmsErrorHelper::success();
        }

        spdlog::info("[AMS Mock] Simulating AFC calibration wizard action_prompt");
        lock.unlock();

        // Simulate a multi-step calibration prompt (matches real AFC behavior)
        cb("// action:prompt_begin AFC Calibration");
        cb("// action:prompt_text Lane calibration measures bowden tube length");
        cb("// action:prompt_text for accurate filament loading distances.");
        cb("// action:prompt_text ");
        cb("// action:prompt_text Select a lane to calibrate, or calibrate all lanes.");
        cb("// action:prompt_button_group_start");
        cb("// action:prompt_button Lane 1|RESPOND msg=\"AFC_CALIBRATION LANE=lane1\"|primary");
        cb("// action:prompt_button Lane 2|RESPOND msg=\"AFC_CALIBRATION LANE=lane2\"|primary");
        cb("// action:prompt_button Lane 3|RESPOND msg=\"AFC_CALIBRATION LANE=lane3\"|primary");
        cb("// action:prompt_button Lane 4|RESPOND msg=\"AFC_CALIBRATION LANE=lane4\"|primary");
        cb("// action:prompt_button_group_end");
        cb("// action:prompt_button Calibrate All|RESPOND msg=\"AFC_CALIBRATION ALL=1\"|secondary");
        cb("// action:prompt_footer_button Cancel|RESPOND msg=\"AFC_CALIBRATION CANCEL=1\"|error");
        cb("// action:prompt_show");

        return AmsErrorHelper::success();
    }

    for (const auto& action : mock_device_actions_) {
        if (action.id == action_id) {
            if (!action.enabled) {
                return AmsErrorHelper::not_supported(action.disable_reason);
            }
            // std::any's type() returns a std::type_info, which needs RTTI; the
            // firmware builds -fno-rtti. Presence is all the log was really
            // conveying — the mangled name told nobody anything useful.
            spdlog::info("[AMS Mock] Executed device action: {} with value: {}", action_id,
                         value.has_value() ? "set" : "none");

            // Surface brief status-display feedback for the selector-context
            // servo / gear-sync commands so --test mirrors real Happy Hare.
            // These are instant on hardware (no AmsAction enum of their own);
            // the cascade prioritizes the non-empty operation_detail, so the
            // SELECTING enum passed to simulate_transient_action is never shown
            // — only the detail string is. Release the lock first since
            // simulate_transient_action re-acquires mutex_ and emits events.
            std::string detail;
            if (action_id == "servo_up") {
                detail = "Servo up";
            } else if (action_id == "servo_move") {
                detail = "Servo move";
            } else if (action_id == "servo_down") {
                detail = "Servo down";
            } else if (action_id == "gear_sync") {
                // Pointer-form any_cast: returns null on a type mismatch rather
                // than throwing, and libstdc++ implements it by comparing the
                // stored manager function, so it works under -fno-rtti.
                bool on = false;
                if (const bool* held = std::any_cast<bool>(&value)) {
                    on = *held;
                }
                detail = on ? "Gear motor synced" : "Gear motor released";
            }

            if (!detail.empty() && system_info_.type == AmsType::HAPPY_HARE) {
                lock.unlock();
                return simulate_transient_action(AmsAction::SELECTING, detail);
            }

            return AmsErrorHelper::success();
        }
    }

    return AmsErrorHelper::not_supported("Unknown action: " + action_id);
}

void AmsBackendMock::set_device_sections(std::vector<helix::printer::DeviceSection> sections) {
    std::lock_guard<std::mutex> lock(mutex_);
    mock_device_sections_ = std::move(sections);
}

void AmsBackendMock::set_device_actions(std::vector<helix::printer::DeviceAction> actions) {
    std::lock_guard<std::mutex> lock(mutex_);
    mock_device_actions_ = std::move(actions);
}

std::pair<std::string, std::any> AmsBackendMock::get_last_executed_action() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return {last_action_id_, last_action_value_};
}

std::optional<int> AmsBackendMock::last_unload_slot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return last_unload_slot_;
}

void AmsBackendMock::clear_last_executed_action() {
    std::lock_guard<std::mutex> lock(mutex_);
    last_action_id_.clear();
    last_action_value_.reset();
}

void AmsBackendMock::set_gcode_response_callback(std::function<void(const std::string&)> callback) {
    std::lock_guard<std::mutex> lock(mutex_);
    gcode_response_callback_ = std::move(callback);
    spdlog::debug("[AMS Mock] Gcode response callback {}",
                  gcode_response_callback_ ? "set" : "cleared");
}

void AmsBackendMock::set_initial_state_scenario(const std::string& scenario) {
    initial_state_scenario_ = scenario;
    spdlog::debug("[AMS Mock] Initial state scenario set to '{}'", scenario);
}

// Factory method implementations (in ams_backend.cpp, but included here for mock)

std::unique_ptr<AmsBackend> AmsBackend::create_mock(int slot_count) {
    return std::make_unique<AmsBackendMock>(slot_count);
}

} // namespace helix
