// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "note_event.h"
#include "render_source_slot.h"
#include "sound_synthesis.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>

namespace helix::audio {

/// The synthesis half of a sample-rendering sound backend: four voice slots, an
/// optional render source (tracker PCM) with one shared filter, and the mix down
/// to signed 16-bit samples. A backend owns one and supplies only the sink, so
/// the slot-forwarding and chunk-mixing rules exist once.
///
/// Thread contract: the setters and publish_note() run on the sequencer's
/// thread, render() on the backend's single render thread. clear_render_source()
/// returns only when no render source call is in flight (RenderSourceSlot).
class VoiceMixer {
  public:
    static constexpr int kVoiceCount = 4;

    explicit VoiceMixer(int sample_rate) : sample_rate_(sample_rate) {}

    VoiceMixer(const VoiceMixer&) = delete;
    VoiceMixer& operator=(const VoiceMixer&) = delete;

    [[nodiscard]] static constexpr bool valid_slot(int slot) {
        return slot >= 0 && slot < kVoiceCount;
    }

    /// Restarts @p slot as a plain tone; a filter left by the last published
    /// note does not carry over. Out-of-range slots are ignored.
    void set_voice(int slot, float freq_hz, float amplitude, float duty_cycle) {
        if (valid_slot(slot))
            slots_[slot].retune(freq_hz, amplitude, duty_cycle);
    }

    void set_voice_waveform(int slot, Waveform w) {
        if (valid_slot(slot))
            slots_[slot].edit([w](NoteEvent& ev) { ev.wave = w; }, false);
    }

    void silence_voice(int slot) {
        if (valid_slot(slot))
            slots_[slot].edit([](NoteEvent& ev) { ev.velocity = 0; }, true);
    }

    void silence_all() {
        for (int slot = 0; slot < kVoiceCount; ++slot)
            silence_voice(slot);
    }

    void publish_note(int slot, const NoteEvent& event) {
        if (valid_slot(slot))
            slots_[slot].publish(event);
    }

    void set_render_source(RenderSourceSlot::Source source) {
        render_source_.set(std::move(source));
    }

    void clear_render_source() {
        render_source_.clear();
    }

    /// Filter applied to the render source's output only; voices filter per
    /// slot. An empty @p type disables it. The filter state restarts only when
    /// the type changes.
    void set_filter(const std::string& type, float cutoff) {
        std::lock_guard<std::mutex> lock(filter_mutex_);
        if (type.empty()) {
            filter_type_ = FilterType::NONE;
            return;
        }
        const FilterType ft = filter_type_from_string(type);
        const bool type_changed = ft != filter_type_;
        filter_cutoff_ = cutoff;
        compute_biquad_coeffs(filter_, ft, cutoff, static_cast<float>(sample_rate_));
        if (type_changed) {
            filter_.z1 = 0;
            filter_.z2 = 0;
        }
        filter_type_ = ft;
    }

    /// Mixes @p frames mono samples into @p out: the render source (through the
    /// shared filter), then every audible voice. Not clamped; see to_s16().
    void render(float* out, size_t frames) {
        std::fill(out, out + frames, 0.0f);
        if (render_source_.call(out, frames, sample_rate_))
            apply_shared_filter(out, frames);

        const float rate = static_cast<float>(sample_rate_);
        for (VoiceSlot& slot : slots_) {
            slot.start_pending_note(rate);
            if (slot.active.velocity <= kSilenceFloor && slot.current_amplitude <= kSilenceFloor)
                continue;
            for (size_t i = 0; i < frames; ++i)
                out[i] += slot.render_sample(rate);
        }
    }

    /// Clamps to [-1, 1] and scales to signed 16-bit.
    static void to_s16(const float* src, int16_t* dst, size_t count) {
        for (size_t i = 0; i < count; ++i)
            dst[i] = static_cast<int16_t>(std::clamp(src[i], -1.0f, 1.0f) * 32767.0f);
    }

  private:
    static constexpr float kSilenceFloor = 0.001f;

    void apply_shared_filter(float* buf, size_t frames) {
        std::lock_guard<std::mutex> lock(filter_mutex_);
        if (filter_type_ == FilterType::NONE)
            return;
        update_filter_if_needed(filter_, filter_type_, filter_cutoff_,
                                static_cast<float>(sample_rate_));
        apply_filter(filter_, buf, static_cast<int>(frames));
    }

    int sample_rate_;
    VoiceSlot slots_[kVoiceCount];
    RenderSourceSlot render_source_;

    // filter_mutex_ orders set_filter() against the apply on the render thread
    // and is never held across a render source call.
    std::mutex filter_mutex_;
    FilterType filter_type_ = FilterType::NONE;
    float filter_cutoff_ = 20000.0f;
    BiquadFilter filter_;
};

} // namespace helix::audio
