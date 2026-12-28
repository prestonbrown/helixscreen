// SPDX-License-Identifier: GPL-3.0-or-later
#include "wizard_step_logic.h"

#include "config.h"
#include "wizard_step.h" // helix::wizard::StepId

#include <spdlog/spdlog.h>

#include <atomic>
#include <cmath>
#include <optional>
#include <string>

namespace helix {

namespace {
/// Set once the printer-identify step applies a preset; never cleared in
/// production. Process-local on purpose — it is exactly the "this wizard run
/// is still going" signal that a persisted flag cannot express.
std::atomic<bool> g_preset_applied_this_session{false};
} // namespace

bool wizard_preset_is_authoritative(bool preset_marker, bool provisional, bool wizard_completed,
                                    bool applied_this_session) {
    if (!preset_marker) {
        return false;
    }
    if (wizard_completed) {
        // The run that wrote it finished; the marker is settled.
        return true;
    }
    if (!provisional) {
        // Seeded before the wizard ran (install-time detection) — the fast path.
        return true;
    }
    // Written by an unfinished wizard: honor it only while that run is live.
    return applied_this_session;
}

void wizard_mark_preset_applied_this_session() {
    g_preset_applied_this_session.store(true, std::memory_order_relaxed);
}

bool wizard_preset_applied_this_session() {
    return g_preset_applied_this_session.load(std::memory_order_relaxed);
}

void wizard_reset_preset_session_state() {
    g_preset_applied_this_session.store(false, std::memory_order_relaxed);
}

bool wizard_hardware_snapshot_is_deferred(bool discovery_succeeded, bool snapshot_has_entries) {
    if (discovery_succeeded) {
        // The pickers had real lists; whatever the user chose (including
        // nothing) is a deliberate answer and the snapshot is final.
        return false;
    }
    // Klipper never answered. A preset still supplies real names, so only an
    // empty result is a debt to settle on a later boot.
    return !snapshot_has_entries;
}

bool wizard_apply_hardware_snapshot_decision(Config* config, bool discovery_succeeded,
                                             bool snapshot_has_entries) {
    if (!config) {
        return false;
    }
    // df(): per-printer, alongside `preset` and kWizardPresetProvisional. A
    // root-level flag would let a second printer inherit or clear the first
    // one's debt, the leak #1162 closed for the preset marker.
    const std::string key = config->df() + kWizardHardwareSetupDeferred;

    if (wizard_hardware_snapshot_is_deferred(discovery_succeeded, snapshot_has_entries)) {
        config->set<bool>(key, true);
        spdlog::warn("[Wizard] Finished without Klipper — deferring the hardware inventory "
                     "snapshot until discovery succeeds");
        return true;
    }
    if (config->get<bool>(key, false)) {
        config->set<bool>(key, false);
        spdlog::info("[Wizard] Hardware recorded from a run that reached Klipper — deferred "
                     "setup settled");
    }
    return false;
}

bool wizard_hardware_setup_deferred(Config* config) {
    if (!config) {
        return false;
    }
    return config->get<bool>(config->df() + kWizardHardwareSetupDeferred, false);
}

bool wizard_clear_hardware_setup_deferred(Config* config) {
    if (!wizard_hardware_setup_deferred(config)) {
        return false;
    }
    config->set<bool>(config->df() + kWizardHardwareSetupDeferred, false);
    return true;
}

ConnectionMove wizard_connection_move(bool nothing_to_ask, bool hardware_known, bool local,
                                      ConnectionState state, uint32_t waited_ms) {
    if (!nothing_to_ask) {
        return ConnectionMove::Show;
    }
    const bool connected = state == ConnectionState::CONNECTED;
    if (connected && hardware_known) {
        return ConnectionMove::Skip;
    }
    // A remote address may be the thing that is wrong, and FAILED means the client gave up.
    if (!(local || connected) || state == ConnectionState::FAILED ||
        waited_ms >= kWizardConnectionWaitMs) {
        return ConnectionMove::Show;
    }
    return ConnectionMove::Wait;
}

WizardPresetPlan wizard_preset_plan(bool has_preset, int printer_count) {
    WizardPresetPlan plan;
    // A complete preset configures the hardware for any printer it applies to,
    // so the hardware-pick steps are redundant regardless of printer order.
    plan.skip_hardware = has_preset;
    // The first-run fast path additionally skips the summary and shows the
    // one-time telemetry opt-in — gated to the initial printer so telemetry
    // never re-prompts when adding subsequent printers.
    plan.first_run = has_preset && printer_count <= 1;
    return plan;
}

// Id-based pure navigation over the step registry.

namespace {

// Index of `current` in the vector (matched by id), or -1 if absent — treated
// as "before the first entry" by the navigation helpers.
int index_of(wizard::StepId current, const std::vector<StepSkip>& steps) {
    for (size_t i = 0; i < steps.size(); ++i) {
        if (steps[i].id == current) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

} // namespace

int wizard_visible_count(const std::vector<StepSkip>& steps) {
    int count = 0;
    for (const auto& s : steps) {
        if (!s.skipped) {
            count++;
        }
    }
    return count;
}

bool wizard_total_is_settled(wizard::StepId current, const std::vector<StepSkip>& steps,
                             bool has_preset, bool discovery_succeeded) {
    if (has_preset) {
        // The preset plan already collapsed everything it will collapse;
        // the denominator is stable from the first step.
        return true;
    }
    const int idx = index_of(current, steps);
    if (idx < 0) {
        return false;
    }
    // Steps after Connection run with a live, fully discovered printer, so the
    // skip vector can no longer change under them - but only once discovery
    // actually reported hardware. A step past Connection with discovery still
    // unresolved (an escape hatch let Next through early) is exactly as
    // provisional as a step before it.
    return idx > index_of(wizard::StepId::Connection, steps) && discovery_succeeded;
}

int wizard_display_number(wizard::StepId current, const std::vector<StepSkip>& steps) {
    int idx = index_of(current, steps);
    int upper = (idx < 0) ? 0 : idx;
    int display = 1; // 1-based
    for (int i = 0; i < upper; ++i) {
        if (!steps[i].skipped) {
            display++;
        }
    }
    return display;
}

std::optional<wizard::StepId> wizard_next(wizard::StepId current,
                                          const std::vector<StepSkip>& steps) {
    int idx = index_of(current, steps); // -1 => before first, start scan at 0
    for (int i = idx + 1; i < static_cast<int>(steps.size()); ++i) {
        if (!steps[i].skipped) {
            return steps[i].id;
        }
    }
    return std::nullopt;
}

std::optional<wizard::StepId> wizard_prev(wizard::StepId current,
                                          const std::vector<StepSkip>& steps) {
    int idx = index_of(current, steps);
    if (idx < 0) {
        idx = static_cast<int>(steps.size()); // not found => scan whole list backward
    }
    for (int i = idx - 1; i >= 0; --i) {
        if (!steps[i].skipped) {
            return steps[i].id;
        }
    }
    return std::nullopt;
}

bool wizard_is_last(wizard::StepId current, const std::vector<StepSkip>& steps) {
    return wizard_next(current, steps) == std::nullopt;
}

std::vector<wizard::StepId> wizard_deferred_hardware_steps(const std::vector<StepSkip>& steps) {
    // Wizard order. PrinterIdentify leads: the model pick drives the preset that
    // the pickers behind it are collapsed by, so re-running the hardware steps
    // without it would ask about hardware while leaving the printer unidentified.
    static constexpr wizard::StepId kCandidates[] = {
        wizard::StepId::PrinterIdentify, wizard::StepId::HeaterSelect,
        wizard::StepId::FanSelect,       wizard::StepId::AmsIdentify,
        wizard::StepId::LedSelect,       wizard::StepId::FilamentSensor,
    };

    std::vector<wizard::StepId> out;
    for (wizard::StepId id : kCandidates) {
        for (const auto& s : steps) {
            if (s.id == id) {
                if (!s.skipped) {
                    out.push_back(id);
                }
                break;
            }
        }
    }
    return out;
}

bool wizard_ui_scale_needs_restart(double running_scale, double pending_scale,
                                   bool can_self_restart) {
    return can_self_restart && std::abs(pending_scale - running_scale) > 1e-6;
}

std::optional<wizard::StepId> wizard_resume_step(int stored, bool wizard_required) {
    if (!wizard_required || stored < 0 || stored >= wizard::STEP_COUNT) {
        return std::nullopt;
    }
    return static_cast<wizard::StepId>(stored);
}

std::optional<wizard::StepId> wizard_take_resume_step(Config* config, bool wizard_required) {
    if (!config || !config->exists(kWizardResumeStep)) {
        return std::nullopt;
    }
    const int stored = config->get<int>(kWizardResumeStep, -1);
    if (stored != -1) {
        config->set<int>(kWizardResumeStep, -1);
        config->save();
    }
    return wizard_resume_step(stored, wizard_required);
}

bool wizard_store_resume_step(Config* config, wizard::StepId step) {
    if (!config) {
        return false;
    }
    config->set<int>(kWizardResumeStep, static_cast<int>(step));
    return config->save();
}

int wizard_initial_step(int cli_step, std::optional<wizard::StepId> resume) {
    if (cli_step >= 0) {
        return cli_step;
    }
    return resume ? static_cast<int>(*resume) : 0;
}

} // namespace helix
