// SPDX-License-Identifier: GPL-3.0-or-later

#include "print_start_inputs.h"

#include "ams_state.h"
#include "app_constants.h"
#include "app_globals.h"
#include "core/gcode_filename.h"
#include "core/http_executor.h"
#include "filament_chip_model.h"
#include "filament_mapping_plan.h"
#include "file_analysis.h"
#include "gcode_parser.h"
#include "gcode_preview_cache.h"
#include "i_moonraker_api.h"
#include "json_utils.h"
#include "klipper_extruder_naming.h"
#include "macro_param_cache.h"
#include "motor_ripple_store.h"
#include "nozzle_size.h"
#include "printer_detector.h"
#include "printer_discovery.h"
#include "printer_plugin_status_state.h"
#include "printer_profile_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "settings_manager.h"
#include "tool_state.h"
#include "tools_used_cache.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string_view>
#include <utility>

namespace helix {

FileVersion file_version_of(const std::optional<FileMetadata>& metadata) {
    if (!metadata) {
        return {};
    }
    return {metadata->size, static_cast<time_t>(metadata->modified)};
}

FilePalette file_palette_from_metadata(const FileMetadata& metadata) {
    FilePalette palette;
    palette.materials = split_filament_types(metadata.filament_type);
    // Per-tool hex colors, parsed by Moonraker
    palette.colors = metadata.filament_colors;
    return palette;
}

std::vector<ToolMapping> effective_file_mappings(std::vector<ToolMapping> card_mappings,
                                                 const std::vector<GcodeToolInfo>& used_tool_info) {
    // Whenever the card is showing it has seeded its mappings, and any edit the
    // user made through the remap picker landed there, so that copy wins.
    if (!card_mappings.empty()) {
        return card_mappings;
    }
    // Card not showing (no AMS, bypassed single-lane, nothing the file uses):
    // resolve the effective (toggle-aware) mapping the same way the live render
    // does, keeping the chips, preflight and the 3D preview on one answer.
    auto& ams = AmsState::instance();
    return ams.seed_tool_mappings(used_tool_info, ams.collect_available_slots());
}

std::vector<ToolMapping> remap_modal_mappings(const std::vector<ToolMapping>& card_mappings,
                                              const std::vector<GcodeToolInfo>& used_tool_info) {
    auto& ams = AmsState::instance();
    auto mappings = ams.seed_tool_mappings(used_tool_info, ams.collect_available_slots(),
                                           ams.effective_auto_match());
    FilamentMapper::apply_picks(mappings, card_mappings);
    return mappings;
}

std::map<int, int> effective_file_remap(const std::vector<ToolMapping>& mappings) {
    // Only genuine remaps survive the identity filter: a real slot assignment
    // that differs from the firmware-default head for that tool. Judged against
    // the SAME routing the seed used, so a lane-per-tool identity never reads
    // as a remap.
    return FilamentMapper::identity_filtered_remap(mappings,
                                                   AmsState::instance().collect_firmware_routing());
}

PreflightResult file_preflight(const std::vector<GcodeToolInfo>& used_tool_info,
                               const std::vector<ToolMapping>& mappings, bool material_needed) {
    // Bypass short-circuits the slot checks: the filament comes from the
    // external spool, so no mapping can satisfy a tool and every check would
    // report EmptySlot.
    auto& ams = AmsState::instance();
    return PreflightValidator::validate(used_tool_info, ams.collect_available_slots(), mappings,
                                        ams.collect_firmware_routing(), ams.any_bypass_active(),
                                        material_needed);
}

namespace {

/// What the file view's mapping card holds for @p facts when the user has not
/// edited it.
helix::filament_mapping::Mapping card_mapping_for(const FileStartFacts& facts) {
    return helix::filament_mapping::compute_mapping(facts.palette.colors, facts.palette.materials,
                                                    facts.tools_used);
}

std::vector<GcodeToolInfo> used_tool_info_for(const FileStartFacts& facts) {
    return helix::filament_mapping::build_used_tool_info(facts.palette.colors,
                                                         facts.palette.materials, facts.tools_used);
}

} // namespace

std::set<int> file_tools_used(const FileStartFacts& facts) {
    if (!facts.tools_used.empty() || !facts.metadata) {
        return facts.tools_used;
    }
    std::set<int> tools;
    const auto& weights = facts.metadata->filament_weights;
    for (size_t i = 0; i < weights.size(); ++i) {
        if (weights[i] > 0.0) {
            tools.insert(static_cast<int>(i));
        }
    }
    return tools;
}

void fill_file_context(PrintStartContext& ctx, const FileStartFacts& facts) {
    auto card = card_mapping_for(facts);
    ctx.has_file_facts = true;
    ctx.metadata = facts.metadata;
    ctx.effective_remap =
        effective_file_remap(effective_file_mappings(card.mappings, used_tool_info_for(facts)));
    ctx.mappings = std::move(card.mappings);
    ctx.tool_info = std::move(card.tool_info);
    ctx.available_slots = std::move(card.slots);
    ctx.filament_materials = facts.palette.materials;
    ctx.tools_used = file_tools_used(facts);
    // These facts take their palette from the printer's metadata.
    ctx.palette_numbers_tools = print_start::palette_numbers_tools(facts.filename, false);
    ctx.tool_grams = facts.tool_grams;
    ctx.outer_wall_speed_mm_s = facts.outer_wall_speed_mm_s;
    ctx.ripple_bands = calibration::ripple::RippleResultCache::instance().bands();
    ctx.fit_file = fit_file_from_sources(facts.fit_record, nullptr, facts.metadata, std::nullopt,
                                         ctx.tools_used, facts.tools_sent);
    ctx.fit_file.sent_unreadable = gcode::is_3mf(facts.filename);
    ctx.plate = current_plate_check(facts.plate, ctx.tools_used, std::nullopt,
                                    build_plate::EditRoute::None, {});
}

namespace {

/// @p name when the printer database knows it as a real machine; the
/// pseudo-entries (Custom/Other, Unknown) and an empty name say nothing about
/// which printer this is.
std::string known_printer_model(const std::string& name) {
    if (name.empty()) {
        return {};
    }
    for (const PrinterListEntry& entry : PrinterDetector::get_list_entries("")) {
        if (entry.name == name && !entry.manufacturer.empty()) {
            return name;
        }
    }
    return {};
}

/// What each extruder reports about its fitted nozzle, indexed by extruder
/// number, with each head's flow type by the one live-over-stored rule so a
/// printer that reports none still has the type the user gave its head.
std::vector<FitLiveNozzle> live_nozzles(const nozzle_size::PrinterInputs& inputs) {
    const size_t heads = nozzle_size::nozzle_capability(inputs).heads.size();
    std::vector<FitLiveNozzle> live(std::max(heads, inputs.live_diameters.size()));
    for (size_t i = 0; i < live.size(); ++i) {
        if (i < inputs.live_diameters.size()) {
            live[i].diameter = inputs.live_diameters[i];
        }
        live[i].volume_type = nozzle_size::head_volume_type(inputs, static_cast<int>(i));
    }
    return live;
}

/// Logs, once per change, that a reported nozzle replaced the config's.
void log_live_nozzle_change(const FitMachine& config, const FitMachine& live) {
    static std::string last;
    std::string now;
    for (size_t i = 0; i < live.nozzle_diameters.size(); ++i) {
        if (std::fabs(live.nozzle_diameters[i] - config.nozzle_diameters[i]) > 1e-9) {
            now += fmt::format("extruder {}: {:g} mm (config {:g} mm); ", i,
                               live.nozzle_diameters[i], config.nozzle_diameters[i]);
        }
    }
    if (now != last) {
        last = now;
        if (!now.empty()) {
            spdlog::debug("[PrintStart] fit check uses the nozzles the printer reports: {}", now);
        }
    }
}

} // namespace

bool file_wants_tools_sent(const FileStartFacts& facts) {
    const auto machine = current_fit_machine();
    return machine && fit_wants_tools_sent(
                          *machine, fit_file_from_sources(facts.fit_record, nullptr, facts.metadata,
                                                          std::nullopt, file_tools_used(facts),
                                                          facts.tools_sent));
}

std::optional<FitMachine> current_fit_machine() {
    PrinterState& state = get_printer_state();
    const std::optional<FitMachine>& base = state.get_discovery().fit_machine();
    if (!base) {
        return std::nullopt;
    }
    AmsState& ams = AmsState::instance();
    // With the note switched off the model is left unknown, which checks nothing.
    const std::string model = SettingsManager::instance().get_warn_other_printer_files()
                                  ? known_printer_model(state.profile_state().printer_type())
                                  : std::string();
    const FitMachine config_machine =
        fit_machine_for_screen(*base, model, ams.is_available(), ams.printable_y_shrink_mm());
    FitMachine machine = fit_machine_with_live_nozzles(
        config_machine, live_nozzles(nozzle_size::inputs_from_state(state)));
    log_live_nozzle_change(config_machine, machine);
    // Where tool numbers name lanes, a file's T<n> prints on the head its lane feeds.
    const ToolState& tools = ToolState::instance();
    if (tools.tools_are_lanes()) {
        for (int i = 0; i < tools.tool_count(); ++i) {
            machine.tool_extruder.push_back(
                tool_number_for_extruder(tools.extruder_name_for_tool(i)).value_or(-1));
        }
    }
    return machine;
}

bool build_plate_is_set() {
    return SettingsManager::instance().get_build_plate() != build_plate::Plate::NotSet;
}

build_plate::Check current_plate_check(const build_plate::FilePlate& file,
                                       const std::set<int>& tools_used,
                                       const std::optional<build_plate::BedScan>& scan,
                                       build_plate::EditRoute edit_route,
                                       const std::map<int, int>& remap) {
    build_plate::Inputs in;
    in.on_printer = SettingsManager::instance().get_build_plate();
    if (in.on_printer == build_plate::Plate::NotSet || !file.known()) {
        return {};
    }
    in.file = file;
    in.tools_used = tools_used;
    in.scan = scan;
    in.edit_route = edit_route;
    const AmsBackend* backend = AmsState::instance().get_backend();
    in.remap_rewrites_file =
        !remap.empty() && backend != nullptr &&
        backend->get_remap_strategy() == AmsBackend::RemapStrategy::GcodeRewrite;
    if (const auto machine = current_fit_machine()) {
        in.max_bed_temp = machine->max_bed_temp;
    }
    in.macro_use = [](const std::string& command) {
        return MacroParamCache::instance().bed_use(command);
    };
    build_plate::Check result = build_plate::check(in);
    if (result.temps_differ && !result.change) {
        spdlog::debug("[PrintStart] No bed change offered for the plate: {}",
                      result.no_change_reason);
    }
    return result;
}

uint32_t file_facts_stall_ms(const FileMetadata& metadata) {
    constexpr uint64_t kSlowestReadBytesPerMs = 100; // 100 kB/s
    return app_constants::transfer::STALL_MS +
           static_cast<uint32_t>(metadata.size / kSlowestReadBytesPerMs);
}

PreflightResult preflight_for(const FileStartFacts& facts, bool material_needed) {
    const auto tools = used_tool_info_for(facts);
    return file_preflight(tools, effective_file_mappings(card_mapping_for(facts).mappings, tools),
                          material_needed);
}

// FileStartFactsLoader

FileStartFactsLoader::FileStartFactsLoader(IMoonrakerAPI* api) : api_(api) {}

FileStartFactsLoader::~FileStartFactsLoader() = default;

void FileStartFactsLoader::set_api(IMoonrakerAPI* api) {
    api_ = api;
}

void FileStartFactsLoader::cancel() {
    ++generation_;
}

void FileStartFactsLoader::load(const std::string& filename, ReadyFn on_ready, DownloadFn download,
                                MetadataFn on_metadata, FileRead read) {
    const uint32_t generation = ++generation_;
    if (!api_) {
        FileStartFacts facts;
        facts.filename = filename;
        on_ready(std::move(facts));
        return;
    }

    const FileAnalysisSource analysis_source =
        file_analysis_source(get_printer_state().plugin_status_state().plugin_feature(
                                 kFileAnalysisFeature, kFileAnalysisMinVersion),
                             filename);

    auto after_metadata = [this, generation, filename, on_ready = std::move(on_ready),
                           download = std::move(download), on_metadata = std::move(on_metadata),
                           read, analysis_source](std::optional<FileMetadata> metadata) {
        if (generation != generation_) {
            return;
        }
        if (on_metadata) {
            on_metadata(metadata);
        }
        auto facts = std::make_shared<FileStartFacts>();
        facts->filename = filename;
        facts->metadata = metadata;
        if (metadata) {
            facts->palette = file_palette_from_metadata(*metadata);
        }
        const FileVersion version = file_version_of(metadata);

        auto cached = tools_used_cache().lookup(filename, version);
        if (cached) {
            facts->tools_used = *cached;
            facts->tools_sent = tools_used_cache().lookup_sent(filename, version);
        }
        if (read == FileRead::MetadataOnly) {
            on_ready(std::move(*facts));
            return;
        }

        // What the plugin's record left unanswered, read from the file itself.
        auto read_file = [this, facts, filename, version, metadata, download, read,
                          on_ready](bool tools_known) {
            ScanRequest req;
            req.file_key = filename;
            req.version = version;
            req.gcode_end_byte = metadata ? metadata->gcode_end_byte : 0;
            req.need = gcode::footer_read_need(
                tools_known, !facts->palette.colors.empty(), !facts->tool_grams.empty(),
                !calibration::ripple::RippleResultCache::instance().bands().empty(),
                build_plate_is_set() && !facts->plate.known());
            req.palette_size = facts->palette.colors.size();
            req.download = download;
            req.allow_full_scan = read == FileRead::Whole;

            // Last, what the file sends, when the fit verdict waits on it: the
            // footer and the record name only the filaments used.
            auto answer = [this, facts, on_ready, req, read]() {
                if (read != FileRead::Whole || !file_wants_tools_sent(*facts)) {
                    on_ready(std::move(*facts));
                    return;
                }
                ScanRequest sent_req = req;
                sent_req.tools_sent_only = true;
                ScanHooks hooks;
                hooks.on_tools_sent = [facts, on_ready](std::optional<gcode::ToolsSent> sent) {
                    facts->tools_sent = std::move(sent);
                    on_ready(std::move(*facts));
                };
                // Runs from the hook of the read scan() started, which is
                // current, or answers nothing.
                start_full_scan(generation_, std::move(sent_req), std::move(hooks));
            };

            ScanHooks hooks;
            hooks.on_footer = [facts, answer](const gcode::GcodeFooterSummary& s,
                                              bool tools_answered) {
                gcode::backfill_from_footer(s, facts->palette.colors, facts->tool_grams);
                facts->outer_wall_speed_mm_s = s.outer_wall_speed_mm_s;
                if (s.plate.known()) {
                    facts->plate = s.plate;
                }
                if (tools_answered) {
                    facts->tools_used = s.tools_used;
                }
                answer();
            };
            hooks.on_footer_unanswered = [answer](bool full_scan_follows) {
                if (!full_scan_follows) {
                    answer();
                }
            };
            hooks.on_tools_scanned = [facts, answer](std::set<int> tools, bool /*read_file*/) {
                facts->tools_used = std::move(tools);
                answer();
            };
            if (scan(std::move(req), std::move(hooks)) != ScanStart::Started) {
                answer();
            }
        };

        if (analysis_source == FileAnalysisSource::Fallback) {
            read_file(cached.has_value());
            return;
        }
        // The plugin's record is the first source; each field it leaves
        // unanswered falls back to the file read.
        const bool cache_known = cached.has_value();
        auto on_reply = [this, generation, facts, filename, version, read_file,
                         cache_known](FileAnalysisReply reply) {
            if (generation != generation_) {
                return;
            }
            bool tools_known = cache_known;
            if (reply.status == FileAnalysisReply::Status::Ready && reply.record) {
                apply_file_analysis(*facts, *reply.record);
                if (!reply.record->tools.empty()) {
                    tools_used_cache().store(filename, version, facts->tools_used);
                    tools_known = true;
                }
                spdlog::debug("[FileStartFacts] Analysis record for {}: {} tool(s)", filename,
                              reply.record->tools.size());
            }
            read_file(tools_known);
        };
        api_->get_client().send_jsonrpc(
            kFileAnalysisRpc, nlohmann::json{{"filename", filename}},
            lifetime_.bg_cb("FileStartFactsLoader::analysis",
                            [on_reply](const nlohmann::json& response) {
                                const nlohmann::json* result =
                                    json_util::find_member(response, "result");
                                on_reply(parse_file_analysis_reply(
                                    result != nullptr ? *result : nlohmann::json::object()));
                            }),
            lifetime_.bg_cb("FileStartFactsLoader::analysis_failed",
                            [on_reply, filename](const MoonrakerError& error) {
                                spdlog::debug("[FileStartFacts] No analysis for {}: {}", filename,
                                              error.message);
                                on_reply(FileAnalysisReply{});
                            }),
            0, /*silent=*/true);
    };

    api_->files().get_file_metadata(
        filename,
        lifetime_.bg_cb(
            "FileStartFactsLoader::metadata",
            [after_metadata](const FileMetadata& metadata) mutable { after_metadata(metadata); }),
        lifetime_.bg_cb("FileStartFactsLoader::metadata_failed",
                        [after_metadata, filename](const MoonrakerError& error) mutable {
                            spdlog::debug("[FileStartFacts] No metadata for {}: {}", filename,
                                          error.message);
                            after_metadata(std::nullopt);
                        }),
        /*silent=*/true);
}

FileStartFactsLoader::ScanStart FileStartFactsLoader::scan(ScanRequest req, ScanHooks hooks) {
    const uint32_t generation = ++generation_;
    // The footer answers THREE questions — which tools, what colors, how many
    // grams — and ToolsUsedCache persists only the first. Gating the whole read
    // on that one cached answer would leave a file whose Moonraker metadata
    // carries no filament_colors with no palette at all.
    if (!req.need.any()) {
        spdlog::debug("[FileStartFacts] Tools, palette and grams all known — no footer read");
        return ScanStart::NothingToRead;
    }
    // A .3mf is a zip with no G-code lines to read.
    if (!api_ || req.file_key.empty() || gcode::is_3mf(req.file_key)) {
        return ScanStart::Unreadable;
    }
    // The file's own footer already states which tools it uses and in what
    // colors, so ask for that first — a single small range request instead of
    // the whole file. Whether it may fall through to the whole-file scan is
    // `need`'s call: recovering a tool set earns that cost, recovering a
    // palette does not.
    start_tail_read(generation, std::move(req), std::move(hooks));
    return ScanStart::Started;
}

FileStartFactsLoader::ScanStart FileStartFactsLoader::scan_tools_sent(ScanRequest req,
                                                                      ScanHooks hooks) {
    const uint32_t generation = ++generation_;
    if (!api_ || req.file_key.empty() || gcode::is_3mf(req.file_key)) {
        return ScanStart::Unreadable;
    }
    req.tools_sent_only = true;
    start_full_scan(generation, std::move(req), std::move(hooks));
    return ScanStart::Started;
}

void FileStartFactsLoader::start_tail_read(uint32_t generation, ScanRequest req, ScanHooks hooks) {
    // Sized from Moonraker's gcode_end_byte when it reported one (the footer
    // starts exactly there), otherwise a fixed window. Everything after that
    // offset is the slicer's settings block.
    const size_t window =
        gcode::gcode_tail_window_bytes(req.version.size_bytes, req.gcode_end_byte);
    const std::string file_path = req.file_key;
    const auto need = req.need;

    spdlog::debug("[FileStartFacts] Footer read: last {} bytes of {} (size={}, gcode_end_byte={}, "
                  "need tools={} palette={} grams={})",
                  window, file_path, req.version.size_bytes, req.gcode_end_byte, need.tools,
                  need.palette, need.grams);

    auto tok = lifetime_.token();
    auto shared_req = std::make_shared<const ScanRequest>(std::move(req));
    auto shared_hooks = std::make_shared<const ScanHooks>(std::move(hooks));

    // Callable from any thread: `this` is only dereferenced inside the defer.
    auto fall_back = [this, tok, generation, shared_req, shared_hooks](const char* why) {
        const bool full_scan =
            shared_req->allow_full_scan && shared_req->need.full_scan_justified();
        if (full_scan) {
            spdlog::debug("[FileStartFacts] Footer read did not answer ({}) — full scan", why);
        } else {
            // This read was only ever after the palette and the grams. Reading
            // a hundred-plus megabytes to recover them is precisely the cost
            // the streaming path exists to avoid.
            spdlog::debug("[FileStartFacts] Footer read did not answer ({}) — no palette/grams "
                          "for this file",
                          why);
        }
        tok.defer("FileStartFacts::footer_unanswered",
                  [this, generation, shared_req, shared_hooks, full_scan]() {
                      if (generation != generation_) {
                          return;
                      }
                      if (shared_hooks->on_footer_unanswered) {
                          shared_hooks->on_footer_unanswered(full_scan);
                      }
                      if (full_scan && generation == generation_) {
                          start_full_scan(generation, *shared_req, *shared_hooks);
                      }
                  });
    };

    // Runs on a background thread: pure parse over a local
    auto on_tail = [this, tok, generation, shared_req, shared_hooks, fall_back,
                    need](const std::string& tail) mutable {
        const gcode::GcodeFooterSummary summary = gcode::parse_gcode_footer_summary(tail);

        // usable() gates the TOOLS answer specifically (a usage line naming at
        // least one nonzero tool). A read issued only for the palette must not
        // be judged by it: a footer with a colour line and no usage line
        // answers this read completely, and one issued for the wall speed or the
        // plate is answered by that alone.
        const bool answered =
            need.tools ? summary.usable()
                       : (!summary.colours.empty() || !summary.grams_per_tool.empty() ||
                          (need.wall_speed && summary.outer_wall_speed_mm_s.has_value()) ||
                          (need.plate && summary.plate.known()));
        if (!answered) {
            fall_back(summary.has_usage_line ? "usage vector is all zero"
                                             : "no per-tool usage line");
            return;
        }
        const bool tools_answered = need.tools && summary.usable();
        tok.defer("FileStartFacts::footer_answered",
                  [this, generation, shared_req, shared_hooks, summary, tools_answered]() {
                      if (generation != generation_) {
                          return;
                      }
                      // The slicer's own accounting of what it emitted is the
                      // file's answer, cached like a completed scan.
                      if (tools_answered) {
                          tools_used_cache().store(shared_req->file_key, shared_req->version,
                                                   summary.tools_used);
                      }
                      if (shared_hooks->on_footer) {
                          shared_hooks->on_footer(summary, tools_answered);
                      }
                  });
    };

    // The file is on this machine (a USB stick, or Moonraker's own copy): read
    // the tail straight off disk instead of asking Moonraker for those bytes.
    const std::string local = shared_req->local_source ? shared_req->local_source() : "";
    if (!local.empty()) {
        spdlog::debug("[FileStartFacts] Footer read from the local copy: {}", local);
        helix::http::HttpExecutor::slow().submit([local, window, on_tail, fall_back]() mutable {
            std::string tail = gcode::read_file_tail(local, window);
            if (tail.empty()) {
                fall_back("local tail read failed");
                return;
            }
            on_tail(tail);
        });
        return;
    }
    if (!shared_req->on_moonraker) {
        fall_back("USB file unreadable");
        return;
    }
    if (!api_->transfers().supports_tail_reads()) {
        fall_back("the transport reads no file tails");
        return;
    }
    api_->transfers().download_file_tail(
        "gcodes", file_path, window, [on_tail](const std::string& tail) mutable { on_tail(tail); },
        [fall_back](const MoonrakerError& error) mutable {
            // BG THREAD: fall_back marshals before touching `this`
            spdlog::debug("[FileStartFacts] Footer read failed: {}", error.message);
            fall_back("transport error");
        });
}

void FileStartFactsLoader::start_full_scan(uint32_t generation, ScanRequest req, ScanHooks hooks) {
    // Early-exit stop set (full slicer palette): once every palette tool has
    // been seen the result can't grow — stop reading. Tools beyond the
    // palette are dropped by every downstream consumer anyway. A tools-sent
    // read counts swaps and macros too, so it reads to the end.
    std::set<int> stop_set;
    for (size_t i = 0; i < req.palette_size; ++i) {
        stop_set.insert(static_cast<int>(i));
    }

    auto tok = lifetime_.token();
    auto shared_hooks = std::make_shared<const ScanHooks>(std::move(hooks));
    const std::string file_key = req.file_key;
    const FileVersion version = req.version;
    const bool sent_only = req.tools_sent_only;

    // Callable from any thread: `this` is only dereferenced inside the defer.
    auto finish = [this, tok, generation, shared_hooks, file_key, version](std::set<int> tools,
                                                                           bool read_file) {
        tok.defer("FileStartFacts::tools_scanned",
                  [this, generation, shared_hooks, file_key, version, tools = std::move(tools),
                   read_file]() mutable {
                      if (generation != generation_) {
                          return;
                      }
                      // Even an empty set read from the file is its answer (a
                      // single-extruder file); a file that could not be had
                      // answered nothing.
                      if (read_file) {
                          tools_used_cache().store(file_key, version, tools);
                      }
                      if (shared_hooks->on_tools_scanned) {
                          shared_hooks->on_tools_scanned(std::move(tools), read_file);
                      }
                  });
    };
    auto finish_sent = [this, tok, generation, shared_hooks, file_key,
                        version](std::optional<gcode::ToolsSent> sent) {
        tok.defer("FileStartFacts::tools_sent", [this, generation, shared_hooks, file_key, version,
                                                 sent = std::move(sent)]() mutable {
            if (generation != generation_) {
                return;
            }
            if (sent) {
                tools_used_cache().store_sent(file_key, version, *sent);
            }
            if (shared_hooks->on_tools_sent) {
                shared_hooks->on_tools_sent(std::move(sent));
            }
        });
    };

    // own_copy: this read's temp copy, deleted once read; a caller's download
    // or a local file is not ours to delete.
    auto on_file = [finish, finish_sent, stop_set, sent_only](bool ok, const std::string& path,
                                                              bool own_copy) {
        if (!ok) {
            // No file to read: an empty set that says nothing about the file,
            // so it must never be cached as its answer.
            spdlog::debug("[FileStartFacts] Tools scan: no G-code file - degrading");
            if (sent_only) {
                finish_sent(std::nullopt);
            } else {
                finish({}, false);
            }
            return;
        }
        // Line by line on the slow HTTP lane: off the main thread, and the
        // scanner never holds the whole file.
        helix::http::HttpExecutor::slow().submit(
            [finish, finish_sent, stop_set, sent_only, own_copy, path]() {
                bool opened = false;
                std::set<int> tools;
                std::optional<gcode::ToolsSent> sent;
                if (sent_only) {
                    sent = gcode::scan_tools_sent_from_file(path, &opened);
                } else {
                    tools = gcode::scan_tools_used_from_file(path, stop_set, &opened);
                }
                if (own_copy) {
                    std::remove(path.c_str());
                }
                if (!opened) {
                    // A copy gone before the scan read it is no file at all, not
                    // an empty one.
                    spdlog::debug("[FileStartFacts] Tools scan: {} is gone - degrading", path);
                    sent.reset();
                }
                if (sent_only) {
                    finish_sent(std::move(sent));
                } else {
                    // The scan read the real file, so even an empty set is an
                    // answer: a single-extruder file.
                    finish(std::move(tools), opened);
                }
            });
    };

    if (sent_only && req.local_source) {
        if (const std::string local = req.local_source(); !local.empty()) {
            on_file(true, local, false);
            return;
        }
    }
    if (req.download) {
        req.download([on_file](bool ok, const std::string& path) { on_file(ok, path, false); });
    } else {
        download_to_temp(req.file_key, generation,
                         [on_file](bool ok, const std::string& path) { on_file(ok, path, true); });
    }
}

void FileStartFactsLoader::download_to_temp(
    const std::string& file_key, uint32_t generation,
    helix::SharedCallback<void(bool ok, const std::string& local_path)> done) {
    const std::string dir = get_helix_cache_dir("gcode_temp");
    if (!api_ || dir.empty() || !api_->transfers().supports_local_copies()) {
        done(false, {});
        return;
    }
    const std::string path = dir + "/" +
                             helix::gcode::preview_cache_file_name(
                                 "start_", file_key + "#" + std::to_string(generation));
    api_->transfers().download_file_to_path(
        "gcodes", file_key, path, [done, path](const std::string&) { done(true, path); },
        [done, path](const MoonrakerError& error) {
            spdlog::warn("[FileStartFacts] Download for the tools scan failed: {}", error.message);
            std::remove(path.c_str());
            done(false, {});
        });
}

} // namespace helix
