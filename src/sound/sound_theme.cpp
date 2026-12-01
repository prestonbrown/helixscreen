// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sound_theme.h"

#include "core/file_io.h"
#include "core/text_io.h"
#include "json_utils.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <unordered_map>

#include "hv/json.hpp"

using json = nlohmann::json;
namespace json_util = helix::json_util;

// Note name -> semitone offset from C

static const std::unordered_map<std::string, int>& note_semitones() {
    static const std::unordered_map<std::string, int> map = {
        {"C", 0},  {"C#", 1}, {"Db", 1},  {"D", 2},   {"D#", 3}, {"Eb", 3},
        {"E", 4},  {"F", 5},  {"F#", 6},  {"Gb", 6},  {"G", 7},  {"G#", 8},
        {"Ab", 8}, {"A", 9},  {"A#", 10}, {"Bb", 10}, {"B", 11},
    };
    return map;
}

// Waveform string -> enum

namespace {
/// Values a parse ignored or could not read (an unknown waveform or output, a sound
/// or step past a cap). Counted, then reported in one line: a theme can come from a
/// browser, and its text is not echoed into the log.
thread_local int t_ignored = 0;
} // namespace

static Waveform parse_waveform(const std::string& s) {
    if (s == "square")
        return Waveform::SQUARE;
    if (s == "saw")
        return Waveform::SAW;
    if (s == "triangle")
        return Waveform::TRIANGLE;
    if (s == "sine")
        return Waveform::SINE;
    if (s == "noise")
        return Waveform::NOISE;
    ++t_ignored; // unknown: square
    return Waveform::SQUARE;
}

// Clamping helpers

static float clamp_freq(float freq) {
    return std::clamp(freq, 20.0f, 20000.0f);
}

static float clamp_duration(float dur) {
    return std::clamp(dur, 1.0f, 30000.0f);
}

static float clamp_velocity(float vel) {
    return std::clamp(vel, 0.0f, 1.0f);
}

static float clamp_unit(float v) {
    return std::clamp(v, 0.0f, 1.0f);
}

/// Envelope stage lengths.
static float clamp_stage_ms(float ms) {
    return std::clamp(ms, 0.0f, 10000.0f);
}

// ADSR parsing

static ADSREnvelope parse_envelope(const json& j, const ADSREnvelope& defaults) {
    ADSREnvelope env = defaults;
    env.attack_ms = clamp_stage_ms(json_util::read_field<float>(j, "a").value_or(env.attack_ms));
    env.decay_ms = clamp_stage_ms(json_util::read_field<float>(j, "d").value_or(env.decay_ms));
    env.sustain_level =
        clamp_unit(json_util::read_field<float>(j, "s").value_or(env.sustain_level));
    env.release_ms = clamp_stage_ms(json_util::read_field<float>(j, "r").value_or(env.release_ms));
    if (auto curve = json_util::read_field<std::string>(j, "curve"))
        env.exp_decay = (*curve == "exp");
    return env;
}

// LFO parsing

static LFOParams parse_lfo(const json& j) {
    LFOParams lfo;
    lfo.target = json_util::read_field<std::string>(j, "target").value_or(lfo.target);
    lfo.rate = std::clamp(json_util::read_field<float>(j, "rate").value_or(lfo.rate), 0.0f,
                          SoundThemeParser::kMaxLfoRateHz);
    // Hz for a pitch LFO; for amplitude and duty a fraction of full scale, added
    // before the volume scales the sound, so anything past 1 plays loud at any volume.
    const float max_depth = lfo.target == "freq" ? SoundThemeParser::kMaxLfoDepth : 1.0f;
    lfo.depth =
        std::clamp(json_util::read_field<float>(j, "depth").value_or(lfo.depth), 0.0f, max_depth);
    return lfo;
}

// Sweep parsing

static SweepParams parse_sweep(const json& j) {
    SweepParams sweep;
    sweep.target = json_util::read_field<std::string>(j, "target").value_or(sweep.target);
    sweep.end_value = std::clamp(json_util::read_field<float>(j, "end").value_or(sweep.end_value),
                                 0.0f, 20000.0f);
    return sweep;
}

// Filter parsing

static FilterParams parse_filter(const json& j) {
    FilterParams filter;
    filter.type = json_util::read_field<std::string>(j, "type").value_or(filter.type);
    filter.cutoff = clamp_freq(json_util::read_field<float>(j, "cutoff").value_or(filter.cutoff));
    filter.sweep_to = std::clamp(
        json_util::read_field<float>(j, "sweep_to").value_or(filter.sweep_to), 0.0f, 20000.0f);
    return filter;
}

// Step parsing

static SoundStep parse_step(const json& j, float bpm, Waveform default_wave, float default_vel,
                            const ADSREnvelope& default_env) {
    SoundStep step;

    // Pause step
    if (auto pause = json_util::read_field<float>(j, "pause")) {
        step.is_pause = true;
        step.freq_hz = 0;
        step.duration_ms = clamp_duration(*pause);
        return step;
    }

    // Frequency: either "note" name or raw "freq" Hz
    if (auto note = json_util::read_field<std::string>(j, "note")) {
        step.freq_hz = SoundThemeParser::note_to_freq(*note);
    } else if (auto freq = json_util::read_field<float>(j, "freq")) {
        step.freq_hz = clamp_freq(*freq);
    }

    // Polyphonic: "notes" array takes priority over single "note"/"freq"
    if (const json* notes = json_util::find_array(j, "notes")) {
        const json& notes_arr = *notes;
        step.chord_count = static_cast<uint8_t>(std::min(notes_arr.size(), size_t(4)));
        for (uint8_t i = 0; i < step.chord_count; ++i) {
            if (notes_arr[i].is_string()) {
                step.chord_freqs[i] =
                    SoundThemeParser::note_to_freq(notes_arr[i].get<std::string>());
            } else if (notes_arr[i].is_number()) {
                step.chord_freqs[i] = clamp_freq(notes_arr[i].get<float>());
            }
        }
        // Also set freq_hz to root note for mono backends
        if (step.chord_count > 0) {
            step.freq_hz = step.chord_freqs[0];
        }
    }

    // Duration: either musical notation string or raw ms number
    if (const json* dur = json_util::find_member(j, "dur")) {
        if (dur->is_string() && bpm > 0) {
            step.duration_ms =
                SoundThemeParser::musical_duration_to_ms(dur->get<std::string>(), bpm);
        } else if (dur->is_number()) {
            step.duration_ms = clamp_duration(dur->get<float>());
        }
    }
    // Clamp musical durations too (after conversion)
    if (step.duration_ms > 0) {
        step.duration_ms = clamp_duration(step.duration_ms);
    }

    // Waveform (default from theme)
    if (auto wave = json_util::read_field<std::string>(j, "wave")) {
        step.wave = parse_waveform(*wave);
    } else {
        step.wave = default_wave;
    }

    // Velocity (default from theme)
    if (auto vel = json_util::read_field<float>(j, "vel")) {
        step.velocity = clamp_velocity(*vel);
    } else {
        step.velocity = default_vel;
    }

    // ADSR envelope (default from theme)
    if (const json* env = json_util::find_object(j, "env")) {
        step.envelope = parse_envelope(*env, default_env);
    } else {
        step.envelope = default_env;
    }

    // LFO
    if (const json* lfo = json_util::find_object(j, "lfo")) {
        step.lfo = parse_lfo(*lfo);
    }

    // Sweep
    if (const json* sweep = json_util::find_object(j, "sweep")) {
        step.sweep = parse_sweep(*sweep);
    }

    // Filter
    if (const json* filter = json_util::find_object(j, "filter")) {
        step.filter = parse_filter(*filter);
    }

    if (auto output = json_util::read_field<std::string>(j, "output")) {
        if (*output == "speaker")
            step.output = helix::audio::StepOutput::SPEAKER;
        else if (*output == "buzzer")
            step.output = helix::audio::StepOutput::BUZZER;
        else
            ++t_ignored; // unknown: every output
    }

    return step;
}

// Theme parsing from JSON object

static std::optional<SoundTheme> parse_theme(const json& j) {
    if (!j.is_object()) {
        spdlog::warn("[SoundTheme] Root is not a JSON object");
        return std::nullopt;
    }

    const json* sounds = json_util::find_object(j, "sounds");
    if (!sounds) {
        spdlog::warn("[SoundTheme] Missing or invalid 'sounds' key");
        return std::nullopt;
    }

    SoundTheme theme;
    t_ignored = 0;

    // Metadata
    theme.name = json_util::read_field<std::string>(j, "name").value_or(theme.name);
    theme.description =
        json_util::read_field<std::string>(j, "description").value_or(theme.description);
    theme.version = json_util::read_integer_field(j, "version").value_or(theme.version);

    // Theme-level defaults
    if (const json* defs = json_util::find_object(j, "defaults")) {
        if (auto wave = json_util::read_field<std::string>(*defs, "wave")) {
            theme.default_wave = parse_waveform(*wave);
        }
        if (auto vel = json_util::read_field<float>(*defs, "vel")) {
            theme.default_velocity = clamp_velocity(*vel);
        }
        if (const json* env = json_util::find_object(*defs, "env")) {
            theme.default_envelope = parse_envelope(*env, theme.default_envelope);
        }
    }

    for (auto& [key, val] : sounds->items()) {
        if (!val.is_object() || theme.sounds.size() >= SoundThemeParser::kMaxThemeSounds) {
            ++t_ignored;
            continue;
        }

        SoundDefinition def;
        def.name = key;

        def.description =
            json_util::read_field<std::string>(val, "description").value_or(def.description);
        def.repeat = std::clamp(json_util::read_integer_field(val, "repeat").value_or(def.repeat),
                                1, SoundThemeParser::kMaxSoundRepeat);
        def.bpm = json_util::read_field<float>(val, "bpm").value_or(def.bpm);
        // 0 means durations are in ms; any tempo is kept to one a tune could use.
        def.bpm = def.bpm > 0 ? std::clamp(def.bpm, 20.0f, 400.0f) : 0.0f;
        if (const json* hum = json_util::find_object(val, "humanize")) {
            def.humanize.pitch =
                std::clamp(json_util::read_field<float>(*hum, "pitch").value_or(0.0f), 0.0f, 0.5f);
            def.humanize.vel =
                std::clamp(json_util::read_field<float>(*hum, "vel").value_or(0.0f), 0.0f, 0.5f);
        }

        // BPM for duration calculation: sound-level overrides theme-level
        float effective_bpm = def.bpm;

        if (const json* steps = json_util::find_array(val, "steps")) {
            for (const auto& step_json : *steps) {
                if (def.steps.size() >= SoundThemeParser::kMaxSoundSteps) {
                    ++t_ignored;
                    break;
                }
                if (step_json.is_object()) {
                    def.steps.push_back(parse_step(step_json, effective_bpm, theme.default_wave,
                                                   theme.default_velocity, theme.default_envelope));
                }
            }
        }

        // A whole play, every repeat included, is held to kMaxSoundMs: steps past it
        // are dropped, then the repeats that would cross it.
        float pass_ms = 0;
        size_t keep = 0;
        for (; keep < def.steps.size(); ++keep) {
            if (pass_ms + def.steps[keep].duration_ms > SoundThemeParser::kMaxSoundMs) {
                ++t_ignored;
                break;
            }
            pass_ms += def.steps[keep].duration_ms;
        }
        def.steps.resize(keep);
        if (pass_ms > 0) {
            const int fits = static_cast<int>(SoundThemeParser::kMaxSoundMs / pass_ms);
            def.repeat = std::clamp(def.repeat, 1, std::max(1, fits));
        }

        theme.sounds[key] = std::move(def);
    }

    if (t_ignored > 0) {
        spdlog::warn("[SoundTheme] {} value(s) in the theme were ignored or defaulted", t_ignored);
    }
    spdlog::debug("[SoundTheme] Loaded a theme with {} sounds", theme.sounds.size());
    return theme;
}

// Public API

std::optional<SoundTheme> SoundThemeParser::load_from_file(const std::string& path) {
    const auto text = helix::text_io::read_file(path);
    if (!text) {
        spdlog::warn("[SoundTheme] Could not open '{}'", path);
        return std::nullopt;
    }

    json j = json::parse(*text, nullptr, false);
    if (j.is_discarded()) {
        spdlog::warn("[SoundTheme] JSON parse error in '{}': not valid JSON", path);
        return std::nullopt;
    }

    return parse_theme(j);
}

std::optional<SoundTheme> SoundThemeParser::load_from_string(const std::string& json_str) {
    if (json_str.empty()) {
        return std::nullopt;
    }

    json j = json::parse(json_str, nullptr, false);
    if (j.is_discarded()) {
        spdlog::warn("[SoundTheme] JSON parse error: not valid JSON");
        return std::nullopt;
    }

    return parse_theme(j);
}

float SoundThemeParser::note_to_freq(const std::string& note) {
    if (note.empty())
        return 0.0f;

    // Parse note name and octave: e.g., "C4", "C#4", "Db4"
    // Format: <letter>[#|b]<octave>
    size_t pos = 0;
    std::string note_name;

    // First character must be A-G
    char letter = note[0];
    if (letter < 'A' || letter > 'G')
        return 0.0f;
    note_name += letter;
    pos = 1;

    // Optional sharp/flat
    if (pos < note.size() && (note[pos] == '#' || note[pos] == 'b')) {
        note_name += note[pos];
        pos++;
    }

    // Must have remaining octave digit(s)
    if (pos >= note.size())
        return 0.0f;

    const int octave = helix::text_io::parse_leading<int>(note.substr(pos)).value_or(-1);

    if (octave < 0 || octave > 8)
        return 0.0f;

    // Look up semitone offset
    auto& semitones = note_semitones();
    auto it = semitones.find(note_name);
    if (it == semitones.end())
        return 0.0f;

    // Calculate frequency using A4 = 440 Hz equal temperament
    // MIDI note number: (octave + 1) * 12 + semitone
    // A4 MIDI = 69
    int midi_note = (octave + 1) * 12 + it->second;
    int semitones_from_a4 = midi_note - 69;

    float freq = 440.0f * std::pow(2.0f, static_cast<float>(semitones_from_a4) / 12.0f);
    return freq;
}

float SoundThemeParser::musical_duration_to_ms(const std::string& dur, float bpm) {
    if (dur.empty() || bpm <= 0)
        return 0.0f;

    // Quarter note duration in ms
    float quarter_ms = 60000.0f / bpm;

    // Check for dotted notation: e.g., "4n."
    bool dotted = false;
    std::string working = dur;
    if (working.back() == '.') {
        dotted = true;
        working.pop_back();
    }

    // Check for triplet: e.g., "8t"
    bool triplet = false;
    if (working.back() == 't') {
        triplet = true;
        working.pop_back();
    } else if (working.back() == 'n') {
        working.pop_back();
    } else {
        return 0.0f;
    }

    const int divisor = helix::text_io::parse_leading<int>(working).value_or(0);

    if (divisor <= 0)
        return 0.0f;

    // Whole note = 4 quarter notes
    float duration_ms = (4.0f / static_cast<float>(divisor)) * quarter_ms;

    if (dotted) {
        duration_ms *= 1.5f;
    }
    if (triplet) {
        // Triplet: 3 notes in the space of 2
        // An eighth triplet = quarter note / 3
        duration_ms = (2.0f / 3.0f) * duration_ms;
    }

    return duration_ms;
}

namespace helix::audio {

SoundDefinition shape_for_playback(const SoundDefinition& def, bool shapes_waveforms,
                                   float pitch_draw, float vel_draw) {
    SoundDefinition out = def;
    out.steps.clear();
    // A buzzer's click stays fixed: a resonant piezo turns a small pitch change
    // into a loudness change.
    const float pitch_range = shapes_waveforms ? def.humanize.pitch : 0.0f;
    const float vel_range = shapes_waveforms ? def.humanize.vel : 0.0f;
    const float pitch = 1.0f + pitch_range * std::clamp(pitch_draw, -1.0f, 1.0f);
    const float vel = 1.0f + vel_range * std::clamp(vel_draw, -1.0f, 1.0f);

    for (SoundStep step : def.steps) {
        const StepOutput skipped = shapes_waveforms ? StepOutput::BUZZER : StepOutput::SPEAKER;
        if (step.output == skipped)
            continue;
        if (!shapes_waveforms && step.wave == Waveform::NOISE)
            step.wave = Waveform::SQUARE;
        if (!step.is_pause) {
            if (step.freq_hz > 0)
                step.freq_hz = clamp_freq(step.freq_hz * pitch);
            for (uint8_t i = 0; i < step.chord_count; ++i)
                step.chord_freqs[i] = clamp_freq(step.chord_freqs[i] * pitch);
            if (step.sweep.target == "freq" && step.sweep.end_value > 0)
                step.sweep.end_value = clamp_freq(step.sweep.end_value * pitch);
            step.filter.cutoff *= pitch;
            step.filter.sweep_to *= pitch;
            step.velocity = clamp_velocity(step.velocity * vel);
        }
        out.steps.push_back(step);
    }
    return out;
}

} // namespace helix::audio
