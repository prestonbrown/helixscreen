// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file test_ams_runout_surface.cpp
 * @brief Who gets to tell the user about a filament runout (#1250).
 *
 * 1. `AmsState`'s `ams_filament_runout` indicator needs a transition witnessed during a job:
 *    `AmsSystemInfo::filament_runout` is a sticky latch on the CFS (`box.filament_useup`).
 *
 * 2. `RuntimeConfig::should_show_runout_modal()`. It answers "does this backend
 *    raise its own runout fault?", not "is this a hub AMS?", so a hub backend
 *    with no error hook is never silenced with nothing put in its place.
 */

#include "../lvgl_test_fixture.h"
#include "ams_backend_ace.h"
#include "ams_backend_ad5x_ifs.h"
#include "ams_backend_afc.h"
#include "ams_backend_cfs.h"
#include "ams_backend_happy_hare.h"
#include "ams_backend_mock.h"
#include "ams_backend_qidi.h"
#include "ams_state.h"
#include "ams_types.h"
#include "app_globals.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "runtime_config.h"

#include <memory>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::printer;

namespace {

/// The traits of the real backend @p type names, for the types this file stands in for.
BackendTraits real_traits_for(AmsType type) {
    switch (type) {
    case AmsType::HAPPY_HARE:
        return AmsBackendHappyHare::kTraits;
    case AmsType::AFC:
        return AmsBackendAfc::kTraits;
    case AmsType::AD5X_IFS:
        return AmsBackendAd5xIfs::kTraits;
    case AmsType::CFS:
        return printer::AmsBackendCfs::kTraits;
    case AmsType::ACE:
        return AmsBackendAce::kTraits;
    case AmsType::QIDI_BOX:
        return AmsBackendQidi::kTraits;
    default:
        return {};
    }
}

/// A mock backend whose reported AmsType, runout flag and bypass state are
/// directly settable, and whose traits are those of the real backend of that type.
/// Everything else is AmsBackendMock's normal behavior.
class RunoutProbeBackend : public AmsBackendMock {
  public:
    explicit RunoutProbeBackend(AmsType type)
        : AmsBackendMock(4), type_(type), traits_(real_traits_for(type)) {}

    [[nodiscard]] BackendTraits traits() const override {
        return traits_;
    }

    AmsType get_type() const override {
        return type_;
    }

    AmsSystemInfo get_system_info() const override {
        AmsSystemInfo info = AmsBackendMock::get_system_info();
        info.type = type_;
        info.filament_runout = runout_;
        if (bypass_) {
            info.current_slot = -2;
        }
        return info;
    }

    /// Reported alongside the sentinel above, because a real backend answers
    /// both from the same state. Overriding only get_system_info() left the
    /// double claiming bypass through the getter while is_bypass_active() —
    /// which reads the backend's own internal slot, not this override — still
    /// said no. AmsState asks the predicate, so the double has to answer it.
    [[nodiscard]] bool is_bypass_active() const override {
        return bypass_ || AmsBackendMock::is_bypass_active();
    }

    void set_runout(bool v) {
        runout_ = v;
    }
    void set_bypass(bool v) {
        bypass_ = v;
    }

  private:
    AmsType type_;
    BackendTraits traits_;
    bool runout_ = false;
    bool bypass_ = false;
};

void set_print_state(PrintJobState s) {
    lv_subject_set_int(get_printer_state().print_state().get_print_state_enum_subject(),
                       static_cast<int>(s));
}

/// Install a probe backend and return it. AmsState::set_backend() resets the
/// runout edge state, so every test starts from an unseeded indicator.
RunoutProbeBackend* install(AmsType type) {
    auto backend = std::make_unique<RunoutProbeBackend>(type);
    auto* raw = backend.get();
    AmsState::instance().set_backend(std::move(backend));
    return raw;
}

int indicator() {
    return lv_subject_get_int(AmsState::instance().get_filament_runout_subject());
}

} // namespace

// 1. ams_filament_runout: an edge, not a level. PrinterState's subjects come first in each case:
// AmsState observes print_state_enum.

TEST_CASE_METHOD(LVGLTestFixture, "A runout latch already high or raised while idle never lights",
                 "[1250][runout-surface][ams]") {
    auto& ams = AmsState::instance();
    get_printer_state().init_subjects(false);
    ams.init_subjects(false);
    auto to = [&](PrintJobState state) {
        set_print_state(state);
        ams.sync_from_backend();
    };

    // A K2 Plus holds filament_useup at 1 in standby; the first sample is not an edge.
    auto* backend = install(AmsType::CFS);
    backend->set_runout(true);
    to(PrintJobState::STANDBY);
    for (auto state : {PrintJobState::PAUSED, PrintJobState::PRINTING, PrintJobState::PAUSED}) {
        to(state);
        CHECK(indicator() == 0);
    }

    // Pulled by hand on an idle machine; pausing later does not make it a runout.
    backend = install(AmsType::CFS);
    to(PrintJobState::STANDBY);
    backend->set_runout(true);
    to(PrintJobState::STANDBY);
    CHECK(indicator() == 0);
    to(PrintJobState::PAUSED);
    CHECK(indicator() == 0);

    ams.set_backend(nullptr);
}

TEST_CASE_METHOD(LVGLTestFixture, "A runout during a job or a pause lights until the resume",
                 "[1250][runout-surface][ams]") {
    auto& ams = AmsState::instance();
    get_printer_state().init_subjects(false);
    ams.init_subjects(false);
    auto to = [&](PrintJobState state) {
        set_print_state(state);
        ams.sync_from_backend();
    };

    auto* backend = install(AmsType::CFS);
    to(PrintJobState::PRINTING);
    backend->set_runout(true);
    to(PrintJobState::PRINTING);
    CHECK(indicator() == 0); // armed, not paused yet
    to(PrintJobState::PAUSED);
    CHECK(indicator() == 1);
    to(PrintJobState::PRINTING);
    CHECK(indicator() == 0);
    // The latch is still high, and cannot bring it back.
    to(PrintJobState::PAUSED);
    CHECK(indicator() == 0);

    // AD5X IFS only ever raises while the job is already paused.
    backend = install(AmsType::AD5X_IFS);
    to(PrintJobState::PAUSED);
    backend->set_runout(true);
    to(PrintJobState::PAUSED);
    CHECK(indicator() == 1);
    backend->set_runout(false);
    to(PrintJobState::PAUSED);
    CHECK(indicator() == 0);

    ams.set_backend(nullptr);
}

// 2. RuntimeConfig::should_show_runout_modal()

TEST_CASE_METHOD(LVGLTestFixture, "Generic runout modal defers only to backends that speak",
                 "[1250][runout-surface][runtime-config]") {
    auto& ams = AmsState::instance();
    get_printer_state().init_subjects(false);
    ams.init_subjects(false);
    auto* cfg = get_runtime_config();

    SECTION("no AMS at all — the generic modal is the only surface there is") {
        ams.set_backend(nullptr);
        CHECK(cfg->should_show_runout_modal());
    }

    SECTION("tool changer — one spool per extruder, no hub to swap from") {
        install(AmsType::TOOL_CHANGER);
        ams.sync_from_backend();
        CHECK(cfg->should_show_runout_modal());
    }

    SECTION("backends that raise their own runout fault suppress the generic one") {
        // Two dialogs for one runout is worse than one, and the backend's
        // carries hardware-derived recovery actions.
        for (AmsType type : {AmsType::CFS, AmsType::AD5X_IFS, AmsType::AFC, AmsType::HAPPY_HARE}) {
            CAPTURE(static_cast<int>(type));
            install(type);
            ams.sync_from_backend();
            CHECK_FALSE(cfg->should_show_runout_modal());
        }
    }

    SECTION("hub backends with no error hook keep the generic modal") {
        // THE #1250 NARROWING. The old blanket hub-topology test suppressed
        // these too, leaving the user with no runout notification whatsoever.
        for (AmsType type : {AmsType::ACE, AmsType::QIDI_BOX}) {
            CAPTURE(static_cast<int>(type));
            install(type);
            ams.sync_from_backend();
            CHECK(cfg->should_show_runout_modal());
        }
    }

    SECTION("bypass active — the external spool's own sensor is what matters") {
        auto* backend = install(AmsType::CFS);
        backend->set_bypass(true);
        ams.sync_from_backend();
        CHECK(cfg->should_show_runout_modal());
    }

    ams.set_backend(nullptr);
}
