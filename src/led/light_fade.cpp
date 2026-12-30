// SPDX-License-Identifier: GPL-3.0-or-later

#include "led/light_fade.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <utility>
#include <vector>

namespace helix::led {

LightFade::LightFade(Ports ports) : ports_(std::move(ports)) {}

void LightFade::start(const std::string& id, bool on, Light light) {
    Fade fade;
    const auto it = fades_.find(id);
    fade.from = it != fades_.end() ? it->second.level : (on ? 0.0 : 1.0);
    fade.level = fade.from;
    fade.on = on;
    fade.light = std::move(light);
    fade.start_ms = ports_.now_ms();
    fade.gen = ++next_gen_;
    spdlog::debug("[LightFade] {} fades {} from {:.2f}", id, on ? "on" : "off", fade.from);
    fades_[id] = std::move(fade);
}

void LightFade::tick() {
    std::vector<std::string> ids;
    for (const auto& entry : fades_) {
        ids.push_back(entry.first);
    }
    for (const auto& id : ids) {
        const auto it = fades_.find(id);
        if (it == fades_.end()) {
            continue;
        }
        Fade& fade = it->second;
        const bool overwritten = fade.light.overwritten();
        // An answered final command is released a tick later, behind the status
        // frames that were already on their way.
        if (overwritten || fade.answered) {
            auto released = std::move(fade.light.released);
            fades_.erase(it);
            if (!overwritten) {
                released();
            }
            continue;
        }
        if (fade.finishing) {
            continue;
        }
        const unsigned gen = fade.gen;
        const auto current = [this, id, gen]() -> Fade* {
            const auto found = fades_.find(id);
            return found != fades_.end() && found->second.gen == gen ? &found->second : nullptr;
        };
        const uint32_t elapsed = ports_.now_ms() - fade.start_ms;
        const double target = fade.on ? 1.0 : 0.0;
        if (elapsed >= kDurationMs || ports_.busy()) {
            fade.finishing = true;
            fade.level = target;
            // A copy: the command may be answered, or the fade replaced, before it returns.
            const auto finish = fade.light.finish;
            finish([current]() {
                if (Fade* f = current()) {
                    f->answered = true;
                }
            });
        } else if (!fade.unanswered) {
            fade.unanswered = true;
            fade.level = fade.from + (target - fade.from) * elapsed / kDurationMs;
            const auto step = fade.light.step;
            step(fade.level, [current]() {
                if (Fade* f = current()) {
                    f->unanswered = false;
                }
            });
        }
    }
}

bool LightFade::heading(const std::string& id, bool on) const {
    const auto it = fades_.find(id);
    return it != fades_.end() && it->second.on == on && !it->second.light.overwritten();
}

void LightFade::drop(const std::string& id) {
    fades_.erase(id);
}

void LightFade::clear() {
    fades_.clear();
}

} // namespace helix::led
