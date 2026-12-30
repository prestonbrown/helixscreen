// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>

namespace helix::led {

/// Dims lights in and out over half a second when they are switched on or off.
///
/// A light's level runs from 0 (off) to 1 (its remembered look). Each tick() sends at
/// most one command per light, only once the last one is answered, so a slow link takes
/// fewer steps and never longer. The last command is always the caller's own on or off
/// command. While a light is held(), what Klipper reports for it is an in-between level
/// and is not to be read. Main thread only.
class LightFade {
  public:
    static constexpr uint32_t kDurationMs = 500;
    /// Between ticks: seven commands in all.
    static constexpr uint32_t kStepMs = kDurationMs / 7 + 1;

    struct Ports {
        std::function<uint32_t()> now_ms;
        /// A job holds the machine, Klipper is busy or it takes no G-code: no steps.
        std::function<bool()> busy;
    };

    /// Called once a command is answered, whatever the answer.
    using Done = std::function<void()>;

    /// One light and how to reach it.
    struct Light {
        std::function<void(double level, Done answered)> step;
        std::function<void(Done answered)> finish; ///< the plain on or off command
        /// Something else has written the light since the fade began, so it wins.
        std::function<bool()> overwritten;
        std::function<void()> released; ///< the light is no longer held()
    };

    explicit LightFade(Ports ports);

    /// Fade @p id on or off, from the level it has now if it is already fading, else from
    /// the other end. Replaces any fade of @p id.
    void start(const std::string& id, bool on, Light light);

    void tick();

    /// Whether a fade of @p id is heading to @p on.
    [[nodiscard]] bool heading(const std::string& id, bool on) const;
    [[nodiscard]] bool fading(const std::string& id) const {
        return fades_.count(id) != 0;
    }
    /// Whether any light is held, so tick() still has work.
    [[nodiscard]] bool active() const {
        return !fades_.empty();
    }

    /// Forget @p id, or every light, sending nothing.
    void drop(const std::string& id);
    void clear();

  private:
    struct Fade {
        Light light;
        double from = 0.0;
        double level = 0.0;
        bool on = false;
        bool unanswered = false;
        bool finishing = false;
        bool answered = false; ///< the final command's answer is in
        uint32_t start_ms = 0;
        unsigned gen = 0; ///< an answer for a replaced fade is ignored
    };

    Ports ports_;
    std::map<std::string, Fade> fades_;
    unsigned next_gen_ = 0;
};

} // namespace helix::led
