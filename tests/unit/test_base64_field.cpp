// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/base64_field.h"

#include "../catch_amalgamated.hpp"

TEST_CASE("decode_b64_field decodes canonical input", "[base64_field]") {
    CHECK(helix::decode_b64_field("") == "");
    CHECK(helix::decode_b64_field("QQ==") == "A");
    CHECK(helix::decode_b64_field("QUI=") == "AB");
    CHECK(helix::decode_b64_field("QUJD") == "ABC");
    CHECK(helix::decode_b64_field("QUJDRA==") == "ABCD");
}

TEST_CASE("decode_b64_field keeps the pad at the end of its quantum", "[base64_field]") {
    // A pad with data after it would make the decoder stop at the pad and
    // hand back a prefix as if it were the whole value.
    CHECK(helix::decode_b64_field("AB=C") == "");
    CHECK(helix::decode_b64_field("A=BC") == "");
    CHECK(helix::decode_b64_field("A===") == "");
    CHECK(helix::decode_b64_field("=ABC") == "");
    CHECK(helix::decode_b64_field("QUJD=A==") == "");
}
