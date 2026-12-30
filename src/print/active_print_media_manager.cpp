// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "active_print_media_manager.h"

#include "app_globals.h"
#include "core/gcode_filename.h"
#include "core/observer_factory.h"
#include "core/update_queue.h"
#include "exception_policy.h"
#include "gcode_ops_detector.h"
#include "gcode_parser.h"
#include "json_utils.h"
#include "material_z_offset_state.h"
#include "memory_monitor.h"
#include "print_3mf.h"
#include "print_cost_service.h"
#include "print_start_checks.h"
#include "print_start_inputs.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "three_mf_reader.h"
#include "thumbnail_cache.h"
#include "thumbnail_load_context.h"
#include "thumbnail_processor.h"

#if defined(HELIX_PLATFORM_ESP32)
#include "esp_psram_thumbnail.h"
#include "memory_utils.h"
#endif

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <memory>
#include <stdexcept>

using helix::gcode::get_job_display_name;
using helix::gcode::resolve_gcode_filename;

namespace helix {

// Singleton storage
static std::unique_ptr<ActivePrintMediaManager> g_instance;

/// The materials a file's metadata says it extrudes, by the same rule the
/// print-start checks use: tools with slicer weight, each tool's palette entry.
static std::vector<std::string> materials_in_metadata(const FileMetadata& metadata) {
    PrintStartContext ctx;
    ctx.has_file_facts = true;
    ctx.metadata = metadata;
    ctx.filament_materials = file_palette_from_metadata(metadata).materials;
    return materials_in_print(ctx);
}

void init_active_print_media_manager() {
    if (g_instance) {
        spdlog::warn("[ActivePrintMediaManager] Already initialized");
        return;
    }
    g_instance = std::make_unique<ActivePrintMediaManager>(::get_printer_state());
    spdlog::debug("[ActivePrintMediaManager] Initialized");
}

void deinit_active_print_media_manager() {
    g_instance.reset();
    spdlog::debug("[ActivePrintMediaManager] Deinitialized");
}

ActivePrintMediaManager& get_active_print_media_manager() {
    if (!g_instance) {
        helix::throw_or_abort(std::runtime_error("ActivePrintMediaManager not initialized"));
    }
    return *g_instance;
}

ActivePrintMediaManager::ActivePrintMediaManager(PrinterState& printer_state)
    : printer_state_(printer_state) {
    // Observe print_filename_ subject to react to filename changes.
    // Use Dispatch::Immediate so process_filename runs SYNCHRONOUSLY
    // when the subject changes. This is critical: process_filename clears
    // the stale print_thumbnail_path_ from the previous print BEFORE any
    // deferred observers fire (e.g., print_start_navigation's push_overlay
    // → on_activate, which reads print_thumbnail_path_ to populate the UI).
    // Without this, the race window allows stale thumbnails to be cached
    // and displayed for the wrong print.
    // Safety: process_filename only clears subjects, queues updates, and
    // starts async operations — no observer lifecycle changes or widget
    // destruction, so immediate dispatch is safe.
    print_filename_observer_ = helix::ui::observe<const char*>(
        printer_state_.print_state().get_print_filename_subject(), this,
        [](ActivePrintMediaManager* self, const char* filename) {
            self->process_filename(filename);
        },
        printer_state_.get_subjects_lifetime(), helix::ui::Dispatch::Immediate);

    // Adopt the preparing job's identity the moment a job starts preparing,
    // and release it when that claim did not become the running print. Doing
    // this here rather than at each start path is the point: the previous
    // arrangement required every caller to remember a second call, and one of
    // them (the reprint path) never did.
    // Dispatch::Immediate, not the deferred default: deferral routes through
    // queue_update, so the identity change would land AFTER a synchronously-dispatched filename
    // update had already early-returned on the stale override. Safe to dispatch
    // immediately by the same reasoning as the filename observer above - this
    // handler only mutates identity fields and queues updates; it touches no
    // observer lifecycle and destroys no widgets.
    preparing_epoch_observer_ = helix::ui::observe<int>(
        printer_state_.print_state().get_preparing_epoch_subject(), this,
        [](ActivePrintMediaManager* self, int epoch) {
            if (epoch > 0) {
                // PrinterPrintState adopted this job's identity in
                // begin_preparing(); all that is left is to act on it. At commit
                // Moonraker may not have reported a filename yet, which is the
                // whole reason the identity is recorded there.
                self->process_filename(
                    self->printer_state_.print_state().get_effective_print_filename().c_str());
                return;
            }
            // Confirmed means the printer took OUR job, so the override still
            // describes what is printing - a rewritten temp file may be what
            // print_stats reports. Every other exit means it does not.
            if (self->printer_state_.print_state().last_preparing_exit() !=
                PreparingExit::Confirmed) {
                // Release the identity, but do NOT blank the display subjects:
                // a blanking deferred to the main thread would land after the
                // incoming filename had already been resolved and wipe it.
                // Whatever the printer reports next repopulates them.
                self->release_identity();
                return;
            }
            // Confirmed: the start this screen sent may name a plate the
            // commit-time load, made before the printer took it, could not.
            if (self->printing_plate_changed()) {
                self->reload_for_printing_plate();
                return;
            }
            // Confirmed. The commit-time load may have run before Moonraker had
            // the file - the longer the pre-start block, the likelier - and
            // nothing else refunds its retry budget: process_filename() will
            // early-return from here on, because the effective filename has not
            // changed. Give it one fresh ladder now that the file must exist.
            self->rearm_media_if_incomplete();
        },
        printer_state_.get_subjects_lifetime(), helix::ui::Dispatch::Immediate);

    // A start another app sent has no identity until its file opens
    // (PrinterPrintState::set_printer_side_pre_start()), and gets one when the
    // printer takes the job, even under the name print_stats already held, or
    // gives the previous job its name back when abandoned. Those changes arrive
    // with neither a filename nor a preparing epoch, so only entering and
    // leaving that unknown identity is acted on here.
    print_identity_observer_ = helix::ui::observe<int>(
        printer_state_.print_state().get_print_identity_epoch_subject(), this,
        [](ActivePrintMediaManager* self, int /*epoch*/) {
            auto& ps = self->printer_state_.print_state();
            const bool unknown =
                ps.printer_side_pre_start() && ps.get_effective_print_filename().empty();
            if (unknown == self->identity_unknown_) {
                return;
            }
            self->identity_unknown_ = unknown;
            if (unknown) {
                // Not through process_filename(): after a Klipper restart the
                // reported filename is empty, which it answers by keeping the
                // last job on screen.
                self->publish_unknown_identity();
                return;
            }
            self->process_filename(lv_subject_get_string(ps.get_print_filename_subject()));
        },
        printer_state_.get_subjects_lifetime(), helix::ui::Dispatch::Immediate);

    spdlog::debug("[ActivePrintMediaManager] Observer attached to print_filename subject");
}

ActivePrintMediaManager::~ActivePrintMediaManager() {
    // ObserverGuard handles cleanup automatically
    // NOTE: No logging here - spdlog may be destroyed before this singleton
    cancel_thumbnail_retry();
    unregister_moonraker_listeners();
}

void ActivePrintMediaManager::set_api(IMoonrakerAPI* api) {
    if (api_ != api) {
        unregister_moonraker_listeners();
    }
    api_ = api;
    spdlog::debug("[ActivePrintMediaManager] API set: {}", api ? "valid" : "nullptr");
    if (api_) {
        register_moonraker_listeners();
    }
}

void ActivePrintMediaManager::publish_thumbnail(const std::string& for_file,
                                                const std::string& path) {
    assert(!path.empty() &&
           "never publish an empty thumbnail path - use no_thumbnail_placeholder()");
    printer_state_.print_state().set_print_thumbnail(for_file, path);
}

void ActivePrintMediaManager::set_thumbnail_path(const std::string& for_file,
                                                 const std::string& path) {
    // Set the thumbnail path directly (bypasses Moonraker API lookup). The
    // caller owns the identity: this lands at print-start-confirmed time, which
    // can arrive before Moonraker reports the filename, so neither
    // thumbnail_source_filename_ nor last_effective_filename_ is trustworthy
    // here — the latter may still name the PREVIOUS print.
    // An empty path is the caller saying "no pre-extracted thumbnail"; that is
    // published as the placeholder, never as "".
    publish_thumbnail(for_file, path.empty() ? no_thumbnail_placeholder() : path);
    // A pre-extracted thumbnail (USB / embedded G-code) skips the fetch, but it
    // is NOT a completed load: recovery stays armed.
    thumbnail_origin_ = path.empty() ? ThumbnailOrigin::None : ThumbnailOrigin::PreSet;
    spdlog::debug("[ActivePrintMediaManager] Thumbnail path set directly for '{}': {}", for_file,
                  path);
}

bool ActivePrintMediaManager::has_thumbnail_for(const std::string& filename) {
    const char* current =
        lv_subject_get_string(printer_state_.print_state().get_print_thumbnail_path_subject());
    // The placeholder is what "no thumbnail" looks like on the wire now that the
    // empty string is never published. It must NOT read as a thumbnail here, or
    // the clear below would make load_thumbnail_for_file() skip its own fetch
    // and every print would stop at the placeholder.
    return current && current[0] != '\0' && strcmp(current, no_thumbnail_placeholder()) != 0 &&
           !filename.empty() && printer_state_.print_state().get_print_thumbnail_file() == filename;
}

ThumbnailCache::SuccessCallback
ActivePrintMediaManager::fetched_thumbnail_callback(const std::string& filename,
                                                    ThumbnailLoadContext ctx) {
    return
        [this, tok = lifetime_.token(), ctx, filename](const std::string& path, bool /*degraded*/) {
            // Runs wherever the completing fetch marshalled it to (prescale worker
            // or inline cache hit): no member access here, everything deferred.
            tok.defer("ActivePrintMediaManager::on_thumbnail", [this, ctx, filename, path]() {
                // Cleared BEFORE the staleness check: a superseded load's success
                // is dropped below without another callback ever firing, and the
                // pending flag must not outlive the extraction it names.
                if (self_serve_pending_for_ == filename) {
                    self_serve_pending_for_.clear();
                }
                if (!ctx.is_valid()) {
                    spdlog::trace("[ActivePrintMediaManager] Stale thumbnail callback, ignoring");
                    return;
                }
                publish_thumbnail(filename, path);
                if (thumbnail_retry_count_ > 0) {
                    spdlog::info("[ActivePrintMediaManager] Thumbnail loaded after {} retries: {}",
                                 thumbnail_retry_count_, path);
                } else {
                    spdlog::debug("[ActivePrintMediaManager] Thumbnail path set: {}", path);
                }
                thumbnail_origin_ = ThumbnailOrigin::Fetched;
                thumbnail_retry_count_ = 0;
                self_serve_failed_for_.clear();
                cancel_thumbnail_retry();
                helix::MemoryMonitor::log_now("thumbnail_loaded", spdlog::level::debug);
            });
        };
}

void ActivePrintMediaManager::self_serve_from_gcode(const std::string& filename,
                                                    const std::string& gcode_path,
                                                    const ThumbnailLoadContext& ctx) {
#if defined(HELIX_PLATFORM_ESP32)
    // No disk thumbnail cache on this platform, so header extraction has
    // nowhere to land (save_raw_png refuses to write). Skip the download.
    (void)filename;
    (void)gcode_path;
    (void)ctx;
#else
    if (!api_) {
        return;
    }
    if (thumbnail_origin_ == ThumbnailOrigin::Fetched) {
        // Same gate the metadata-success branch applies via skip_thumbnail:
        // a completed load has nothing left to self-serve, and a metadata
        // error arriving after the extraction published must not restart the
        // download/prescale cycle for the already-displayed image.
        return;
    }
    if (self_serve_pending_for_ == filename) {
        spdlog::debug("[ActivePrintMediaManager] Gcode header extraction for '{}' already in "
                      "flight, not starting a second download",
                      filename);
        return;
    }
    if (self_serve_failed_for_ == filename) {
        spdlog::debug("[ActivePrintMediaManager] Skipping gcode header extraction for '{}' "
                      "(already tried, nothing embedded)",
                      filename);
        return;
    }
    self_serve_pending_for_ = filename;
    // The error can land after this manager is destroyed (soft restart),
    // so it runs behind the lifetime guard like every other callback here.
    const std::function<void(const std::string&)> on_error = lifetime_.bg_cb(
        "ActivePrintMediaManager::on_extract_error", [this, filename](const std::string& error) {
            // Only the PERMANENT verdict (header read, nothing embedded —
            // kGcodeThumbnailNoneEmbedded) may stop future attempts;
            // transient failures stay retryable.
            if (self_serve_pending_for_ == filename) {
                self_serve_pending_for_.clear();
            }
            if (error.rfind(helix::kGcodeThumbnailNoneEmbedded, 0) == 0) {
                self_serve_failed_for_ = filename;
            }
            spdlog::debug("[ActivePrintMediaManager] Gcode header thumbnail extraction "
                          "failed for '{}': {}",
                          filename, error);
        });
    const helix::ThumbnailTarget target =
        helix::ThumbnailProcessor::get_target_for_display(helix::ThumbnailSize::Detail);
    auto on_success = fetched_thumbnail_callback(filename, ctx);

    if (helix::gcode::is_3mf(gcode_path)) {
        // A .3mf carries its renders as archive entries, never in a G-code
        // header: the printing plate's render, or the first sliced plate's.
        const int plate = printing_archive_plate(gcode_path).value_or(0);
        three_mf::ThreeMfReader(api_->transfers())
            .read_summary(
                gcode_path, 0, 0.0,
                // On the main thread, and only while this manager lives: the
                // API it fetches through is read there, never carried along.
                lifetime_.bg_cb(
                    "ActivePrintMediaManager::archive_summary",
                    [this, gcode_path, plate, target, ctx, on_success,
                     on_error](const three_mf::ArchiveSummary& summary) {
                        const auto* shown = three_mf::find_plate(summary, plate);
                        const zip::ZipEntry* entry =
                            shown ? three_mf::plate_thumbnail(*shown) : nullptr;
                        if (!entry || !api_) {
                            on_error(std::string(helix::kGcodeThumbnailNoneEmbedded) + gcode_path);
                            return;
                        }
                        helix::fetch_thumbnail_from_archive(gcode_path, *entry, 0, api_, target,
                                                            ctx, on_success, on_error);
                    }),
                on_error);
        return;
    }

    helix::fetch_thumbnail_from_gcode(gcode_path, helix::kGcodeThumbnailHeaderBytes, api_, target,
                                      ctx, std::move(on_success), on_error);
#endif
}

void ActivePrintMediaManager::publish_unknown_identity() {
    // A print with no name yet: nothing of the previous job's may show, and
    // whatever file it turns out to be loads afresh.
    last_effective_filename_.clear();
    last_loaded_thumbnail_filename_.clear();
    PrinterState* state = &printer_state_;
    helix::ui::queue_update("ActivePrintMediaManager::publish_unknown_identity",
                            [state]() { state->print_state().set_print_display_filename(""); });
    publish_thumbnail("", no_thumbnail_placeholder());
}

std::optional<int>
ActivePrintMediaManager::printing_archive_plate(const std::string& archive) const {
    return print_3mf::printing_plate(helix::gcode::rewritten_archive_plate(last_raw_filename_),
                                     printer_state_.print_state().confirmed_start_plate(
                                         PrinterPrintState::start_record_printer_id(), archive));
}

void ActivePrintMediaManager::describe_archive_plate(const std::string& filename,
                                                     const std::string& archive, int plate,
                                                     const ThumbnailLoadContext& ctx,
                                                     bool skip_thumbnail) {
#if defined(HELIX_PLATFORM_ESP32)
    (void)filename;
    (void)archive;
    (void)plate;
    (void)ctx;
    (void)skip_thumbnail;
#else
    spdlog::debug("[ActivePrintMediaManager] Describing '{}' from plate {} of its archive",
                  filename, plate);
    const std::function<void(const std::string&)> on_error = lifetime_.bg_cb(
        "ActivePrintMediaManager::archive_plate_error",
        [this, ctx, filename, plate](const std::string& error) {
            if (!ctx.is_valid()) {
                return;
            }
            spdlog::warn("[ActivePrintMediaManager] Reading plate {} of '{}' failed: {}", plate,
                         filename, error);
            helix::material_zoffset::MaterialZOffsetState::instance().note_print_file_unreadable();
            schedule_thumbnail_retry(filename);
        });
    three_mf::ThreeMfReader(api_->transfers())
        .read_summary(
            archive, 0, 0.0,
            lifetime_.bg_cb(
                "ActivePrintMediaManager::archive_plate",
                [this, filename, archive, plate, ctx, skip_thumbnail,
                 on_error](const three_mf::ArchiveSummary& summary) {
                    if (!ctx.is_valid()) {
                        return;
                    }
                    const auto* shown = three_mf::find_plate(summary, plate);
                    if (!shown) {
                        spdlog::warn("[ActivePrintMediaManager] '{}' holds no sliced plate",
                                     filename);
                        return;
                    }
                    const FileMetadata meta = three_mf::plate_file_metadata(*shown);
                    auto& print_state = printer_state_.print_state();
                    print_state.set_print_materials(materials_in_metadata(meta));
                    helix::material_zoffset::MaterialZOffsetState::instance().note_print_file(
                        helix::material_zoffset::first_filament(meta.filament_type));
                    helix::print_cost::ActivePrintCost::instance().set_file(archive, meta);
                    if (meta.estimated_time > 0) {
                        print_state.set_estimated_print_time(static_cast<int>(meta.estimated_time));
                    }
                    const zip::ZipEntry* entry = three_mf::plate_thumbnail(*shown);
                    if (skip_thumbnail || !entry || !api_) {
                        return;
                    }
                    helix::fetch_thumbnail_from_archive(
                        archive, *entry, 0, api_,
                        helix::ThumbnailProcessor::get_target_for_display(
                            helix::ThumbnailSize::Detail),
                        ctx, fetched_thumbnail_callback(filename, ctx), on_error);
                }),
            on_error);
#endif
}

void ActivePrintMediaManager::note_start_material(const std::string& gcode_path,
                                                  const FileMetadata* metadata) {
    auto& offsets = helix::material_zoffset::MaterialZOffsetState::instance();
    StartMaterialRead read;
    read.gcode_path = gcode_path;
    read.generation = start_material_generation_;
    if (metadata) {
        read.first_filament = helix::material_zoffset::first_filament(metadata->filament_type);
    }
    if (!offsets.material_from_print_file() || !api_) {
        if (read.first_filament) {
            offsets.note_print_file(*read.first_filament);
        }
        return;
    }
    // The filament list names every filament of the project, printed or not, so
    // its first entry can be one this print never uses.
    offsets.note_print_file_pending();
    if (metadata && metadata->gcode_start_byte > 0) {
        // Moonraker's start byte is the first G or M line, past any thumbnails;
        // the start call can come a little before it.
        constexpr uint64_t kLead = 16 * 1024;
        constexpr size_t kStartBlockBytes = 32 * 1024;
        const uint64_t start = metadata->gcode_start_byte;
        read.offset = start > kLead ? start - kLead : 0;
        read.length = static_cast<size_t>(start - read.offset) + kStartBlockBytes;
        read.covers_start = true;
    } else {
        read.length = helix::kPrinterStopScanBytes;
    }
    read_start_material(read);
}

void ActivePrintMediaManager::read_start_material(const StartMaterialRead& read) {
    api_->transfers().download_file_range(
        "gcodes", read.gcode_path, read.offset, read.length,
        [this, tok = lifetime_.token(), read](const std::string& head) {
            // bg thread: parse locally only.
            const auto material = helix::gcode::print_start_param(head, "MATERIAL");
            // A window that may have ended before the start call says nothing
            // about whether the file has one.
            const bool whole = read.covers_start || head.size() < read.length;
            tok.defer("ActivePrintMediaManager::start_material", [this, read, material, whole]() {
                if (read.generation != start_material_generation_) {
                    return;
                }
                auto& offsets = helix::material_zoffset::MaterialZOffsetState::instance();
                if (material) {
                    offsets.note_print_file(*material);
                    return;
                }
                const bool guess = whole && read.first_filament;
                spdlog::info("[ActivePrintMediaManager] No print start call found in '{}': {}",
                             read.gcode_path,
                             guess ? "taking its first filament " + *read.first_filament
                                   : std::string("its material is unknown"));
                if (guess) {
                    offsets.note_print_file(*read.first_filament);
                } else {
                    offsets.note_print_file_unreadable();
                }
            });
        },
        lifetime_.bg_cb(
            "ActivePrintMediaManager::start_material_error",
            [this, read](const MoonrakerError& err) {
                if (read.generation != start_material_generation_) {
                    return;
                }
                spdlog::warn("[ActivePrintMediaManager] Could not read the start of '{}' for its "
                             "material ({} retries left): {}",
                             read.gcode_path, read.retries_left, err.message);
                if (read.retries_left > 0 && api_) {
                    StartMaterialRead again = read;
                    --again.retries_left;
                    read_start_material(again);
                    return;
                }
                helix::material_zoffset::MaterialZOffsetState::instance()
                    .note_print_file_unreadable();
            }));
}

void ActivePrintMediaManager::process_filename(const char* raw_filename) {
    // Empty filename means print ended or idle - DON'T clear immediately
    // The thumbnail/metadata should persist so the user can see what was printing
    // (especially after cancel→firmware_restart where Klipper reports empty filename)
    // Clearing will happen naturally when a NEW print starts with a different filename
    if (!raw_filename || raw_filename[0] == '\0') {
        if (!last_was_empty_) {
            spdlog::debug("[ActivePrintMediaManager] Filename empty - preserving current display");
            last_was_empty_ = true;
        }
        return;
    }
    last_was_empty_ = false;
    helix::MemoryMonitor::log_now("active_media_process_filename", spdlog::level::debug);

    std::string filename = raw_filename;
    last_raw_filename_ = filename;

    // Which print this is - override, retirement and temp-path resolution
    // included - is decided by PrinterPrintState before print_filename_ is
    // published. This manager used to derive it independently and the panel did
    // too, from separate override members that cleared on different rules; any
    // divergence dropped the thumbnail silently (prestonbrown/helixscreen#1339).
    const std::string effective_filename =
        printer_state_.print_state().get_effective_print_filename();

    // Skip if effective filename hasn't changed (makes processing idempotent)
    if (effective_filename == last_effective_filename_) {
        return;
    }
    last_effective_filename_ = effective_filename;

    // The last print's cost is not this one's, whether or not this file's
    // metadata ever arrives to price it. Queued like the display name below,
    // so it lands before any metadata reply this load starts.
    helix::ui::queue_update("ActivePrintMediaManager::clear_print_cost",
                            []() { helix::print_cost::ActivePrintCost::instance().clear(); });

    // Update display filename subject
    std::string display_name = get_job_display_name(effective_filename);
    spdlog::debug("[ActivePrintMediaManager] Display filename: {}", display_name);

    // Thread-safe update to display filename subject (RAII via unique_ptr)
    // Capture printer_state_ reference to avoid using global in tests
    PrinterState* state = &printer_state_;
    helix::ui::queue_update<std::string>(
        std::make_unique<std::string>(display_name),
        [state](std::string* name) { state->print_state().set_print_display_filename(*name); });

    if (effective_filename.empty()) {
        publish_unknown_identity();
        return;
    }

    // Load thumbnail if filename changed
    if (effective_filename != last_loaded_thumbnail_filename_) {
        // Whether the published path survives is decided by the path's own
        // identity, not by this manager's history. A path published FOR this
        // file (USB / PrintStartController pre-set) is kept; anything else is
        // cleared so load_thumbnail_for_file() can't short-circuit on it.
        //
        // The old guard asked "have WE loaded a thumbnail before?" and skipped
        // the clear when we hadn't. A manager that never processed the previous
        // print — fresh after a reconnect or a restart mid-print — therefore
        // adopted that print's path as if it were ours.
        const bool preset_for_this_file = has_thumbnail_for(effective_filename);
        if (!preset_for_this_file) {
            // The clear belongs to the file we are about to load for: "nothing
            // yet for effective_filename", not "nothing for the previous print".
            publish_thumbnail(effective_filename, no_thumbnail_placeholder());
#if defined(HELIX_PLATFORM_ESP32)
            // Same clear for the PSRAM slot: on ESP32 the image lives in a
            // PSRAM buffer rather than at a path, and a stale buffer would
            // short-circuit exactly like a stale path. Main thread:
            // process_filename runs from an immediate observer on
            // print_filename, which PrinterState only sets there.
            printer_state_.print_state().set_print_psram_thumbnail(nullptr);
#endif
        }
        // New file: drop any pending retry for the previous file and reset
        // the per-filename retry budget. The self-serve bookkeeping goes with
        // it — a different file (or the next print of this one) may carry
        // thumbnails even if the last attempt found none.
        cancel_thumbnail_retry();
        thumbnail_retry_count_ = 0;
        self_serve_failed_for_.clear();
        self_serve_pending_for_.clear();
        // Unknown until this file's metadata says, not the last file's.
        printer_state_.print_state().set_estimated_print_time(0);
        thumbnail_origin_ = preset_for_this_file ? ThumbnailOrigin::PreSet : ThumbnailOrigin::None;
        load_thumbnail_for_file(effective_filename);
        last_loaded_thumbnail_filename_ = effective_filename;
    }
}

std::function<void(const std::string&)>
ActivePrintMediaManager::retry_after_error(const char* tag, const std::string& filename,
                                           ThumbnailLoadContext ctx, std::string what,
                                           std::function<void()> before_retry) {
    return [this, tok = lifetime_.token(), tag, ctx, filename, what = std::move(what),
            before_retry = std::move(before_retry)](const std::string& error) {
        // Runs on whichever worker failed: copy the message, marshal ALL member
        // access (retry bookkeeping) to main.
        tok.defer(tag, [this, ctx, filename, what, before_retry, message = error]() {
            if (!ctx.is_valid()) {
                return; // superseded by a newer load
            }
            spdlog::warn("[ActivePrintMediaManager] {} failed for '{}' (attempt {}/{}): {}", what,
                         filename, thumbnail_retry_count_ + 1, kMaxThumbnailAttempts, message);
            if (before_retry) {
                before_retry();
            }
            schedule_thumbnail_retry(filename);
        });
    };
}

void ActivePrintMediaManager::load_thumbnail_for_file(const std::string& filename) {
    // A path already published FOR THIS FILE (e.g., PrintStartController set it
    // from USB) makes the thumbnail download unnecessary. We still need metadata
    // for layer_count and estimated_time, so don't early-return. A path
    // published for some OTHER file is not ours to reuse, so it does not skip
    // anything.
    const bool skip_thumbnail = has_thumbnail_for(filename);
    if (skip_thumbnail) {
        spdlog::debug(
            "[ActivePrintMediaManager] Thumbnail already set for '{}', will fetch metadata only",
            filename);
        // Record the provenance WITHOUT claiming the load finished: a pre-set
        // path skips the fetch but must leave the retry ladder and the
        // notification re-triggers armed. Only a completed fetch sets Fetched.
        if (thumbnail_origin_ != ThumbnailOrigin::Fetched) {
            thumbnail_origin_ = ThumbnailOrigin::PreSet;
        }
    }

    // Skip if no API available
    if (!api_) {
        spdlog::debug("[ActivePrintMediaManager] No API available - skipping thumbnail load");
        return;
    }

    // A new load generation supersedes any in-flight extraction: the cache
    // drops a superseded success without invoking either callback, so the
    // pending flag must not survive into this generation. The cost is at
    // most one duplicate header download per generation, and only when the
    // previous download outlasts the retry backoff.
    self_serve_pending_for_.clear();
    // The materials belong to the file being loaded; until its metadata says,
    // they are unknown.
    printer_state_.print_state().set_print_materials({});
    ++start_material_generation_;
    auto& offsets = helix::material_zoffset::MaterialZOffsetState::instance();
    offsets.note_print_file_pending();

    // One staleness context per load. Creating it bumps thumbnail_load_generation_,
    // so every callback still in flight from an earlier load now reports stale.
    // Created after the no-API return, so no generation is burned when nothing
    // could load. The context also carries our lifetime token, which is
    // what lets it be handed straight to the thumbnail cache below.
    //
    // NOTE: is_valid() consults that token, so it is NOT a thread guard — every
    // check below sits inside an already-marshalled tok.defer() body (L081 Mech C).
    ThumbnailLoadContext ctx = ThumbnailLoadContext::create(lifetime_, &thumbnail_load_generation_);

    // A job with no file behind it (Kalico's PRINT_PA_TOWER prints as "PA
    // tower") has no metadata or thumbnail for Moonraker to give, and every
    // retry of the lookup would fail the same way. Checked after the context
    // above, so a reply still out for the previous file arrives stale.
    if (!helix::gcode::names_a_print_file(filename)) {
        spdlog::debug("[ActivePrintMediaManager] '{}' names no file - no metadata to load",
                      filename);
        offsets.note_print_file_unreadable();
        return;
    }

    // Resolve to original filename if this is a modified temp file
    // (Moonraker only has metadata for original files, not modified copies)
    std::string metadata_filename = resolve_gcode_filename(filename);

    described_plate_.reset();
#if !defined(HELIX_PLATFORM_ESP32)
    if (helix::gcode::is_3mf(metadata_filename)) {
        if (const std::optional<int> plate = printing_archive_plate(metadata_filename)) {
            described_plate_ = plate;
            describe_archive_plate(filename, metadata_filename, *plate, ctx, skip_thumbnail);
            return;
        }
    }
#endif

    spdlog::debug("[ActivePrintMediaManager] Loading metadata for: {}", metadata_filename);

    // Get file metadata for layer count, estimated time, and optionally thumbnail.
    //
    // THREADING: get_file_metadata invokes its success callback on the Moonraker
    // WebSocket background thread. The ONLY work allowed on that thread is
    // this-free local parsing — everything that touches `this`, `printer_state_`,
    // `api_`, the load context, or any subject is marshalled to the main thread
    // via tok.defer(). The metadata struct is copied by value into the deferred
    // body so the bg-thread reference can't dangle.
    api_->files().get_file_metadata(
        metadata_filename,
        [this, tok = lifetime_.token(), ctx, skip_thumbnail, filename,
         metadata_filename](const FileMetadata& metadata) {
            // bg thread: copy the metadata, then marshal ALL member access to main.
            tok.defer("ActivePrintMediaManager::on_metadata", [this, ctx, skip_thumbnail, filename,
                                                               metadata_filename, metadata]() {
                // main thread, `this` valid + lifetime-checked.
                // Drop stale callbacks superseded by a newer load.
                if (!ctx.is_valid()) {
                    spdlog::trace("[ActivePrintMediaManager] Stale metadata callback, ignoring");
                    return;
                }

                printer_state_.print_state().set_print_materials(materials_in_metadata(metadata));
                note_start_material(metadata_filename, &metadata);
                helix::print_cost::ActivePrintCost::instance().set_file(metadata_filename,
                                                                        metadata);

                // Slice layer heights power the Z-height current-layer derivation
                // for printers whose slicer never reports a layer number. Thread
                // these through independently of layer_count: heights are useful
                // even when the total came from the gcode-header fallback below.
                if (metadata.layer_height > 0.0) {
                    printer_state_.print_state().set_print_layer_heights(
                        metadata.layer_height, metadata.first_layer_height);
                    spdlog::debug("[ActivePrintMediaManager] Set layer heights from metadata: "
                                  "layer={:.3f}mm first={:.3f}mm",
                                  metadata.layer_height, metadata.first_layer_height);
                }

                // Set total layer count from metadata
                if (metadata.layer_count > 0) {
                    printer_state_.print_state().set_print_layer_total(
                        static_cast<int>(metadata.layer_count));
                    spdlog::debug("[ActivePrintMediaManager] Set total layers from metadata: {}",
                                  metadata.layer_count);
                } else if (lv_subject_get_int(
                               printer_state_.print_state().get_print_layer_total_subject()) > 0) {
                    // Retry pass: an earlier attempt already filled the layer
                    // total (gcode header scan) — don't re-download the header.
                    spdlog::debug("[ActivePrintMediaManager] Layer total already set, "
                                  "skipping gcode header re-scan");
                } else {
                    // Moonraker didn't provide layer count — scan gcode header directly.
                    // Download the first 16KB and parse slicer comments for layer info.
                    // Started on the main thread; its bg callback follows the same pattern.
                    spdlog::info("[ActivePrintMediaManager] No layer count in metadata, "
                                 "scanning gcode header");
                    bool need_est_time = (metadata.estimated_time <= 0);
                    api_->transfers().download_file_partial(
                        "gcodes", metadata_filename, 16 * 1024,
                        [this, tok = lifetime_.token(), ctx,
                         need_est_time](const std::string& content) {
                            // bg thread (HttpExecutor::slow worker): parse locally only.
                            auto header =
                                helix::gcode::extract_header_metadata_from_content(content);
                            // main thread: re-check staleness + apply.
                            tok.defer("ActivePrintMediaManager::on_gcode_header",
                                      [this, ctx, need_est_time, header]() {
                                          if (!ctx.is_valid()) {
                                              return;
                                          }
                                          if (header.layer_count > 0) {
                                              printer_state_.print_state().set_print_layer_total(
                                                  static_cast<int>(header.layer_count));
                                              spdlog::info("[ActivePrintMediaManager] Set total "
                                                           "layers from gcode header: {}",
                                                           header.layer_count);
                                          }
                                          if (need_est_time && header.estimated_time_seconds > 0) {
                                              printer_state_.print_state().set_estimated_print_time(
                                                  static_cast<int>(header.estimated_time_seconds));
                                              spdlog::info(
                                                  "[ActivePrintMediaManager] Set estimated "
                                                  "time from gcode header: {}s",
                                                  static_cast<int>(header.estimated_time_seconds));
                                          }
                                      });
                        },
                        // Reaching here means metadata came back without a layer count
                        // and the header scan also failed, so nothing has set
                        // layer_total. Without a retry this print shows layers 0/0 for
                        // its entire duration.
                        [retry = retry_after_error("ActivePrintMediaManager::on_gcode_header_error",
                                                   filename, ctx, "Gcode header fetch")](
                            const MoonrakerError& err) { retry(err.message); });
                }

                // Store slicer's estimated print time for remaining time fallback
                if (metadata.estimated_time > 0) {
                    printer_state_.print_state().set_estimated_print_time(
                        static_cast<int>(metadata.estimated_time));
                    spdlog::debug(
                        "[ActivePrintMediaManager] Set estimated print time from metadata: {}s",
                        metadata.estimated_time);
                }

                // Skip thumbnail fetch if one is already set
                if (skip_thumbnail) {
                    spdlog::debug(
                        "[ActivePrintMediaManager] Skipping thumbnail fetch (already set)");
                    return;
                }

#if defined(HELIX_PLATFORM_ESP32)
                // The print-status panel draws its thumbnail in a 377x260 box
                // (contain) at 800x480 and the home print card in 119x84, so
                // one image fitted to that box serves both; LVGL scales it
                // down for the card. Worst case 377x260 RGB565A8 = 294KB.
                constexpr int kEsp32ThumbnailBoxW = 377;
                constexpr int kEsp32ThumbnailBoxH = 260;
                const int box_w = kEsp32ThumbnailBoxW;
                const int box_h = kEsp32ThumbnailBoxH;
#else
                // Detail-sized (200-400px): serves both the card and the
                // status panel, since LVGL scales down efficiently.
                const helix::ThumbnailTarget detail_target =
                    helix::ThumbnailProcessor::get_target_for_display(helix::ThumbnailSize::Detail);
                const int box_w = detail_target.width;
                const int box_h = detail_target.height;
#endif
                const std::string resolved_thumb_path = helix::select_and_resolve_thumbnail(
                    metadata.thumbnails, helix::gcode_dir_of(metadata_filename), box_w, box_h);
                if (resolved_thumb_path.empty()) {
                    // Metadata record exists but has no thumbnails. Briefly this
                    // can mean Moonraker is still mid-scan, but the common cause
                    // is a file sliced WITHOUT thumbnails — a permanent
                    // condition. Retry only kMaxEmptyThumbnailRetries times and
                    // warn once; filelist_changed/klippy_ready re-triggers cover
                    // the late-scan case beyond that.
                    spdlog::log(thumbnail_retry_count_ == 0 ? spdlog::level::warn
                                                            : spdlog::level::debug,
                                "[ActivePrintMediaManager] No thumbnail in metadata for '{}' "
                                "(attempt {}/{}) - file may lack thumbnails or scan is "
                                "incomplete",
                                metadata_filename, thumbnail_retry_count_ + 1,
                                kMaxEmptyThumbnailRetries + 1);
                    // The gcode itself usually still carries embedded
                    // thumbnails (slicers write them into the comment header
                    // even when the metadata path drops them). Self-serve
                    // from there; success publishes through the normal
                    // channel and disarms the retry scheduled below.
                    self_serve_from_gcode(filename, metadata_filename, ctx);
                    schedule_thumbnail_retry(filename, kMaxEmptyThumbnailRetries);
                    return;
                }

                spdlog::debug("[ActivePrintMediaManager] Found thumbnail: {}", resolved_thumb_path);

#if defined(HELIX_PLATFORM_ESP32)
                // ESP32 (Task 11 R2): no disk thumbnail cache on this platform
                // (Task 10 R6), so ThumbnailCache/ThumbnailProcessor are
                // bypassed entirely. Fetch the PNG bytes over the HTTP lane and
                // decode them into a PSRAM-backed lv_image_dsc_t instead of a
                // cache file — same shape as the print-select card fetch in
                // ui_panel_print_select.cpp. print_thumbnail_path_ carries the
                // shared no_thumbnail_placeholder() (benchy) on this platform; the
                // real image arrives via print_psram_thumb_gen, whose observer
                // replaces the placeholder src with the PSRAM descriptor.
                constexpr size_t kEsp32ThumbnailMaxBytes = 512 * 1024;

                // MANDATORY threading: EspHttpLane invokes on_success/on_error
                // directly on its own worker thread with no marshaling. Both
                // callbacks below do only local byte-copy/PSRAM work there and
                // route every member touch through tok.defer(). `this` is
                // captured only to pass into the deferred body, never
                // dereferenced on the worker.
                api_->transfers().download_file_partial(
                    "gcodes", resolved_thumb_path, kEsp32ThumbnailMaxBytes,
                    [this, tok = lifetime_.token(), ctx, filename,
                     resolved_thumb_path](const std::string& png_bytes) {
                        // lane worker: decode + PSRAM copy only, no widgets, no
                        // members. The decode belongs here, not on the UI thread:
                        // this build has no LVGL OS layer, lv_malloc is plain
                        // malloc, lodepng touches no LVGL state, and only the
                        // finished image crosses over via tok.defer. On the UI
                        // thread it would add ~100ms+ to an already stalled boot.
                        helix::ThumbnailDecodeFailure failure{};
                        auto thumb = helix::ui::EspPsramThumbnail::create_decoded(
                            png_bytes, kEsp32ThumbnailBoxW, kEsp32ThumbnailBoxH, failure);
                        if (!thumb) {
                            // A PSRAM shortage while the UI builds is transient and
                            // worth a later attempt; a corrupt, unsupported or
                            // truncated PNG fails the same way every time, so the
                            // placeholder stays.
                            tok.defer("ActivePrintMediaManager::on_thumbnail_decode_failed",
                                      [this, ctx, filename, resolved_thumb_path, failure]() {
                                          if (!ctx.is_valid()) {
                                              return;
                                          }
                                          if (failure !=
                                              helix::ThumbnailDecodeFailure::OutOfMemory) {
                                              spdlog::warn("[ActivePrintMediaManager] Thumbnail {} "
                                                           "is corrupt or too large to decode; "
                                                           "keeping the placeholder",
                                                           resolved_thumb_path);
                                              return;
                                          }
                                          spdlog::warn("[ActivePrintMediaManager] Could not decode "
                                                       "thumbnail {}: out of memory (PSRAM free "
                                                       "{}KB)",
                                                       resolved_thumb_path,
                                                       helix::get_system_memory_info().free_kb);
                                          schedule_thumbnail_retry(filename, kMaxDecodeRetries);
                                      });
                            return;
                        }
                        // The last shared_ptr release must happen on the UI
                        // thread — see esp_psram_thumbnail.h. If tok is already
                        // expired, defer() drops the lambda on this worker and
                        // the destructor's on_main_thread() guard skips the
                        // cache drop, which is the safe degenerate case.
                        tok.defer(
                            "ActivePrintMediaManager::on_psram_thumbnail",
                            [this, ctx, resolved_thumb_path, thumb = std::move(thumb)]() mutable {
                                if (!ctx.is_valid()) {
                                    spdlog::trace("[ActivePrintMediaManager] Stale PSRAM "
                                                  "thumbnail callback, ignoring");
                                    return;
                                }
                                printer_state_.print_state().set_print_psram_thumbnail(
                                    std::move(thumb));
                                if (thumbnail_retry_count_ > 0) {
                                    spdlog::info("[ActivePrintMediaManager] PSRAM thumbnail "
                                                 "loaded after {} retries: {}",
                                                 thumbnail_retry_count_, resolved_thumb_path);
                                } else {
                                    spdlog::info("[ActivePrintMediaManager] PSRAM thumbnail "
                                                 "loaded: {}",
                                                 resolved_thumb_path);
                                }
                                thumbnail_origin_ = ThumbnailOrigin::Fetched;
                                thumbnail_retry_count_ = 0;
                                cancel_thumbnail_retry();
                                helix::MemoryMonitor::log_now("thumbnail_loaded",
                                                              spdlog::level::debug);
                            });
                    },
                    [retry = retry_after_error("ActivePrintMediaManager::on_thumbnail_error",
                                               filename, ctx, "PSRAM thumbnail download")](
                        const MoonrakerError& error) { retry(error.message); });
#else
                // The load's own context goes to the cache, so a result superseded by
                // a newer load is dropped at the cache boundary; our success callback
                // re-checks it after marshalling because the cache's guard alone says
                // nothing about `this`.
                ThumbnailRequest req;
                req.key = resolved_thumb_path;
                req.target = detail_target;
                req.api = api_;
                // Moonraker's mtime for the gcode file this thumbnail came out
                // of. Without it the cache serves whatever it rendered the first
                // time this filename was printed, so a re-slice under the same
                // name shows the old model for the entire job. Zero (metadata
                // that omits it) degrades to skipping validation, as before.
                req.source_modified = static_cast<time_t>(metadata.modified);

                get_thumbnail_cache().fetch(
                    req, ctx, fetched_thumbnail_callback(filename, ctx),
                    retry_after_error("ActivePrintMediaManager::on_thumbnail_error", filename, ctx,
                                      "Thumbnail download"));
#endif
            });
        },
        // Happens when Moonraker hasn't finished scanning a just-uploaded file
        // (OrcaSlicer upload-and-print) or on transient RPC failures. A metadata
        // endpoint that errors outright (a customized fork can 404 it for every file)
        // never gets better within the ladder's lifetime, so self-serve now rather
        // than after the retries run out. Genuinely transient failures still get the
        // ladder; a successful extraction disarms it.
        [retry = retry_after_error("ActivePrintMediaManager::on_metadata_error", filename, ctx,
                                   "Thumbnail metadata fetch of '" + metadata_filename + "'",
                                   [this, filename, metadata_filename, ctx]() {
                                       self_serve_from_gcode(filename, metadata_filename, ctx);
                                       note_start_material(metadata_filename, nullptr);
                                   })](const MoonrakerError& err) { retry(err.message); },
        true // silent - don't trigger RPC_ERROR event/toast
    );
}

// Bounded thumbnail retry

uint32_t ActivePrintMediaManager::retry_delay_ms(int retry_number) {
    switch (retry_number) {
    case 1:
        return 2000;
    case 2:
        return 5000;
    case 3:
        return 10000;
    case 4:
        return 20000;
    default:
        return 30000;
    }
}

void ActivePrintMediaManager::schedule_thumbnail_retry(const std::string& filename,
                                                       int max_retries) {
    // Main thread only — callers are either main-thread code or bg callbacks
    // that marshalled here via tok.defer().
    if (filename.empty() || filename != last_effective_filename_) {
        spdlog::debug("[ActivePrintMediaManager] Skipping retry for '{}' - no longer current",
                      filename);
        return;
    }
    if (retry_timer_) {
        return; // a retry is already pending for this filename
    }
    if (thumbnail_retry_count_ >= max_retries) {
        spdlog::warn("[ActivePrintMediaManager] Giving up on thumbnail for '{}' after {} attempts",
                     filename, thumbnail_retry_count_ + 1);
        // An extraction started by the error body that led here still holds
        // the current generation. Creating a context now would bump it and
        // drop that extraction's success as stale — with the ladder
        // exhausted, nothing would ever re-attempt. Let the in-flight
        // extraction finish: its success publishes and disarms.
        if (self_serve_pending_for_ == filename) {
            spdlog::debug("[ActivePrintMediaManager] Extraction for '{}' still in flight at "
                          "ladder exhaustion - deferring to it",
                          filename);
            return;
        }
        // The metadata ladder is exhausted. On a Moonraker whose metadata
        // path is broken entirely (a customized fork can 404 the endpoint
        // for every file), the gcode header is the only source left. A file
        // whose extraction already failed is skipped by the negative cache.
        ThumbnailLoadContext extract_ctx =
            ThumbnailLoadContext::create(lifetime_, &thumbnail_load_generation_);
        self_serve_from_gcode(filename, resolve_gcode_filename(filename), extract_ctx);
        return;
    }

    thumbnail_retry_count_++;
    uint32_t delay = retry_delay_ms(thumbnail_retry_count_);
    retry_filename_ = filename;
    retry_generation_ = thumbnail_load_generation_.load(std::memory_order_relaxed);
    retry_timer_.reset(lv_timer_create(retry_timer_cb, delay, this));
    lv_timer_set_repeat_count(retry_timer_.get(), 1); // one-shot

    spdlog::info("[ActivePrintMediaManager] Scheduling thumbnail retry for '{}' in {} ms "
                 "(attempt {}/{})",
                 filename, delay, thumbnail_retry_count_ + 1, max_retries + 1);
}

void ActivePrintMediaManager::rearm_media_if_incomplete() {
    if (last_effective_filename_.empty() || !api_) {
        return;
    }
    const bool have_layers =
        lv_subject_get_int(printer_state_.print_state().get_print_layer_total_subject()) > 0;
    const bool have_thumbnail = thumbnail_origin_ == ThumbnailOrigin::Fetched ||
                                thumbnail_origin_ == ThumbnailOrigin::PreSet;
    if (have_layers && have_thumbnail) {
        return; // nothing missing
    }

    spdlog::info("[ActivePrintMediaManager] Print confirmed with incomplete media "
                 "(layers={}, thumbnail={}) - re-arming load for '{}'",
                 have_layers, have_thumbnail, last_effective_filename_);
    restart_media_load();
}

bool ActivePrintMediaManager::printing_plate_changed() const {
#if defined(HELIX_PLATFORM_ESP32)
    return false;
#else
    if (last_effective_filename_.empty() || !api_) {
        return false;
    }
    const std::string archive = resolve_gcode_filename(last_effective_filename_);
    return helix::gcode::is_3mf(archive) && printing_archive_plate(archive) != described_plate_;
#endif
}

void ActivePrintMediaManager::reload_for_printing_plate() {
    spdlog::info("[ActivePrintMediaManager] '{}' prints a different plate than its media "
                 "describes - reloading",
                 last_effective_filename_);
    // The fetched render is another plate's; one set from outside is kept.
    if (thumbnail_origin_ == ThumbnailOrigin::Fetched) {
        publish_thumbnail(last_effective_filename_, no_thumbnail_placeholder());
        thumbnail_origin_ = ThumbnailOrigin::None;
    }
    restart_media_load();
}

void ActivePrintMediaManager::restart_media_load() {
    cancel_thumbnail_retry();
    thumbnail_retry_count_ = 0;
    // A new print of the same file may be a re-slice that added thumbnails,
    // so the permanent-extraction verdict does not carry across prints.
    self_serve_failed_for_.clear();
    self_serve_pending_for_.clear();
    load_thumbnail_for_file(last_effective_filename_);
}

void ActivePrintMediaManager::cancel_thumbnail_retry() {
    // LvglTimerGuard::reset() neuters via lv_timer_cancel_safe() instead of
    // deleting — safe even when called from inside an UpdateQueue callback
    // while lv_timer_handler is iterating the timer list (#750/#751).
    retry_timer_.reset();
    retry_filename_.clear();
}

void ActivePrintMediaManager::retry_timer_cb(lv_timer_t* timer) {
    auto* self = static_cast<ActivePrintMediaManager*>(lv_timer_get_user_data(timer));
    // One-shot timer (repeat_count 1): LVGL deletes it right after this
    // callback returns, so release the guard's reference first.
    self->retry_timer_.release();
    self->on_retry_timer_fired();
}

void ActivePrintMediaManager::on_retry_timer_fired() {
    if (retry_filename_.empty() || retry_filename_ != last_effective_filename_) {
        spdlog::debug("[ActivePrintMediaManager] Stale retry (file changed), skipping");
        return;
    }
    if (retry_generation_ != thumbnail_load_generation_.load(std::memory_order_relaxed)) {
        spdlog::debug("[ActivePrintMediaManager] Stale retry (superseded load), skipping");
        return;
    }
    if (thumbnail_origin_ == ThumbnailOrigin::Fetched) {
        return; // a fetch completed in the meantime
    }
    spdlog::info("[ActivePrintMediaManager] Retrying thumbnail load for '{}' (attempt {}/{})",
                 retry_filename_, thumbnail_retry_count_ + 1, kMaxThumbnailAttempts);
    load_thumbnail_for_file(retry_filename_);
}

// Moonraker notification re-triggers

void ActivePrintMediaManager::register_moonraker_listeners() {
    if (!api_ || listener_api_ == api_) {
        return;
    }
    listener_api_ = api_;

    const std::string suffix = std::to_string(reinterpret_cast<uintptr_t>(this));
    filelist_handler_name_ = "apmm_filelist_" + suffix;
    klippy_ready_handler_name_ = "apmm_klippy_ready_" + suffix;

    // THREADING: method callbacks fire on the WebSocket background thread.
    // Parse into locals there; ALL member access happens on the main thread
    // via token.defer() (same idiom as AmsBackendAd5xIfs's klippy listener).
    // The token captured at registration time expires when the manager is
    // destroyed, so late notifications no-op.
    auto token = lifetime_.token();

    // Re-trigger when the file we're printing (re)appears in the file list —
    // covers Moonraker finishing its metadata scan after the print started.
    api_->register_method_callback(
        "notify_filelist_changed", filelist_handler_name_, [this, token](const json& msg) {
            // bg thread: defensive parse into plain strings only — no member
            // access. Moonraker can send null/missing fields (use find()+is_*).
            std::string action;
            std::string item_path;
            std::string source_path;
            if (const json* p = json_util::notification_payload(msg)) {
                action = json_util::safe_string(*p, "action");
                auto* item_it = helix::json_util::find_object(*p, "item");
                if (item_it != nullptr) {
                    item_path = json_util::safe_string(*item_it, "path");
                }
                auto* src_it = helix::json_util::find_object(*p, "source_item");
                if (src_it != nullptr) {
                    source_path = json_util::safe_string(*src_it, "path");
                }
            }
            token.defer("ActivePrintMediaManager::on_filelist_changed",
                        [this, action = std::move(action), item_path = std::move(item_path),
                         source_path = std::move(source_path)]() {
                            handle_filelist_changed(action, item_path, source_path);
                        });
        });

    // Re-trigger on klippy ready — covers WebSocket reconnect mid-print where
    // the filename subject never changes, so no observer fires.
    api_->register_method_callback(
        "notify_klippy_ready", klippy_ready_handler_name_, [this, token](const json& /*msg*/) {
            token.defer("ActivePrintMediaManager::on_klippy_ready",
                        [this]() { retrigger_thumbnail_load("klippy_ready"); });
        });

    spdlog::debug("[ActivePrintMediaManager] Registered Moonraker notification listeners");
}

void ActivePrintMediaManager::unregister_moonraker_listeners() {
    // NOTE: during teardown this is a no-op BY DESIGN. Both teardown paths
    // (Application::shutdown and the soft-restart path in application.cpp)
    // call set_moonraker_manager(nullptr) at step 1, long before
    // deinit_active_print_media_manager() runs — so get_moonraker_manager()
    // is always null here during teardown and the unregistration is skipped.
    // The branch below only executes on a set_api() transition (api swapped
    // or cleared while the app is running).
    //
    // Safety for the skipped case does NOT depend on unregistration: the
    // registered lambdas capture a lifetime token that expires when this
    // manager is destroyed (stale notifications parse into locals bg-side and
    // the token.defer() apply no-ops), and the client owning the callback map
    // is destroyed later in the same teardown sequence.
    auto* mgr = get_moonraker_manager();
    if (mgr && listener_api_) {
        if (!filelist_handler_name_.empty()) {
            listener_api_->unregister_method_callback("notify_filelist_changed",
                                                      filelist_handler_name_);
        }
        if (!klippy_ready_handler_name_.empty()) {
            listener_api_->unregister_method_callback("notify_klippy_ready",
                                                      klippy_ready_handler_name_);
        }
    }
    listener_api_ = nullptr;
    filelist_handler_name_.clear();
    klippy_ready_handler_name_.clear();
}

void ActivePrintMediaManager::handle_filelist_changed(const std::string& action,
                                                      const std::string& item_path,
                                                      const std::string& source_path) {
    // Main thread (marshalled via token.defer).
    if (last_effective_filename_.empty()) {
        return;
    }

    // Only actions that can make metadata/thumbnails (re)appear. Notably NOT
    // delete_file — re-querying a just-deleted file would start a
    // guaranteed-to-fail retry ladder.
    if (action != "create_file" && action != "modify_file" && action != "move_file" &&
        action != "root_update") {
        return;
    }

    if (thumbnail_origin_ == ThumbnailOrigin::Fetched) {
        // A new file written under the loaded name (a same-name re-upload)
        // makes the loaded media another file's: the thumbnail cache drops the
        // copy the published path points at when Moonraker rewrites the
        // thumbnails, so the path would name a missing file.
        const std::string metadata_filename = resolve_gcode_filename(last_effective_filename_);
        if (action == "root_update" ||
            (item_path != metadata_filename && item_path != last_effective_filename_)) {
            return;
        }
        spdlog::info("[ActivePrintMediaManager] '{}' replaced ({}) - reloading its media",
                     metadata_filename, action);
        publish_thumbnail(last_effective_filename_, no_thumbnail_placeholder());
        thumbnail_origin_ = ThumbnailOrigin::None;
        restart_media_load();
        return;
    }

    if (action == "root_update") {
        spdlog::info("[ActivePrintMediaManager] filelist root_update with thumbnail missing");
        retrigger_thumbnail_load("filelist_changed");
        return;
    }

    // Metadata lookups use the resolved filename, so match against both forms.
    const std::string metadata_filename = resolve_gcode_filename(last_effective_filename_);
    const bool item_matches = !item_path.empty() && (item_path == metadata_filename ||
                                                     item_path == last_effective_filename_);
    const bool source_matches = !source_path.empty() && (source_path == metadata_filename ||
                                                         source_path == last_effective_filename_);

    if (action == "move_file" && !item_matches && source_matches) {
        // The printing file was moved/renamed: its metadata now lives under
        // the destination path (item). Reload from there — but only if the
        // notification actually carried a destination.
        if (item_path.empty()) {
            return;
        }
        spdlog::info("[ActivePrintMediaManager] current print '{}' moved to '{}' - reloading "
                     "thumbnail from destination",
                     metadata_filename, item_path);
        thumbnail_retry_count_ = 0;
        cancel_thumbnail_retry();
        load_thumbnail_for_file(item_path);
        return;
    }

    if (!item_matches && !source_matches) {
        return;
    }
    spdlog::info("[ActivePrintMediaManager] filelist change ({}) matches current print '{}'",
                 action, metadata_filename);
    retrigger_thumbnail_load("filelist_changed");
}

void ActivePrintMediaManager::retrigger_thumbnail_load(const char* reason) {
    // Main thread (marshalled via token.defer).
    if (thumbnail_origin_ == ThumbnailOrigin::Fetched || last_effective_filename_.empty()) {
        return;
    }
    spdlog::info("[ActivePrintMediaManager] {} - reloading thumbnail for '{}'", reason,
                 last_effective_filename_);
    thumbnail_retry_count_ = 0;
    cancel_thumbnail_retry();
    load_thumbnail_for_file(last_effective_filename_);
}

void ActivePrintMediaManager::release_identity() {
    printer_state_.print_state().clear_print_identity_override();
    last_effective_filename_.clear();
    last_loaded_thumbnail_filename_.clear();
    cancel_thumbnail_retry();
    thumbnail_retry_count_ = 0;
    thumbnail_origin_ = ThumbnailOrigin::None;
    spdlog::debug("[ActivePrintMediaManager] Released print identity");
}

} // namespace helix
