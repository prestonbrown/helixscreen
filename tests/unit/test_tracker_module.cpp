// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#ifdef HELIX_HAS_TRACKER

#include "tracker_module.h"

#include <spdlog/spdlog.h>

#include <cmath>
#include <cstring>
#include <fstream>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::audio;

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

TEST_CASE("TrackerModule: note_to_freq", "[tracker]") {
    const struct {
        int note;
        float hz;
    } rows[] = {
        {0, 0.0f},     // silence
        {46, 220.0f},  // A-3
        {49, 261.63f}, // C-4
        {58, 440.0f},  // A-4
        {70, 880.0f},  // A-5
    };
    for (const auto& row : rows) {
        CAPTURE(row.note);
        REQUIRE(TrackerModule::note_to_freq(row.note) == Catch::Approx(row.hz).epsilon(0.001f));
    }
}

#endif // HELIX_HAS_TRACKER
