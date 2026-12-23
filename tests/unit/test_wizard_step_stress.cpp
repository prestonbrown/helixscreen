// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Drives ui_wizard_navigate_to_step() through every step, forward and back, to surface
// heap corruption in the step transitions.
//
// Run under AddressSanitizer for actionable UAF reports:
//   make test SANITIZE=address
//   ASAN_OPTIONS=detect_leaks=0:abort_on_error=1:fast_unwind_on_malloc=0 \
//       ./build/bin/helix-tests "[stress][wizard]"
//
// Default iteration count is moderate; override with WIZARD_STRESS_ITERATIONS
// in the environment for longer soak runs.
//
// The test is tagged [.ui_integration] (hidden by default) because it needs
// the XML component tree on disk. Run explicitly via the [stress] tag.

#include "ui_wizard.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/scoped_runtime_config.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "wizard_step.h"

#include <spdlog/spdlog.h>

#include <cstdlib>
#include <memory>
#include <string>

#include "../catch_amalgamated.hpp"

namespace {

int env_iterations(int default_count) {
    if (const char* v = std::getenv("WIZARD_STRESS_ITERATIONS")) {
        try {
            int n = std::stoi(v);
            if (n > 0)
                return n;
        } catch (...) {
        }
    }
    return default_count;
}

class WizardStressFixture : public LVGLUITestFixture {
  public:
    WizardStressFixture() {
        // Step 2 (WiFi) calls get_wifi_manager(), whose backend selection is
        // should_mock_wifi(). Without test_mode the platform probe on a Linux
        // host picks a real backend (wpa_supplicant/NetworkManager), which
        // start_async() hands a worker thread to the process-lifetime
        // singleton. Real hardware is not what this stress case exercises —
        // it drives step transitions — and the worker has no join site inside
        // the case, so the isolation listener counts it as a leaked
        // hv::EventLoopThread (prestonbrown/helixscreen#1531). The mock keeps
        // the case hermetic; production lifecycle (backend joined when the
        // manager is destroyed) is unchanged.
        scoped_config_ = std::make_unique<ScopedRuntimeConfig>();
        get_runtime_config()->test_mode = true;
        get_runtime_config()->use_real_wifi = false;

        wizard_ = ui_wizard_create(test_screen());
        if (!wizard_) {
            spdlog::error("[WizardStressFixture] ui_wizard_create returned null");
            return;
        }
        // Without the XML component tree on disk this test can't drive the
        // real navigation paths. Skip rather than spuriously pass.
        ready_ = (lv_obj_find_by_name(wizard_, "wizard_content") != nullptr);
    }

    ~WizardStressFixture() {
        wizard_ = nullptr;
    }

    void require_ready() {
        if (!ready_)
            SKIP("Wizard XML components not available");
    }

    /// The wizard's internal step index, published by ui_wizard_navigate_to_step().
    /// This is the only external evidence that a navigation actually landed;
    /// the wizard_content container itself outlives every step, so its mere
    /// presence proves nothing.
    int current_step() const {
        lv_subject_t* s = lv_xml_get_subject(nullptr, "current_step");
        REQUIRE(s != nullptr);
        return lv_subject_get_int(s);
    }

    /// Children currently parented under the step container. Steady-state
    /// after a settled navigation; a climbing value means a rebuild leaked.
    uint32_t content_child_count() const {
        lv_obj_t* content = lv_obj_find_by_name(wizard_, "wizard_content");
        REQUIRE(content != nullptr);
        return lv_obj_get_child_count(content);
    }

    /// Navigate and assert the wizard reports the step we asked for.
    void navigate_and_verify(helix::wizard::StepId step, int settle_ms) {
        ui_wizard_navigate_to_step(step);
        process_lvgl(settle_ms);
        INFO("requested step " << static_cast<int>(step));
        REQUIRE(current_step() == static_cast<int>(step));
    }

    lv_obj_t* wizard_ = nullptr;
    bool ready_ = false;
    /// Restores the process-global RuntimeConfig (test_mode/use_real_wifi set
    /// in the ctor) whatever way the case exits.
    std::unique_ptr<ScopedRuntimeConfig> scoped_config_;
};

} // namespace

TEST_CASE_METHOD(WizardStressFixture, "Wizard stress: full sweep 1..N",
                 "[wizard][stress][.ui_integration]") {
    require_ready();

    // Step 0 (TouchCalibration) is left out: navigate_to_step forwards past it when it is
    // skipped, so it is the one id that may not land where asked.
    const int last_valid = helix::wizard::STEP_COUNT - 1;
    REQUIRE(last_valid >= 3); // Wifi + Connection at minimum, or the sweep is meaningless
    spdlog::info("[wizard-stress] sweep range: 1..{}", last_valid);

    // Settle on the sweep's start point and take the steady-state baseline.
    navigate_and_verify(static_cast<helix::wizard::StepId>(1), 120);
    const uint32_t baseline_children = content_child_count();

    const int iterations = env_iterations(20);
    for (int i = 0; i < iterations; ++i) {
        for (int s = 1; s <= last_valid; ++s) {
            navigate_and_verify(static_cast<helix::wizard::StepId>(s), 60);
        }
        for (int s = last_valid; s >= 1; --s) {
            navigate_and_verify(static_cast<helix::wizard::StepId>(s), 60);
        }
        // Ends where it started, fully settled - same child count as before.
        INFO("sweep " << i);
        REQUIRE(content_child_count() == baseline_children);
    }
}
