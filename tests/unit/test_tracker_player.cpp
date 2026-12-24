// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#ifdef HELIX_HAS_TRACKER

#include "tracker_module.h"
#include "tracker_player.h"

#include <spdlog/spdlog.h>

#include <cmath>
#include <cstring>
#include <memory>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::audio;

// Mock backend that records voice state for verification

class TrackerMockBackend : public SoundBackend {
  public:
    /// voices=4 mimics SDL/ALSA; voices=1 mimics the mono PWM/M300 path
    explicit TrackerMockBackend(int voices = 4) : voice_slots_(voices) {}

    struct VoiceState {
        float freq = 0;
        float amplitude = 0;
        float duty = 0;
        bool active = false;
        Waveform waveform = Waveform::SQUARE;
    };

    void set_tone(float freq_hz, float amplitude, float duty_cycle) override {
        set_voice(0, freq_hz, amplitude, duty_cycle);
    }

    void silence() override {
        silence_voice(0);
    }

    void set_voice(int slot, float freq_hz, float amplitude, float duty_cycle) override {
        if (slot >= 0 && slot < 4) {
            voices[slot].freq = freq_hz;
            voices[slot].amplitude = amplitude;
            voices[slot].duty = duty_cycle;
            voices[slot].active = true;
        }
    }

    void set_voice_waveform(int slot, Waveform w) override {
        if (slot >= 0 && slot < 4) {
            voices[slot].waveform = w;
        }
    }

    void silence_voice(int slot) override {
        if (slot >= 0 && slot < 4) {
            voices[slot].freq = 0;
            voices[slot].amplitude = 0;
            voices[slot].active = false;
        }
    }

    int voice_count() const override {
        return voice_slots_;
    }
    bool supports_waveforms() const override {
        return true;
    }

    VoiceState voices[4]{};

  private:
    int voice_slots_ = 4;
};

/// Create a module with the given patterns.
/// Each pattern is a vector of TrackerNote (rows*4 entries).
static TrackerModule make_module(const std::vector<uint8_t>& order_list,
                                 const std::vector<std::vector<TrackerNote>>& patterns,
                                 uint16_t rows_per_pattern = 64, uint8_t speed = 6,
                                 uint8_t tempo = 125) {
    TrackerModule mod;
    mod.order = order_list;
    mod.num_orders = static_cast<uint8_t>(order_list.size());
    mod.patterns = patterns;
    mod.rows_per_pattern = rows_per_pattern;
    mod.speed = speed;
    mod.tempo = tempo;
    // Default instrument
    mod.instruments.push_back({Waveform::SQUARE, 1.0f, 0.0f});
    return mod;
}

/// Create an N-row pattern (4 channels), all empty except specified entries
static std::vector<TrackerNote> empty_pattern(int rows) {
    return std::vector<TrackerNote>(static_cast<size_t>(rows * 4));
}

/// Fire exactly one tracker tick at the default tempo (125 BPM = 20ms/tick)
static void fire_one_tick(TrackerPlayer& player, int tempo = 125) {
    const float ms_per_tick = 2500.0f / static_cast<float>(tempo);
    player.tick(ms_per_tick);
}

/// Create a player with volume override for testing (no LVGL subjects needed)
static std::unique_ptr<TrackerPlayer> make_player(std::shared_ptr<SoundBackend> backend) {
    auto p = std::make_unique<TrackerPlayer>(std::move(backend));
    p->set_volume_override(100);
    return p;
}

// Tests

TEST_CASE("TrackerPlayer fallback emits note frequency, not sample rate", "[tracker][player]") {
    // Real MOD rows carry an Amiga period. The fallback must not emit
    // kAmigaClock/period, the Paula SAMPLE-playback rate, 8-14 kHz for
    // typical notes, ultrasonic on a piezo with 2-4 kHz resonance. A melody
    // must emit the equal-tempered note frequency instead.
    const uint8_t c4 = 49; // A-4 is 58 in this numbering; C-4 = 58 - 9
    REQUIRE(TrackerModule::note_to_freq(c4) == Catch::Approx(261.63f).margin(0.1f));

    for (uint8_t note : {uint8_t(25) /* C-2, low */, c4, uint8_t(72) /* B-5, high */}) {
        auto backend = std::make_shared<TrackerMockBackend>();
        auto player = make_player(backend);

        auto pat = empty_pattern(2);
        pat[0] = {note, 1, 0x00, 0x00, TrackerModule::note_to_period(note)};

        auto mod = make_module({0}, {pat}, 2);
        player->load(mod);
        player->play();

        REQUIRE(backend->voices[0].active);
        // The NOTE frequency (e.g. C-4 = 261.6 Hz), never the sample-rate
        // value (kAmigaClock/428 = 8289 Hz)
        REQUIRE(backend->voices[0].freq ==
                Catch::Approx(TrackerModule::note_to_freq(note)).margin(0.1f));
        // Audible on a piezo
        REQUIRE(backend->voices[0].freq > 50.0f);
        REQUIRE(backend->voices[0].freq < 4000.0f);

        player->stop();
    }
}

TEST_CASE("TrackerPlayer silences the backend when an order entry is invalid",
          "[tracker][player]") {
    // A truncated/corrupt module can carry an order entry past the pattern
    // list (the loader clamps num_patterns without rewriting the order
    // table). process_row stops the player on that bounds check; this pins
    // that the stop's silence survives the rest of the tick - the old fall-
    // through re-emitted the still-armed channel with playing_ false.
    auto backend = std::make_shared<TrackerMockBackend>(/*voices=*/1);
    auto player = make_player(backend);

    auto pat = empty_pattern(1);
    pat[0] = {58, 1, 0x00, 0x00}; // A-4 on the only row of pattern 0

    // order: pattern 0, then pattern 99 (does not exist)
    player->load(make_module({0, 99}, {pat}, 1, /*speed=*/1));
    player->play();
    REQUIRE(backend->voices[0].active);

    fire_one_tick(*player); // row 0 wraps -> order 1 -> invalid pattern

    REQUIRE_FALSE(player->is_playing());
    REQUIRE_FALSE(backend->voices[0].active);
}

TEST_CASE("TrackerPlayer set speed (F0x) and tempo (Fxx)", "[tracker][player]") {
    auto backend = std::make_shared<TrackerMockBackend>();
    auto player = make_player(backend);

    // Row 0: effect F02 -> set speed to 2
    auto pat = empty_pattern(4);
    pat[0] = {58, 1, 0x0F, 2};

    auto mod = make_module({0}, {pat}, 4, /*speed=*/6);
    player->load(mod);
    player->play();

    // Speed should now be 2 (not 6)
    // After 2 ticks, row should advance
    fire_one_tick(*player); // tick 1
    fire_one_tick(*player); // tick wraps, row 1

    REQUIRE(player->current_row() == 1);

    // Now test tempo: row 1, ch0 has F80 (128 >= 32 -> tempo)
    auto pat2 = empty_pattern(2);
    pat2[0] = {58, 1, 0x0F, 128};

    auto mod2 = make_module({0}, {pat2}, 2, /*speed=*/6, /*tempo=*/125);
    player->load(mod2);
    player->play();

    // After play(), tempo should be 128 (set during process_row)
    // We verify indirectly: ms_per_tick = 2500/128 ~ 19.53ms
    fire_one_tick(*player, 128);
    REQUIRE(player->current_tick() == 1);
}

TEST_CASE("TrackerPlayer arpeggio (0xy)", "[tracker][player]") {
    auto backend = std::make_shared<TrackerMockBackend>();
    auto player = make_player(backend);

    // Row 0: A-4 (note 58) with arpeggio effect 037 -> x=3, y=7
    auto pat = empty_pattern(2);
    pat[0] = {58, 1, 0x00, 0x37};

    auto mod = make_module({0}, {pat}, 2, /*speed=*/6);
    player->load(mod);
    player->play();

    const float base = TrackerModule::note_to_freq(58);
    const float semi3 = base * std::pow(2.0f, 3.0f / 12.0f);
    const float semi7 = base * std::pow(2.0f, 7.0f / 12.0f);

    // Tick 0: base freq
    auto snap0 = player->get_channel(0);
    REQUIRE(snap0.freq == Catch::Approx(base).margin(0.1f));

    // Tick 1: arp_tick cycles to 1 -> semi3
    fire_one_tick(*player);
    auto snap1 = player->get_channel(0);
    REQUIRE(snap1.freq == Catch::Approx(semi3).margin(0.1f));

    // Tick 2: arp_tick cycles to 2 -> semi7
    fire_one_tick(*player);
    auto snap2 = player->get_channel(0);
    REQUIRE(snap2.freq == Catch::Approx(semi7).margin(0.1f));

    // Tick 3: arp_tick cycles back to 0 -> base
    fire_one_tick(*player);
    auto snap3 = player->get_channel(0);
    REQUIRE(snap3.freq == Catch::Approx(base).margin(0.1f));
}

TEST_CASE("TrackerPlayer volume slide (Axy)", "[tracker][player]") {
    auto backend = std::make_shared<TrackerMockBackend>();
    auto player = make_player(backend);

    // Row 0: note at full volume, effect C32 (set volume to 0.5)
    auto pat = empty_pattern(2);
    pat[0] = {58, 1, 0x0C, 32};

    // Row 1: volume slide up
    pat[4] = {0, 0, 0x0A, 0x10}; // x=1, y=0 -> slide up

    auto mod = make_module({0}, {pat}, 2, /*speed=*/4);
    player->load(mod);
    player->play();

    // Row 0 processed: volume = 0.5
    auto snap = player->get_channel(0);
    REQUIRE(snap.volume == Catch::Approx(0.5f));

    // Advance to row 1 (4 ticks at speed=4)
    for (int i = 0; i < 4; ++i)
        fire_one_tick(*player);

    // Now at row 1, tick 0. Volume slide hasn't applied yet (tick 0).
    REQUIRE(player->current_row() == 1);
    snap = player->get_channel(0);
    REQUIRE(snap.volume == Catch::Approx(0.5f));

    // Tick 1 of row 1: volume += 1/64
    fire_one_tick(*player);
    snap = player->get_channel(0);
    REQUIRE(snap.volume == Catch::Approx(0.5f + 1.0f / 64.0f).margin(0.001f));

    // Tick 2: volume += another 1/64
    fire_one_tick(*player);
    snap = player->get_channel(0);
    REQUIRE(snap.volume == Catch::Approx(0.5f + 2.0f / 64.0f).margin(0.001f));
}

TEST_CASE("TrackerPlayer position jump and pattern break move the song", "[tracker][player]") {
    const struct {
        const char* name;
        uint8_t effect;
        uint8_t data;
        std::vector<uint8_t> orders;
        int expected_order;
        int expected_row;
    } rows[] = {
        {"Bxx jumps back to order 0", 0x0B, 0x00, {0}, 0, 0},
        {"Dxx breaks to row 2 of the next order", 0x0D, 0x02, {0, 1}, 1, 2},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        auto player = make_player(std::make_shared<TrackerMockBackend>());

        // Row 0 carries the effect; with speed 1, one tick advances past it.
        auto pat0 = empty_pattern(4);
        pat0[0] = {58, 1, row.effect, row.data};
        player->load(make_module(row.orders, {pat0, empty_pattern(4)}, 4, /*speed=*/1));
        player->play();
        fire_one_tick(*player);

        REQUIRE(player->current_order() == row.expected_order);
        REQUIRE(player->current_row() == row.expected_row);
        REQUIRE(player->is_playing());
    }
}

TEST_CASE("TrackerPlayer note cut (ECx)", "[tracker][player]") {
    auto backend = std::make_shared<TrackerMockBackend>();
    auto player = make_player(backend);

    // Row 0: note with EC2 -> cut at tick 2
    auto pat = empty_pattern(2);
    pat[0] = {58, 1, 0x0E, 0xC2};

    auto mod = make_module({0}, {pat}, 2, /*speed=*/6);
    player->load(mod);
    player->play();

    // Tick 0: note is active
    REQUIRE(player->get_channel(0).active);

    // Tick 1: still active
    fire_one_tick(*player);
    REQUIRE(player->get_channel(0).active);

    // Tick 2: cut
    fire_one_tick(*player);
    REQUIRE_FALSE(player->get_channel(0).active);
}

// Minimal MOD builder — constructs a valid 1-pattern ProTracker MOD in memory

static std::vector<uint8_t> build_minimal_mod() {
    // Size: 1084 (header) + 1 pattern * 64 rows * 4 channels * 4 bytes = 1084 + 1024 = 2108
    constexpr size_t kHeaderSize = 1084;
    constexpr size_t kPatternSize = 64 * 4 * 4;
    std::vector<uint8_t> buf(kHeaderSize + kPatternSize, 0x00);

    // Song title (20 bytes) — "TEST MOD"
    const char* title = "TEST MOD";
    std::memcpy(buf.data(), title, std::strlen(title));

    // Instrument 1 (offset 20): volume=64, finetune=0
    // Each instrument: 30 bytes: 22-byte name, 2-byte length, 1-byte finetune, 1-byte volume, ...
    size_t inst1_offset = 20;
    buf[inst1_offset + 24] = 0x00; // finetune = 0
    buf[inst1_offset + 25] = 64;   // volume = 64 (max)

    // Song length = 1 pattern
    buf[950] = 0x01;

    // Order table: pattern 0 at position 0
    buf[952] = 0x00;

    // Magic "M.K." at offset 1080
    buf[1080] = 'M';
    buf[1081] = '.';
    buf[1082] = 'K';
    buf[1083] = '.';

    // Pattern 0, row 0, channel 0: C-4 (scientific) with instrument 1.
    // C-4 scientific = 261.63 Hz = note 49 in our table (A-4=note 58, C-4 is 9 semitones below).
    // In ProTracker's period table, note 49 (0-based index 48) has Amiga period 107 = 0x006B.
    // (ProTracker calls this "C-5" in its own octave numbering — irrelevant here.)
    //
    // Encoding: bytes b0,b1,b2,b3
    //   period = ((b0 & 0x0F) << 8) | b1
    //   instrument = (b0 & 0xF0) | ((b2 >> 4) & 0x0F)
    // For period 107 = 0x006B, instrument 1 (hi=0, lo=1):
    //   b0 = 0x00 (period hi = 0, instrument hi = 0)
    //   b1 = 0x6B (period lo = 107)
    //   b2 = 0x10 (instrument lo = 1, effect = 0)
    //   b3 = 0x00 (effect data = 0)
    size_t cell_offset = kHeaderSize; // pattern 0, row 0, channel 0
    buf[cell_offset + 0] = 0x00;      // period hi = 0, instrument hi = 0
    buf[cell_offset + 1] = 0x6B;      // period lo = 107 → period = 107
    buf[cell_offset + 2] = 0x10;      // instrument lo = 1, effect = 0
    buf[cell_offset + 3] = 0x00;      // effect data = 0

    return buf;
}

// Tests

TEST_CASE("TrackerModule: rejects what is not a module", "[tracker]") {
    const struct {
        const char* name;
        size_t size;
        uint8_t fill;
    } rows[] = {
        {"2048 bytes with no magic", 2048, 0xAB},
        {"too small for a MOD", 4, 0x01},
        {"one byte short of the MOD header", 1083, 0x00},
        {"empty", 0, 0x00},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        std::vector<uint8_t> bytes(row.size, row.fill);
        REQUIRE_FALSE(TrackerModule::load_from_memory(bytes.data(), bytes.size()).has_value());
    }
}

TEST_CASE("TrackerModule: parse minimal MOD", "[tracker]") {
    auto buf = build_minimal_mod();
    auto result = TrackerModule::load_from_memory(buf.data(), buf.size());

    REQUIRE(result.has_value());
    const TrackerModule& mod = *result;

    REQUIRE(mod.num_orders == 1);
    REQUIRE(mod.order[0] == 0);
    REQUIRE(mod.patterns.size() == 1);
    REQUIRE(mod.patterns[0].size() == 64 * 4);
    REQUIRE(mod.rows_per_pattern == 64);
    REQUIRE(mod.instruments.size() == 31);
    REQUIRE(mod.instruments[0].volume == Catch::Approx(1.0f));
    REQUIRE(mod.instruments[0].finetune == Catch::Approx(0.0f));

    // Amiga period 107 is note 49: C-4, nine semitones below A-4 (note 58).
    const TrackerNote& note = mod.patterns[0][0];
    REQUIRE(note.note == 49);
    REQUIRE(note.instrument == 1);
    REQUIRE(note.effect == 0);
    REQUIRE(note.effect_data == 0);
}

#endif // HELIX_HAS_TRACKER
