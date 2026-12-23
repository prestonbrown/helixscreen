// SPDX-License-Identifier: GPL-3.0-or-later

// When the "pull the filament out" prompt speaks after an unload with no lane to retract into. Two
// paths are live at once, the toolhead sensor and the backend's completion, and the first to fire
// silences the other. The sensor arm stays dead when the sensor is absent or already clear at arm
// time: an observer armed then would fire before the retract had moved anything.

#include "ui_manual_pull_prompt.h"

#include "../lvgl_test_fixture.h"
#include "../ui_test_utils.h"
#include "core/update_queue.h"
#include "filament_sensor_manager.h"

#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::FilamentSensorManager;

namespace {

/// Substring of the prompt copy. Matching on a fragment rather than the whole
/// string keeps this from failing on a wording tweak while still proving it is
/// THIS notification and not some unrelated toast the fixture produced.
constexpr const char* kPromptFragment = "clear of the toolhead";

class ManualPullFixture : public LVGLTestFixture {
  public:
    ManualPullFixture() {
        FilamentSensorManager::instance().init_subjects();
        // The manager publishes its first reading through the queue. Land it now,
        // or the first drain inside a case overwrites the value the case set.
        helix::ui::UpdateQueue::instance().drain();
        toolhead_ = FilamentSensorManager::instance().get_toolhead_detected_subject();
        REQUIRE(toolhead_ != nullptr);
        // The info hook sees the prompt whether it reaches the toast stack or the
        // pre-init startup queue — same idiom the WiFi warning tests use via
        // set_test_notification_warning_hook().
        helix::ui::set_test_notification_info_hook([this](const std::string& msg) {
            if (msg.find(kPromptFragment) != std::string::npos) {
                ++prompts_;
            }
        });
    }

    ~ManualPullFixture() override {
        helix::ui::set_test_notification_info_hook(nullptr);
        helix::ui::disarm_manual_pull_prompt();
        helix::ui::UpdateQueue::instance().drain();
    }

    /// Drive the sensor the way FilamentSensorManager::refresh_role_subjects()
    /// does, then let the deferred observer body run.
    void set_toolhead(int value) {
        lv_subject_set_int(toolhead_, value);
        helix::ui::UpdateQueue::instance().drain();
    }

    int prompts_fired() const {
        return prompts_;
    }

  private:
    lv_subject_t* toolhead_ = nullptr;
    int prompts_ = 0;
};

} // namespace

TEST_CASE_METHOD(ManualPullFixture, "Manual pull: the toolhead sensor going clear prompts once",
                 "[manual_pull][bypass]") {
    set_toolhead(1); // filament at the toolhead, as it is when an unload starts
    helix::ui::arm_manual_pull_prompt();
    CHECK(prompts_fired() == 0); // arming alone must say nothing

    set_toolhead(0); // the retract pulls it above the sensor
    CHECK(prompts_fired() == 1);
    helix::ui::manual_pull_unload_finished(); // the sensor won: completion adds nothing
    CHECK(prompts_fired() == 1);

    // Disarmed by firing. A later reload/unload cycle on a prompt nobody armed
    // must stay silent — this is what stops one bypass unload from prompting on
    // every subsequent lane unload for the rest of the session.
    set_toolhead(1);
    set_toolhead(0);
    CHECK(prompts_fired() == 1);
}
