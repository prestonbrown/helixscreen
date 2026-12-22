// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "makeid_protocol.h"

#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::label;
using helix::LabelBitmap;
using helix::LabelSize;

// [0x66 LEN_LO LEN_HI CMD STATE CHECKSUM], the checksum being the negated sum of what precedes it.
TEST_CASE("makeid_build_handshake writes the whole frame", "[makeid][protocol]") {
    CHECK(makeid_build_handshake(MakeIdHandshakeState::Search) ==
          std::vector<uint8_t>{0x66, 0x06, 0x00, 0x10, 0x00, 0x84});
    CHECK(makeid_build_handshake(MakeIdHandshakeState::Cancel) ==
          std::vector<uint8_t>{0x66, 0x06, 0x00, 0x10, 0x03, 0x81});
}

TEST_CASE("makeid_parse_response reads the status from the flag bytes", "[makeid][protocol]") {
    using S = MakeIdResponseStatus;
    struct Row {
        const char* name;
        size_t size;
        size_t byte;
        uint8_t value;
        S status;
        int error_code;
        bool printing;
    };
    const Row rows[] = {
        {"clean", 36, 3, 0x10, S::Success, 0, false},
        {"wait, bit 7", 36, 4, 0x80, S::Wait, 0, false},
        {"resend, bit 6", 36, 4, 0x40, S::Resend, 0, false},
        {"label over", 36, 4, 0x03, S::Error, 3, false},
        {"23 is no error", 36, 4, 23, S::Success, 23, false},
        {"too short", 10, 0, 0, S::Resend, 0, false},
        {"null response", 8, 3, 0x11, S::Null, 0, false},
        {"printing", 36, 35, 0x80, S::Success, 0, true},
        {"cancel", 36, 35, 0x60, S::Exit, 0, false},
        {"pause", 36, 35, 0x20, S::Pause, 0, false},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        std::vector<uint8_t> resp(r.size, 0x00);
        resp[r.byte] = r.value;
        const auto result = makeid_parse_response(resp.data(), resp.size());
        CHECK(result.status == r.status);
        CHECK(result.is_printing == r.printing);
        CHECK(result.error_code == r.error_code);
    }
}

TEST_CASE("makeid_build_print_frame writes the header, both length bytes and the checksum",
          "[makeid][protocol]") {
    MakeIdPrintParams params;
    params.darkness = 15;
    params.total_copies = 1;
    params.current_copy = 1;
    params.width_px = 96;
    params.chunk_height = 25;
    params.remaining_chunks = 2;

    const auto frame = makeid_build_print_frame(std::vector<uint8_t>(300, 0x55), params);

    REQUIRE(frame.size() > 255);
    CHECK(frame[0] == 0x66);
    CHECK((frame[1] | (frame[2] << 8)) == static_cast<int>(frame.size()));
    CHECK(frame[3] == 0x1B);
    CHECK((frame[4] & 0x1F) == 15);              // darkness
    CHECK((frame[11] | (frame[12] << 8)) == 96); // width
    CHECK((frame[13] | (frame[14] << 8)) == 25); // height
    CHECK(frame[15] == 2);                       // chunks still to come
    CHECK(frame[16] == 0x00);                    // reserved
    uint8_t sum = 0;
    for (size_t i = 0; i < frame.size() - 1; i++) {
        sum += frame[i];
    }
    CHECK(frame.back() == static_cast<uint8_t>(-sum));
}

TEST_CASE("makeid bitmaps are packed row by row, MSB first, padded to the head width",
          "[makeid][protocol]") {
    LabelBitmap bmp(12, 2); // row 0 black, row 1 white, on a 16-dot head
    for (int x = 0; x < 12; x++) {
        bmp.set_pixel(x, 0, true);
    }

    CHECK(makeid_encode_bitmap_raw(bmp, 2) == std::vector<uint8_t>{0xFF, 0xF0, 0x00, 0x00});
    const auto chunks = makeid_encode_bitmap(bmp, 2, 56);
    REQUIRE(chunks.size() == 1);
    CHECK(chunks[0].height == 2);
}

TEST_CASE(
    "makeid_build_print_job - tall image produces multiple chunks with correct remaining count",
    "[makeid][protocol]") {
    LabelBitmap bmp(96, 120);
    LabelSize size{"12x100mm", 96, 800, 203, 0x01, 12, 100};

    MakeIdPrintJobConfig config;
    config.printer_width_bytes = 12;
    config.max_rows_per_chunk = 56;

    auto job = makeid_build_print_job(bmp, size, config);

    REQUIRE(job.chunks.size() == 3);
    const int heights[] = {56, 56, 8};
    for (int i = 0; i < 3; ++i) {
        INFO("chunk " << i);
        CHECK(job.chunks[i][13] == heights[i]); // rows in this chunk
        CHECK(job.chunks[i][15] == 2 - i);      // chunks still to come
    }
}
