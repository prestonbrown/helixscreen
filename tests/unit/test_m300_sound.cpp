// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/printer_state_test_access.h"
#include "../test_helpers/sound_manager_test_access.h"
#include "core/update_queue.h"
#include "m300_sound_backend.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "pwm_sound_backend.h"
#include "sound_backend.h"
#include "sound_manager.h"
#include "test_fixtures.h"

#include <spdlog/spdlog.h>

#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

// Which signals install the M300 (Klipper gcode beeper) backend, at the
// PrinterState::set_hardware() wiring. It is the whole sound path of a buzzer-only machine. A macro
// alone counts: Z-Mod's AD5X implements M300 as a shell-command macro with no output_pin.

using namespace helix;
using namespace helix::ui;
using helix::PrinterDiscovery;

namespace {

/// Return SoundManager to its pre-test state on every exit path. It is a
/// process-global singleton, so a backend left installed here leaks a live
/// sequencer thread into every later test in the shard and makes their
/// "no backend" assertions lie. Reset BEFORE clearing the client, the same
/// ordering Application::shutdown uses — the M300 drop path joins the
/// sequencer thread while the captured client is still valid.
struct SoundManagerClean {
    ~SoundManagerClean() {
        auto& sm = SoundManager::instance();
        SoundManagerTestAccess::reset(sm);
        sm.set_moonraker_client(nullptr);
    }
};

lv_subject_t* speaker_subject() {
    return lv_xml_get_subject(NULL, "printer_has_speaker");
}

/// Minimal host-audio stand-in (an SDL/ALSA/jz analogue): owns no sysfs PWM
/// channel, so the M300 gate must never displace it.
class StubHostBackend : public SoundBackend {
  public:
    void set_tone(float /* freq_hz */, float /* amplitude */, float /* duty_cycle */) override {}
    void silence() override {}
};

/// A PWMSoundBackend that never touched real sysfs: uninitialized (no channel
/// to release), but it reports the capability the gate asks about.
std::shared_ptr<PWMSoundBackend> make_pwm_backend() {
    auto pwm = std::make_shared<PWMSoundBackend>("/nonexistent-sysfs-ad5m-gate", 0, 6);
    REQUIRE(pwm->owns_sysfs_pwm_channel()); // setup: this backend is displacable
    return pwm;
}

/// A SoundManager with the fixture's client, over subjects registered in XML scope so
/// speaker_subject() resolves to them.
class M300Fixture : public MoonrakerTestFixture {
  public:
    M300Fixture() {
        PrinterStateTestAccess::reset(state());
        state().init_subjects(true);
        sm.set_moonraker_client(&client());
    }

    void detect(const PrinterDiscovery& hw) {
        state().set_hardware(hw);
        UpdateQueue::instance().drain();
    }

    static PrinterDiscovery printer(const nlohmann::json& objects) {
        PrinterDiscovery hw;
        hw.parse_objects(objects);
        return hw;
    }

    SoundManagerClean clean;
    SoundManager& sm = SoundManager::instance();
};

} // namespace

TEST_CASE_METHOD(M300Fixture, "M300 backend install signals", "[sound][m300][capabilities]") {
    struct Row {
        const char* name;
        std::vector<const char*> objects;
        OverrideState override_state;
        bool client;
        bool speaker;
        bool backend;
    };
    const Row rows[] = {
        {"output_pin beeper", {"output_pin beeper"}, OverrideState::AUTO, true, true, true},
        {"gcode_macro M300", {"gcode_macro M300"}, OverrideState::AUTO, true, true, true},
        {"another macro", {"gcode_macro M356"}, OverrideState::AUTO, true, false, false},
        {"forced on, nothing detected", {}, OverrideState::ENABLE, true, true, true},
        {"forced off despite a beeper",
         {"output_pin beeper"},
         OverrideState::DISABLE,
         true,
         false,
         false},
        {"nothing detected", {}, OverrideState::AUTO, true, false, false},
        // The install waits for a client; the capability already shows.
        {"no client", {"output_pin beeper"}, OverrideState::AUTO, false, true, false},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        SoundManagerTestAccess::reset(sm);
        PrinterStateTestAccess::reset(state());
        state().init_subjects(true);
        sm.set_moonraker_client(row.client ? &client() : nullptr);
        PrinterStateTestAccess::set_capability_override(state(), capability::SPEAKER,
                                                        row.override_state);
        nlohmann::json objects = nlohmann::json::array();
        for (const char* o : row.objects) {
            objects.push_back(o);
        }
        detect(printer(objects));

        CHECK(lv_subject_get_int(speaker_subject()) == (row.speaker ? 1 : 0));
        CHECK(sm.has_backend() == row.backend);
    }
}

TEST_CASE_METHOD(M300Fixture, "M300 backend displaces the PWM sysfs backend",
                 "[sound][m300][capabilities]") {
    auto pwm = make_pwm_backend();
    SoundManagerTestAccess::install_backend(sm, pwm);
    const PrinterDiscovery hw = printer({"output_pin beeper"});

    SECTION("a rebuild of the printer's subjects keeps the host backend's speaker capability") {
        SoundManagerTestAccess::finalize(sm);
        REQUIRE(sm.has_backend());
        state().deinit_subjects();
        state().init_subjects(true);
        CHECK(lv_subject_get_int(speaker_subject()) == 1);
    }

    SECTION("PWM keeps the channel without a real signal and a client to send through") {
        // The forced override says "this printer has a speaker", not "klippy answers M300".
        PrinterStateTestAccess::set_capability_override(state(), capability::SPEAKER,
                                                        OverrideState::ENABLE);
        detect(printer(nlohmann::json::array()));
        CHECK(SoundManagerTestAccess::backend(sm).get() == pwm.get());

        sm.set_moonraker_client(nullptr); // a swap that tore PWM down first would leave no sound
        detect(hw);
        CHECK(SoundManagerTestAccess::backend(sm).get() == pwm.get());
    }

    SECTION("a non-PWM backend is never displaced") {
        auto stub = std::make_shared<StubHostBackend>();
        SoundManagerTestAccess::install_backend(sm, stub);
        detect(hw);
        CHECK(SoundManagerTestAccess::backend(sm).get() == stub.get());
    }

    SECTION("real detection swaps in M300, and clearing the client restores a host backend") {
        detect(hw);
        auto active = SoundManagerTestAccess::backend(sm);
        REQUIRE(active != nullptr);
        REQUIRE(active->needs_moonraker_client()); // M300 owns the channel now
        REQUIRE(active.get() != pwm.get());

        // What this environment's eager probe can provide (scoped: released before the drop
        // path runs its own probe, so the two never contend on one audio device).
        bool host_audio_available = false;
        {
            auto probe = SoundManagerTestAccess::create_backend(sm);
            host_audio_available = probe != nullptr;
        }

        // The next printer may lack the M300 handler, so the displaced host backend comes back.
        sm.set_moonraker_client(nullptr);
        active = SoundManagerTestAccess::backend(sm);
        if (host_audio_available) {
            REQUIRE(active != nullptr);
            REQUIRE_FALSE(active->needs_moonraker_client());
        } else {
            REQUIRE(active == nullptr);
        }

        // Detection on a fresh client takes the channel again, from a PWM stand-in.
        sm.shutdown();
        SoundManagerTestAccess::install_backend(sm, make_pwm_backend());
        sm.set_moonraker_client(&client());
        detect(hw);
        REQUIRE(SoundManagerTestAccess::backend(sm)->needs_moonraker_client());
    }
}

TEST_CASE_METHOD(M300Fixture, "M300 drop without host recovery leaves no backend",
                 "[sound][m300][capabilities]") {
    // Application::shutdown clears the client with host_recovery=false, so no audio hardware is
    // opened on the way out. A printer switch keeps the default: local audio is then all there is.
    SoundManagerTestAccess::install_backend(sm, make_pwm_backend());
    detect(printer({"output_pin beeper"}));
    REQUIRE(sm.has_backend());

    sm.set_moonraker_client(nullptr, /*host_recovery=*/false);
    REQUIRE(SoundManagerTestAccess::backend(sm) == nullptr);
}

namespace {

/// An M300 backend recording every gcode it sends, with a printer that is
/// busy while `busy` is set.
struct M300BackendFixture {
    std::vector<std::string> commands;
    bool busy = false;
    M300SoundBackend backend{[this](const std::string& cmd) {
                                 commands.push_back(cmd);
                                 return 0;
                             },
                             [this] { return busy; }};
};

} // namespace

TEST_CASE_METHOD(M300BackendFixture, "M300 backend sends one tone as M300 S<freq> P<min tick>",
                 "[sound][m300]") {
    REQUIRE(backend.min_tick_ms() == 50.0f);
    struct Row {
        float freq;
        float amplitude;
        float duty;
        const char* gcode; ///< nullptr: nothing is sent
    };
    // clang-format off
    const Row rows[] = {
        {440.0f, 1.0f, 0.5f, "M300 S440 P50"},
        {523.25f, 1.0f, 0.5f, "M300 S523 P50"},   // the frequency truncates to an integer
        {50.0f, 1.0f, 0.5f, "M300 S100 P50"},     // clamped to 100..10000
        {15000.0f, 1.0f, 0.5f, "M300 S10000 P50"},
        {100.0f, 1.0f, 0.5f, "M300 S100 P50"},
        {10000.0f, 1.0f, 0.5f, "M300 S10000 P50"},
        {440.0f, 1.0f, 0.1f, "M300 S440 P50"},    // the duty cycle changes nothing
        {440.0f, 0.02f, 0.5f, "M300 S440 P50"},   // just above the amplitude threshold
        {440.0f, 0.01f, 0.5f, nullptr},           // at it: silence, which is a no-op from silent
    };
    // clang-format on
    for (const Row& r : rows) {
        CAPTURE(r.freq, r.amplitude, r.duty);
        commands.clear();
        M300SoundBackend fresh([this](const std::string& cmd) {
            commands.push_back(cmd);
            return 0;
        });
        fresh.set_tone(r.freq, r.amplitude, r.duty);
        if (r.gcode == nullptr) {
            CHECK(commands.empty());
        } else {
            REQUIRE(commands.size() == 1);
            CHECK(commands[0] == r.gcode);
        }
    }
}

TEST_CASE_METHOD(M300BackendFixture, "M300 backend sends a tone or a silence only when it changes",
                 "[sound][m300]") {
    struct Note {
        float freq; ///< 0: silence()
        float amplitude;
    };
    struct Row {
        const char* name;
        std::vector<Note> notes;
        std::vector<std::string> sent;
    };
    const std::vector<std::string> a_stop_a_stop{"M300 S440 P50", "M300 S0 P1", "M300 S440 P50",
                                                 "M300 S0 P1"};
    const Row rows[] = {
        {"one frequency is one tone, whatever its amplitude",
         {{440, 1.0f}, {440, 1.0f}, {440, 0.8f}},
         {"M300 S440 P50"}},
        {"another frequency in between sends the first again",
         {{440, 1.0f}, {880, 1.0f}, {440, 1.0f}},
         {"M300 S440 P50", "M300 S880 P50", "M300 S440 P50"}},
        {"a silence in between sends it again; silences are not repeated",
         {{440, 1.0f}, {0, 0}, {0, 0}, {440, 1.0f}, {0, 0}},
         a_stop_a_stop},
        {"silence from silent", {{0, 0}}, {}},
        {"an amplitude under the threshold is a silence",
         {{440, 1.0f}, {880, 0.005f}, {440, 1.0f}, {880, 0.0f}},
         a_stop_a_stop},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        commands.clear();
        backend.silence();
        commands.clear();
        for (const Note& n : row.notes) {
            n.freq == 0 ? backend.silence() : backend.set_tone(n.freq, n.amplitude, 0.5f);
        }
        CHECK(commands == row.sent);
    }
}

TEST_CASE_METHOD(M300BackendFixture, "M300 backend sends nothing while the printer is busy",
                 "[sound][m300]") {
    backend.set_tone(800.0f, 0.8f, 0.5f);
    REQUIRE(commands.size() == 1);
    busy = true;
    backend.set_tone(1200.0f, 0.8f, 0.5f);
    // An M300 S0 would still wait in Klipper's queue behind the print's moves.
    backend.silence();
    CHECK(commands.size() == 1);

    // The first note after the queue frees plays, rather than being taken for a repeat.
    busy = false;
    backend.set_tone(800.0f, 0.8f, 0.5f);
    REQUIRE(commands.size() == 2);
    CHECK(commands[1].rfind("M300 S800", 0) == 0);
}
