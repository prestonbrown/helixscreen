// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "qr_decoder.h"
#include "snapshot_qr_scanner.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

// Tagged [slow] because it spawns a real poll thread against a non-routable IP.
// Excluded from parallel test shards (make test-run uses ~[slow]).
// Run separately: ./build/bin/helix-tests "[slow]"
TEST_CASE("SnapshotQrScanner destructor stops cleanly", "[qr][slow]") {
    auto scanner = std::make_unique<SnapshotQrScanner>();
    // A closed localhost port refuses at once on every host; a non-routable address
    // can be black-holed and stall the join for the whole HTTP timeout.
    scanner->start("http://127.0.0.1:1/snapshot", [](lv_draw_buf_t*) {}, [](int) {}, nullptr);
    REQUIRE(scanner->is_running());
    scanner.reset(); // destructor should join the poll thread promptly
}

TEST_CASE("QrDecoder spoolman ID parsing", "[qr]") {
    const std::pair<const char*, int> rows[] = {
        {"web+spoolman:s-42", 42},
        {"WEB+SPOOLMAN:S-3", 3},
        {"Web+Spoolman:S-12", 12},
        {"WEB=SPOOLMAN;S-5", 5}, // Caps-Lock-only scanner: '+' arrives as '=', ':' as ';'
        {"SM:SPOOL=123", 123},
        {"http://spoolman.local/spool/5", 5},
        {"https://example.com/api/v1/spool/99/info", 99},
        {"random text", -1},
        {"", -1},
        {"web+spoolman:s-", -1},
        {"SM:SPOOL=abc", -1},
    };
    for (const auto& [text, id] : rows) {
        CAPTURE(text);
        CHECK(QrDecoder::parse_spoolman_id(text) == id);
    }
}
