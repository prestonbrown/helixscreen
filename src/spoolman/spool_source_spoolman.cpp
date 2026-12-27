// SPDX-License-Identifier: GPL-3.0-or-later
#include "spool_source_spoolman.h"

#include "app_globals.h"
#include "i_moonraker_api.h"
#include "spool_recolor.h"
#include "spoolman_manager.h"
#include "spoolman_slot_saver.h"

#include <spdlog/spdlog.h>

#include "hv/json.hpp"

namespace helix {

const SpoolSourceCaps& SpoolmanSpoolSource::caps() const {
    static constexpr SpoolSourceCaps kCaps = full_spool_source_caps();
    return kCaps;
}

IMoonrakerAPI* SpoolmanSpoolSource::api() const {
    return api_ != nullptr ? api_ : get_moonraker_api();
}

void SpoolmanSpoolSource::list(ListDone ok, Fail fail) {
    IMoonrakerAPI* a = api();
    if (a == nullptr) {
        fail("API not available");
        return;
    }
    a->spoolman().get_spoolman_spools(
        [ok, fail](const std::vector<SpoolInfo>& spools) {
            IMoonrakerAPI* inner = get_moonraker_api();
            if (inner == nullptr) {
                spdlog::warn("[SpoolSource] API unavailable for the active spool");
                ok({spools, -1});
                return;
            }
            inner->spoolman().get_spoolman_status(
                [ok, spools](bool /*connected*/, int active_id) { ok({spools, active_id}); },
                [ok, spools](const MoonrakerError& err) {
                    spdlog::warn("[SpoolSource] Failed to get active spool: {}", err.message);
                    ok({spools, -1});
                });
        },
        [fail](const MoonrakerError& err) { fail(err.message); });
}

void SpoolmanSpoolSource::currency(std::function<void(const std::string&)> ok) {
    IMoonrakerAPI* a = api();
    if (a == nullptr) {
        return;
    }
    a->spoolman().get_spoolman_currency([ok](const std::string& currency) { ok(currency); },
                                        [](const MoonrakerError& err) {
                                            spdlog::debug("[SpoolSource] No Spoolman currency: {}",
                                                          err.message);
                                        });
}

void SpoolmanSpoolSource::edit(const SpoolInfo& original, const SpoolInfo& edited, Done ok,
                               Fail fail) {
    IMoonrakerAPI* a = api();
    if (a == nullptr) {
        fail("API not available");
        return;
    }
    nlohmann::json spool_patch;
    nlohmann::json filament_patch;
    SpoolmanSlotSaver::build_spool_patches(original, edited, spool_patch, filament_patch);

    const int spool_id = edited.id;
    const auto saved = [spool_id, ok]() {
        SpoolmanManager::invalidate_identity(spool_id);
        ok();
    };
    const auto on_error = [fail](const MoonrakerError& err) { fail(err.message); };
    if (!filament_patch.empty()) {
        spoolman::recolor_spool(a->spoolman(), spool_id, spool_patch, filament_patch, saved,
                                on_error);
    } else if (!spool_patch.empty()) {
        a->spoolman().update_spoolman_spool(spool_id, spool_patch, saved, on_error);
    } else {
        ok();
    }
}

void SpoolmanSpoolSource::archive(int spool_id, Done ok, Fail fail) {
    IMoonrakerAPI* a = api();
    if (a == nullptr) {
        fail("API not available");
        return;
    }
    nlohmann::json body;
    body["archived"] = true;
    a->spoolman().update_spoolman_spool(
        spool_id, body, [ok]() { ok(); }, [fail](const MoonrakerError& err) { fail(err.message); });
}

void SpoolmanSpoolSource::remove(int spool_id, Done ok, Fail fail) {
    IMoonrakerAPI* a = api();
    if (a == nullptr) {
        fail("API not available");
        return;
    }
    a->spoolman().delete_spoolman_spool(
        spool_id, [ok]() { ok(); }, [fail](const MoonrakerError& err) { fail(err.message); });
}

} // namespace helix
