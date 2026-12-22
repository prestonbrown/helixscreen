// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "qr_decoder.h"

#include "../catch_amalgamated.hpp"

using helix::QrDecoder;

TEST_CASE("parse_spoolman_id reads every Spoolman form and rejects the rest", "[qr_decoder]") {
    struct Row {
        const char* text;
        int id;
    };
    const Row rows[] = {
        {"web+spoolman:s-42", 42},
        {"SM:SPOOL=123", 123},
        // A barcode scanner using Caps Lock, not Shift, sends '=' for '+' and ';' for ':'.
        {"web=spoolman;s-97", 97},
        {"https://spoolman.local/view/spool/7", 7},
        {"https://host/spool/99/", 99},
        {"https://spoolman.local:7912/spool/show/42/", 42},
        {"http://10.0.0.5/spool/show/123", 123},
        {"web+spoolman:s-0", 0},
        {"Hello World", -1},
        {"", -1},
        {"web+spoolman:s-99999999999999999", -1},
        {"SM:SPOOL=99999999999999999", -1},
    };
    for (const auto& row : rows) {
        CAPTURE(row.text);
        CHECK(QrDecoder::parse_spoolman_id(row.text) == row.id);
    }
}

// QrDecoder lifecycle tests

TEST_CASE("QrDecoder: decode with null data returns failure", "[qr_decoder]") {
    QrDecoder decoder;
    auto result = decoder.decode(nullptr, 100, 100);
    REQUIRE_FALSE(result.success);
}

TEST_CASE("QrDecoder: decode with blank image returns failure", "[qr_decoder]") {
    QrDecoder decoder;
    // A small all-white image should not contain a QR code
    std::vector<uint8_t> blank(64 * 64, 255);
    auto result = decoder.decode(blank.data(), 64, 64);
    REQUIRE_FALSE(result.success);
    REQUIRE(result.spool_id == -1);
}
