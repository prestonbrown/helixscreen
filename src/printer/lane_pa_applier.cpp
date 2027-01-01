// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "lane_pa_applier.h"

#include "ams_loaded_lane_key.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/observer_factory.h"
#include "core/run_after.h"
#include "core/update_queue.h"
#include "file_analysis.h"
#include "i_moonraker_api.h"
#include "i_moonraker_client.h"
#include "i_moonraker_sub_apis.h"
#include "json_utils.h"
#include "klipper_extruder_naming.h"
#include "material_z_offset_state.h"
#include "nozzle_size.h"
#include "pa_tuning.h"
#include "print_lifecycle_state.h"
#include "print_start_inputs.h"
#include "printer_plugin_status_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "spool_tag_controller.h"
#include "tool_state.h"
#include "tune_change_log.h"
#include "tune_controller.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>

#include "hv/json.hpp"

namespace helix::lane_pa {

using helix::ui::observe;

LanePaApplier::LanePaApplier() : footer_reader_(std::make_unique<FileStartFactsLoader>(nullptr)) {}

LanePaApplier::~LanePaApplier() = default;

LanePaApplier& LanePaApplier::instance() {
    static LanePaApplier applier;
    return applier;
}

LanePaApplier& applier() {
    return LanePaApplier::instance();
}

void LanePaApplier::set_sender(Sender sender) {
    sender_ = std::move(sender);
}

void LanePaApplier::set_script_sender(ScriptSender sender) {
    script_sender_ = std::move(sender);
}

std::map<std::string, std::pair<std::string, float>> LanePaApplier::sent_rows() const {
    return job_ ? job_->sent : std::map<std::string, std::pair<std::string, float>>{};
}

void LanePaApplier::update_from_status(const nlohmann::json& status) {
    const nlohmann::json* object = json_util::find_member(status, "helix_lane_pa");
    if (object == nullptr) {
        return;
    }
    if (const nlohmann::json* available = json_util::find_member(*object, "available");
        available != nullptr && available->is_boolean()) {
        companion_available_ = available->get<bool>();
    }
}

void LanePaApplier::attach() {
    // The printer's status may have named the companion before discovery attaches.
    const bool companion = companion_available_;
    detach();
    companion_available_ = companion;
    auto& ams = AmsState::instance();
    auto& tools = ToolState::instance();
    const auto changed = [](LanePaApplier* self, int) { self->on_lanes_changed(); };
    if (ams.are_subjects_initialized()) {
        slots_observer_ = observe<int>(ams.get_slots_version_subject(), this, changed,
                                       ams.get_subjects_lifetime());
    }
    auto& print = get_printer_state().print_state();
    state_observer_ = observe<int>(
        print.get_print_lifecycle_subject(), this,
        [](LanePaApplier* self, int) { self->on_print_state_changed(); },
        get_printer_state().get_subjects_lifetime());
    preparing_observer_ = observe<int>(
        print.get_preparing_epoch_subject(), this,
        [](LanePaApplier* self, int epoch) {
            if (epoch == 0) {
                self->on_preparing_retired();
            }
        },
        get_printer_state().get_subjects_lifetime());
    if (tools.subjects_initialized()) {
        tool_observer_ = observe<int>(tools.get_active_tool_subject(), this, changed,
                                      tools.get_subjects_lifetime());
    }
}

void LanePaApplier::detach() {
    // The printer is going: a held start must never reach it, nor the next one.
    drop_start();
    slots_observer_.reset();
    tool_observer_.reset();
    state_observer_.reset();
    preparing_observer_.reset();
    lifetime_.invalidate();
    footer_reader_->cancel();
    // The next printer says for itself whether it has the companion.
    companion_available_ = false;
    job_.reset();
    job_sets_pa_.reset();
    reads_out_ = false;
    ++job_generation_;
    seen_.clear();
    config_k_.clear();
    filament_k_.clear();
    baselined_ = false;
}

void LanePaApplier::on_lanes_changed() {
    auto& ams = AmsState::instance();
    const auto& tools = ToolState::instance().tools();
    const int active = ToolState::instance().active_tool_index();

    std::map<std::string, int> tools_on;
    for (const ToolInfo& tool : tools) {
        ++tools_on[tool.effective_heater()];
    }
    std::map<std::string, Feeding> now;
    std::map<std::string, SlotInfo> lane_of;
    for (size_t i = 0; i < tools.size(); ++i) {
        const int tool = static_cast<int>(i);
        const std::string extruder = tools[i].effective_heater();
        // Where lanes share one extruder the active tool's lane is what feeds it; each lane
        // of a tool changer feeds its own.
        if (now.count(extruder) > 0 && tool != active) {
            continue;
        }
        const auto lane = ams.lane_feeding_tool(tool);
        if (!lane) {
            continue;
        }
        const LinkedSpool link = spool_link_of(lane->info);
        Feeding feeding;
        feeding.tool = tools_on[extruder] > 1 ? (tool == active ? tool : -1) : tool;
        feeding.slot = lane->slot;
        feeding.spoolman_id = link.spoolman_id;
        feeding.local_spool_id = link.local_spool_id;
        now[extruder] = feeding;
        lane_of[extruder] = lane->info;
    }

    // A K saved or edited while a job runs resends its row; the table is only data, so it is
    // safe under a print.
    if (job_ && job_->table_started) {
        send_table();
    }

    if (!baselined_) {
        // The first look is what was already there, not a lane starting to feed.
        baselined_ = !now.empty();
        seen_ = std::move(now);
        return;
    }
    for (const auto& [extruder, feeding] : now) {
        const auto before = seen_.find(extruder);
        if (before != seen_.end() && before->second == feeding) {
            continue;
        }
        apply(extruder, &lane_of[extruder], feeding.slot, std::nullopt, true,
              "lane " + std::to_string(feeding.slot));
    }
    seen_ = std::move(now);
}

void LanePaApplier::on_spoolman_spool(const SpoolInfo& spool) {
    auto& ams = AmsState::instance();
    auto& state = get_printer_state();
    std::vector<helix::pa::SpoolOnExtruder> mounted;
    const auto& tools = ToolState::instance().tools();
    for (size_t i = 0; i < tools.size(); ++i) {
        const auto lane = ams.lane_feeding_tool(static_cast<int>(i));
        if (lane && lane->info.spoolman_id > 0) {
            mounted.push_back({lane->info.spoolman_id, tools[i].effective_heater()});
        }
    }
    const std::string extruder = helix::pa::extruder_for_spool(
        spool.id, mounted, state.temperature_state().active_extruder_name());

    std::optional<SlotInfo> lane;
    const int slot = ams.lane_holding_spool(LinkedSpool::spoolman(spool.id), -1);
    if (slot >= 0) {
        if (const AmsBackend* backend = ams.get_backend()) {
            lane = backend->get_slot_info(slot);
        }
    }
    apply(extruder, lane ? &*lane : nullptr, slot, spool.pressure_advance, false,
          "Spoolman spool " + std::to_string(spool.id));
}

void LanePaApplier::apply(const std::string& extruder, const SlotInfo* lane, int slot,
                          std::optional<float> filament_k, bool may_fetch, const std::string& why) {
    if (!is_extruder_name(extruder)) {
        // Several tools share this nozzle's motor, whose one K belongs to the mounted tool.
        spdlog::info("[LanePaApplier] {}: {} has no pressure advance of its own", why, extruder);
        return;
    }
    auto& state = get_printer_state();
    Inputs in;
    in.printing = job_holds_machine(state.print_state().get_print_lifecycle());
    in.nonlinear_model = state.temperature_state().extruder_pa_model(extruder).nonlinear();
    in.owned_elsewhere = helix::spool_tags::controller().owns_pressure_advance();
    if (lane != nullptr && lane->pressure_advance.has_value()) {
        in.lane = LaneK{*lane->pressure_advance, lane->pressure_advance_nozzle_mm};
    }
    in.filament_k = filament_k;
    in.nozzle_mm = helix::nozzle_size::nozzle_on_extruder(state, extruder);
    in.live_k = state.temperature_state().extruder_pressure_advance(extruder);

    const Decision decision = decide_activation(in);
    if (decision.skip == Skip::NothingSaved && may_fetch && lane != nullptr &&
        lane->spoolman_id > 0) {
        fetch_filament_k_then_apply(extruder, slot, lane->spoolman_id, why);
        return;
    }
    if (decision.skip != Skip::None) {
        static constexpr const char* kReasons[] = {"",
                                                   "during a print",
                                                   "a nonlinear model runs on the extruder",
                                                   "the spool tag reader sets PA",
                                                   "nothing saved",
                                                   "already applied"};
        spdlog::info("[LanePaApplier] {}: {} not applied ({})", why, extruder,
                     kReasons[static_cast<size_t>(decision.skip)]);
        return;
    }
    spdlog::info("[LanePaApplier] {}: K={:.4f} from the {} to {}", why, *decision.k,
                 source_name(decision.source), extruder);
    send(extruder, *decision.k);
}

std::string lane_key(const AmsBackend& backend, int slot, int tool) {
    const auto* key = backend.as<ILoadedLaneKey>();
    return key != nullptr ? key->loaded_lane_key(slot, tool) : std::string();
}

std::optional<std::string> script_param(const std::string& value) {
    if (value.empty()) {
        return std::nullopt;
    }
    bool plain = true;
    for (const char c : value) {
        const auto u = static_cast<unsigned char>(c);
        if (u < 0x20 || u == 0x7f) {
            return std::nullopt; // a newline starts another command
        }
        const bool word = std::isalnum(u) != 0 || u >= 0x80 || c == '_' || c == '.' || c == '-' ||
                          c == '/' || c == '+' || c == ':' || c == ',' || c == '=';
        plain = plain && word;
    }
    if (plain) {
        return value;
    }
    std::string quoted = "\"";
    for (const char c : value) {
        if (c == '"' || c == '\\') {
            quoted += '\\';
        }
        quoted += c;
    }
    return quoted + "\"";
}

void LanePaApplier::send_script(const std::string& gcode, std::function<void()> done) {
    if (script_sender_) {
        script_sender_(gcode, std::move(done));
        return;
    }
    IMoonrakerAPI* api = get_moonraker_api();
    if (api == nullptr) {
        if (done) {
            done();
        }
        return;
    }
    // The replies arrive off the main thread.
    const LifetimeToken token = lifetime_.token();
    auto finished = std::make_shared<std::function<void()>>(std::move(done));
    const auto finish = [token, finished]() {
        token.defer("lane_pa::script_done", [finished]() {
            if (*finished) {
                (*finished)();
            }
        });
    };
    api->execute_gcode(
        gcode, [finish]() { finish(); },
        [gcode, finish](const MoonrakerError& err) {
            spdlog::warn("[LanePaApplier] {} failed: {}", gcode, err.message);
            finish();
        },
        0, /*silent=*/true, nullptr, /*caller_surfaces_errors=*/false);
}

void LanePaApplier::release_start() {
    if (auto gate = std::move(start_gate_)) {
        start_gate_ = nullptr;
        gate->fire();
    }
}

void LanePaApplier::drop_start() {
    if (auto gate = std::move(start_gate_)) {
        start_gate_ = nullptr;
        gate->drop();
    }
}

void LanePaApplier::on_job_start(IMoonrakerAPI* api, const std::string& filename,
                                 std::function<void()> proceed, std::function<void()> dropped) {
    // A start still held belongs to a job this one replaces.
    drop_start();
    if (proceed) {
        start_gate_ = std::make_shared<StartGate>();
        start_gate_->proceed = std::move(proceed);
        start_gate_->dropped = std::move(dropped);
    }
    if (api == nullptr) {
        release_start();
        return;
    }
    considered_file_ = filename;
    job_.reset();
    reads_out_ = false;
    if (!companion_available_ || !script_param(filename)) {
        // No table to wait for; the analysis is still read for what the file sets.
        spdlog::debug("[LanePaApplier] No lane table for {}: {}", filename,
                      companion_available_ ? "its name cannot travel in a command"
                                           : "the companion is not available");
        release_start();
    }
    // From here every way this ends without a table withdraws any the companion still holds:
    // rows a start that never printed left for this same file would otherwise apply.
    const bool from_plugin =
        file_analysis_source(get_printer_state().plugin_status_state().plugin_feature(
                                 kFileAnalysisFeature, kFileAnalysisMinVersion),
                             filename) == FileAnalysisSource::Plugin;
    // Without the analysis the file's own footer says what it sets, which only a table needs.
    if (!from_plugin && (!companion_available_ || !script_param(filename))) {
        spdlog::debug("[LanePaApplier] No lane table for {}: nothing to say what it sets",
                      filename);
        withdraw_table();
        release_start();
        return;
    }
    const uint64_t generation = ++job_generation_;
    reads_out_ = true;
    const uint32_t asked = lv_tick_get();
    const LifetimeToken token = lifetime_.token();
    if (start_gate_) {
        run_after_ms(kTableWaitMs, [gate = start_gate_]() { gate->fire(); });
    }
    if (!from_plugin) {
        read_footer(api, filename, asked);
        return;
    }
    request_file_analysis(
        api, filename, [this, token, api, filename, generation, asked](FileAnalysisReply reply) {
            token.defer("lane_pa::analysis",
                        [this, api, filename, generation, asked, reply = std::move(reply)]() {
                            if (generation != job_generation_) {
                                return;
                            }
                            if (reply.status != FileAnalysisReply::Status::Ready || !reply.record) {
                                if (companion_available_ && script_param(filename)) {
                                    read_footer(api, filename, asked);
                                } else {
                                    skip_table(filename, "no analysis yet");
                                }
                                return;
                            }
                            on_analysis(api, filename, *reply.record);
                        });
        });
}

void LanePaApplier::skip_table(const std::string& filename, const char* why) {
    spdlog::info("[LanePaApplier] No lane table for {}: {}", filename, why);
    reads_out_ = false;
    withdraw_table();
    release_start();
}

void LanePaApplier::read_footer(IMoonrakerAPI* api, const std::string& filename, uint32_t asked) {
    const uint64_t generation = job_generation_;
    FileStartFactsLoader::ScanRequest req;
    req.file_key = filename;
    // Not the tools question: its answer is cached against a file version unknown here.
    req.need.palette = true;
    req.allow_full_scan = false;
    FileStartFactsLoader::ScanHooks hooks;
    hooks.on_footer = [this, api, filename, generation,
                       asked](const gcode::GcodeFooterSummary& summary, bool) {
        if (generation != job_generation_) {
            return;
        }
        if (summary.sets_pressure_advance != std::optional<bool>(false)) {
            skip_table(filename, summary.sets_pressure_advance
                                     ? "the file sets pressure advance itself"
                                     : "its footer does not say whether it sets pressure advance");
            return;
        }
        FileAnalysisRecord record;
        record.sets_pressure_advance = false;
        for (const int tool : summary.tools_used) {
            record.tools.emplace_back().tool = tool;
        }
        if (lv_tick_elaps(asked) >= kTableWaitMs) {
            skip_table(filename, "its footer came too late");
            return;
        }
        read_start(api, filename, record, asked);
    };
    hooks.on_footer_unanswered = [this, filename, generation](bool) {
        if (generation == job_generation_) {
            skip_table(filename, "its footer cannot be read");
        }
    };
    footer_reader_->set_api(api);
    if (footer_reader_->scan(std::move(req), std::move(hooks)) !=
        FileStartFactsLoader::ScanStart::Started) {
        skip_table(filename, "it has no footer to read");
    }
}

void LanePaApplier::read_start(IMoonrakerAPI* api, const std::string& filename,
                               const FileAnalysisRecord& record, uint32_t asked) {
    constexpr size_t kStartBytes = 64 * 1024;
    const uint64_t generation = job_generation_;
    const LifetimeToken token = lifetime_.token();
    // The replies arrive off the main thread. @p clear: the first commands were read and
    // none of them is known to set pressure advance.
    const auto answer = [this, token, api, filename, generation, record, asked](bool clear) {
        token.defer("lane_pa::start", [this, api, filename, generation, record, asked, clear]() {
            if (generation != job_generation_) {
                return;
            }
            if (!clear || lv_tick_elaps(asked) >= kTableWaitMs) {
                skip_table(
                    filename,
                    "its first commands set pressure advance, could not be read or came too late");
                return;
            }
            on_analysis(api, filename, record);
        });
    };
    const auto failed = [answer](const MoonrakerError&) { answer(false); };
    api->files().get_file_metadata(
        filename,
        [this, token, api, filename, generation, answer, failed](const FileMetadata& metadata) {
            const auto window = metadata.start_window(kStartBytes);
            if (!window || !api->transfers().supports_range_reads()) {
                answer(false);
                return;
            }
            token.defer("lane_pa::start_window", [this, api, filename, generation, window, answer,
                                                  failed]() {
                if (generation != job_generation_) {
                    return;
                }
                api->transfers().download_file_range(
                    "gcodes", filename, window->offset, window->length,
                    [answer](const std::string& head) {
                        answer(!head.empty() &&
                               gcode::parse_gcode_footer_summary(head).sets_pressure_advance !=
                                   true);
                    },
                    failed);
            });
        },
        failed, /*silent=*/true);
}

std::optional<float> LanePaApplier::config_k(const std::string& extruder) const {
    const auto it = config_k_.find(extruder);
    return it == config_k_.end() ? std::nullopt : std::optional<float>(it->second);
}

std::optional<float> LanePaApplier::filament_k(int spool_id) const {
    const auto it = filament_k_.find(spool_id);
    return it == filament_k_.end() ? std::nullopt : std::optional<float>(it->second);
}

void LanePaApplier::on_analysis(IMoonrakerAPI* api, const std::string& filename,
                                const FileAnalysisRecord& record) {
    reads_out_ = false;
    // What the file sets is the Tune source line's, with or without the companion.
    job_sets_pa_ = record.sets_pressure_advance;
    if (!companion_available_) {
        release_start();
        return;
    }
    if (!script_param(filename)) {
        spdlog::info("[LanePaApplier] No lane table for {}: its name cannot travel in a command",
                     filename);
        withdraw_table();
        release_start();
        return;
    }
    if (record.sets_pressure_advance != std::optional<bool>(false)) {
        spdlog::info("[LanePaApplier] No lane table for {}: {}", filename,
                     record.sets_pressure_advance
                         ? "the file sets pressure advance itself"
                         : "the analysis does not say whether it sets pressure advance");
        withdraw_table();
        release_start();
        return;
    }
    std::set<int> tools;
    for (const FileAnalysisTool& tool : record.tools) {
        tools.insert(tool.tool);
    }
    begin_job(api, filename, tools);
}

void LanePaApplier::on_print_state_changed() {
    const PrintState state = get_printer_state().print_state().get_print_lifecycle();
    if (job_) {
        // Preparing is the screen's own claim, not the printer holding the job.
        if (print_job_running(state)) {
            job_->seen_holding = true;
        } else if (job_->seen_holding) {
            // The job is over; the companion drops its own table with it.
            job_.reset();
            ++job_generation_;
        }
    }
    if (!job_holds_machine(state)) {
        // Reads still out belong to a job that is over: their answer must load nothing.
        if (reads_out_) {
            reads_out_ = false;
            ++job_generation_;
            withdraw_table();
            drop_start();
        }
        considered_file_.clear();
        job_sets_pa_.reset();
    }
    if (state != PrintState::Printing) {
        return;
    }
    const std::string& file = get_printer_state().print_state().get_effective_print_filename();
    if (job_ || file.empty() || file == considered_file_) {
        return;
    }
    // A job the screen did not start.
    on_job_start(get_moonraker_api(), file);
}

namespace {

/// A lane the job's table covers: one feeding a tool the file prints with, or any other
/// present lane a runout or endless-spool swap may load mid-print.
struct TableLane {
    int slot = -1;
    std::string key;      ///< the lane as the companion reads its backend's status
    std::string extruder; ///< the extruder it feeds
    SlotInfo info;
};

std::vector<TableLane> table_lanes(const std::set<int>& job_tools) {
    std::vector<TableLane> lanes;
    auto& ams = AmsState::instance();
    const AmsBackend* backend = ams.get_backend();
    if (backend == nullptr) {
        return lanes;
    }
    std::set<int> slots;
    std::set<std::string> keys;
    const auto add = [&](int slot, int tool, const SlotInfo& info) {
        if (!info.is_present() || !slots.insert(slot).second) {
            return;
        }
        const std::optional<std::string> extruder = lane_extruder_now(slot, tool);
        std::string key = lane_key(*backend, slot, tool);
        if (!extruder || !is_extruder_name(*extruder) || key.empty() || !keys.insert(key).second) {
            return;
        }
        lanes.push_back({slot, std::move(key), *extruder, info});
    };
    // The job's own lanes first: their tool decides the extruder and the key.
    for (const int tool : job_tools) {
        if (const auto lane = ams.lane_feeding_gcode_tool(tool)) {
            add(lane->slot, tool, lane->info);
        }
    }
    const AmsSystemInfo system = backend->get_system_info();
    for (int slot = 0; slot < system.total_slots; ++slot) {
        if (const SlotInfo* info = system.get_slot_global(slot)) {
            add(slot, info->mapped_tool, *info);
        }
    }
    return lanes;
}

} // namespace

void LanePaApplier::begin_job(IMoonrakerAPI* api, const std::string& file,
                              const std::set<int>& tools) {
    JobTable job;
    job.file = file;
    job.tools = tools;
    job_ = std::move(job);
    const uint64_t generation = job_generation_;

    std::set<std::string> extruders;
    std::set<int> spools;
    for (const TableLane& lane : table_lanes(tools)) {
        extruders.insert(lane.extruder);
        if (lane.info.spoolman_id > 0 && !lane.info.pressure_advance.has_value()) {
            spools.insert(lane.info.spoolman_id);
        }
    }
    // The table is sent once the lookups are back.
    fetch_lookups(api, extruders, spools, [this, generation]() {
        if (generation == job_generation_ && job_) {
            send_table();
        }
    });
}

void LanePaApplier::refresh_lookups(IMoonrakerAPI* api, std::function<void()> done) {
    if (api == nullptr) {
        if (done) {
            done();
        }
        return;
    }
    auto& ams = AmsState::instance();
    const auto& tool_list = ToolState::instance().tools();
    std::set<std::string> extruders;
    std::set<int> spools;
    if (tool_list.empty()) {
        extruders.insert("extruder");
    }
    for (size_t i = 0; i < tool_list.size(); ++i) {
        extruders.insert(tool_list[i].effective_heater());
        const auto lane = ams.lane_feeding_tool(static_cast<int>(i));
        if (lane && lane->info.spoolman_id > 0 && !lane->info.pressure_advance.has_value()) {
            spools.insert(lane->info.spoolman_id);
        }
    }
    fetch_lookups(api, extruders, spools, std::move(done));
}

void LanePaApplier::fetch_lookups(IMoonrakerAPI* api, const std::set<std::string>& extruders,
                                  const std::set<int>& spools, std::function<void()> done) {
    // What the lanes cannot say alone: each Spoolman filament's K, and each extruder's
    // configured K. @p done runs once all of it is back.
    auto pending = std::make_shared<int>(1);
    const LifetimeToken token = lifetime_.token();
    const auto settled = [token, pending, done = std::move(done)]() {
        if (--*pending > 0) {
            return;
        }
        token.defer("lane_pa::lookups", [done]() {
            if (done) {
                done();
            }
        });
    };
    *pending += static_cast<int>(spools.size()) + 1;
    for (const int spool_id : spools) {
        api->spoolman().get_spoolman_spool(
            spool_id,
            [this, token, spool_id, settled](const std::optional<SpoolInfo>& spool) {
                const std::optional<float> k = spool ? spool->pressure_advance : std::nullopt;
                token.defer("lane_pa::filament_k", [this, spool_id, k, settled]() {
                    if (k) {
                        filament_k_[spool_id] = *k;
                    } else {
                        filament_k_.erase(spool_id);
                    }
                    settled();
                });
            },
            [token, settled](const MoonrakerError&) {
                token.defer("lane_pa::filament_k_failed", [settled]() { settled(); });
            },
            true);
    }
    api->get_client().send_jsonrpc(
        "printer.objects.query",
        {{"objects", {{"configfile", nlohmann::json::array({"settings"})}}}},
        [this, token, extruders, settled](const nlohmann::json& response) {
            std::map<std::string, float> found;
            const nlohmann::json* settings =
                json_util::find_path(response, "result", "status", "configfile", "settings");
            for (const std::string& extruder : extruders) {
                const nlohmann::json* section =
                    settings != nullptr
                        ? json_util::find_member(*settings, text_io::to_lower(extruder))
                        : nullptr;
                const nlohmann::json* k = section != nullptr
                                              ? json_util::find_member(*section, "pressure_advance")
                                              : nullptr;
                if (k != nullptr && k->is_number()) {
                    found[extruder] = k->get<float>();
                }
            }
            token.defer("lane_pa::config_k",
                        [this, extruders, found = std::move(found), settled]() {
                            for (const std::string& extruder : extruders) {
                                const auto it = found.find(extruder);
                                if (it != found.end()) {
                                    config_k_[extruder] = it->second;
                                } else {
                                    config_k_.erase(extruder);
                                }
                            }
                            settled();
                        });
        },
        [token, settled](const MoonrakerError&) {
            token.defer("lane_pa::config_k_failed", [settled]() { settled(); });
        },
        0, /*silent=*/true);
    settled();
}

void LanePaApplier::withdraw_table() {
    if (companion_available_) {
        send_script("HELIX_PA_TABLE CLEAR=1");
    }
}

void LanePaApplier::on_preparing_retired() {
    // A screen start that ended without printing leaves no job for the table: the next
    // job, started here or elsewhere, gets its own. The notice arrives through the update
    // queue, so a newer start can already be preparing: the table is then that start's.
    const auto& print = get_printer_state().print_state();
    if (!job_ || job_->seen_holding || print.has_preparing_job() ||
        print.last_preparing_exit() == PreparingExit::Confirmed) {
        return;
    }
    spdlog::info("[LanePaApplier] {} never printed: its lane table is dropped", job_->file);
    withdraw_table();
    job_.reset();
    ++job_generation_;
    considered_file_.clear();
    job_sets_pa_.reset();
}

void LanePaApplier::send_table() {
    if (!job_ || !companion_available_) {
        release_start();
        return;
    }
    if (AmsState::instance().get_backend() == nullptr) {
        release_start();
        return;
    }
    auto& state = get_printer_state();
    std::vector<TableInput> inputs;
    for (TableLane& lane : table_lanes(job_->tools)) {
        TableInput input;
        input.lane = std::move(lane.key);
        input.extruder = std::move(lane.extruder);
        input.in.nonlinear_model =
            state.temperature_state().extruder_pa_model(input.extruder).nonlinear();
        input.in.owned_elsewhere = helix::spool_tags::controller().owns_pressure_advance();
        if (lane.info.pressure_advance.has_value()) {
            input.in.lane =
                LaneK{*lane.info.pressure_advance, lane.info.pressure_advance_nozzle_mm};
        }
        if (const auto cached = filament_k_.find(lane.info.spoolman_id);
            cached != filament_k_.end()) {
            input.in.filament_k = cached->second;
        }
        input.in.nozzle_mm = helix::nozzle_size::nozzle_on_extruder(state, input.extruder);
        input.material_k =
            material_zoffset::MaterialZOffsetState::instance().pa_k_for(lane.info.material);
        if (const auto config = config_k_.find(input.extruder); config != config_k_.end()) {
            input.config_k = config->second;
        }
        inputs.push_back(std::move(input));
    }
    const std::vector<TableRow> rows = build_table(inputs, JobFacts{false, job_->file});
    if (rows.empty()) {
        spdlog::info("[LanePaApplier] No lane rows for {}", job_->file);
        if (!job_->table_started || !job_->sent.empty()) {
            withdraw_table();
        }
        job_->table_started = true;
        job_->sent.clear();
        release_start();
        return;
    }
    // A lane that had a row and has none now cannot be withdrawn on its own: the table
    // starts over, every row sent again.
    for (const auto& [lane, sent] : job_->sent) {
        const bool kept = std::any_of(rows.begin(), rows.end(),
                                      [&lane = lane](const TableRow& r) { return r.lane == lane; });
        if (!kept) {
            spdlog::info("[LanePaApplier] Lane {} has no row now: resending the table", lane);
            job_->table_started = false;
            job_->sent.clear();
            break;
        }
    }
    const std::optional<std::string> file = script_param(job_->file);
    if (!file) {
        release_start();
        return;
    }
    // One script: Klipper runs it whole under its G-code mutex, so no lane change lands
    // between the CLEAR and the rows that refill the table.
    std::vector<std::string> lines;
    if (!job_->table_started) {
        lines.emplace_back("HELIX_PA_TABLE CLEAR=1");
        job_->table_started = true;
    }
    for (const TableRow& row : rows) {
        const auto sent = job_->sent.find(row.lane);
        if (sent != job_->sent.end() && sent->second.first == row.extruder &&
            std::fabs(sent->second.second - row.k) < kSameKTolerance) {
            continue;
        }
        job_->sent[row.lane] = {row.extruder, row.k};
        spdlog::info("[LanePaApplier] Lane {} -> K={:.4f} on {} ({})", row.lane, row.k,
                     row.extruder, row.source);
        const std::optional<std::string> lane = script_param(row.lane);
        if (!lane) {
            continue;
        }
        lines.push_back(fmt::format("HELIX_PA_TABLE FILE={} LANE={} EXTRUDER={} PA={:.5f}", *file,
                                    *lane, row.extruder, row.k));
    }
    if (lines.empty()) {
        release_start();
        return;
    }
    // The held print start goes once the script is acknowledged.
    const uint64_t generation = job_generation_;
    std::string script;
    for (const std::string& line : lines) {
        script += script.empty() ? line : "\n" + line;
    }
    send_script(script, [this, generation]() {
        if (generation == job_generation_) {
            release_start();
        }
    });
}

void LanePaApplier::fetch_filament_k_then_apply(const std::string& extruder, int slot,
                                                int spoolman_id, const std::string& why) {
    IMoonrakerAPI* api = get_moonraker_api();
    if (api == nullptr) {
        return;
    }
    const LifetimeToken token = lifetime_.token();
    api->spoolman().get_spoolman_spool(
        spoolman_id,
        [this, token, extruder, slot, spoolman_id, why](const std::optional<SpoolInfo>& spool) {
            if (!spool || !spool->pressure_advance) {
                return;
            }
            const float k = *spool->pressure_advance;
            token.defer("lane_pa::filament_k", [this, extruder, slot, spoolman_id, why, k]() {
                filament_k_[spoolman_id] = k;
                // The lane may have been reloaded while the fetch was out.
                const AmsBackend* backend = AmsState::instance().get_backend();
                if (backend == nullptr) {
                    return;
                }
                const SlotInfo lane = backend->get_slot_info(slot);
                if (lane.spoolman_id != spoolman_id) {
                    return;
                }
                apply(extruder, &lane, slot, k, false, why);
            });
        },
        [](const MoonrakerError& err) {
            spdlog::debug("[LanePaApplier] filament K unavailable: {}", err.message);
        },
        true);
}

void LanePaApplier::send(const std::string& extruder, float k) {
    // The new filament's K is what a Reset goes back to, not the old one's.
    helix::tune::ChangeTracker::instance().edit(
        [&](helix::tune::ChangeLog& log) { log.pressure_advance.erase(extruder); });
    if (sender_) {
        sender_(extruder, k);
        return;
    }
    helix::tune::set_pressure_advance(get_moonraker_api(), extruder, k);
}

} // namespace helix::lane_pa
