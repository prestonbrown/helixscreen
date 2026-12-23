// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "helix-xml/src/xml/lv_xml.h"
#include "helix/xml/indexed_subject_pool.h"
#include "helix_test_fixture.h"

#include <string>

#include "../catch_amalgamated.hpp"

using helix::xml::IndexedSubjectPool;

TEST_CASE_METHOD(HelixTestFixture,
                 "IndexedSubjectPool slots of each type resolve by name and survive growth",
                 "[xml][pool]") {
    IndexedSubjectPool names("pooltest_seg", IndexedSubjectPool::Type::String, 16, "_label");
    IndexedSubjectPool ints("pooltest_vis", IndexedSubjectPool::Type::Int);
    IndexedSubjectPool colors("t_color", IndexedSubjectPool::Type::Color);
    names.ensure_size(2);
    ints.ensure_size(2);
    colors.ensure_size(2);
    names.set_string(1, "T1");
    ints.set_int(1, 42);
    colors.set_color(1, 0x2962FF);
    lv_subject_t* int_slot = ints.at(1);

    ints.ensure_size(5);
    REQUIRE(ints.size() == 5);
    REQUIRE(ints.at(1) == int_slot); // stable address
    CHECK(lv_subject_get_int(ints.at(1)) == 42);
    CHECK(lv_xml_get_subject(nullptr, "pooltest_vis_4") == ints.at(4));

    REQUIRE(lv_xml_get_subject(nullptr, "pooltest_seg_1_label") == names.at(1));
    CHECK(lv_xml_get_subject(nullptr, "pooltest_seg_1") == nullptr);
    CHECK(std::string(lv_subject_get_string(names.at(1))) == "T1");
    REQUIRE(lv_xml_get_subject(nullptr, "t_color_1") == colors.at(1));
    CHECK(lv_color_to_u32(lv_subject_get_color(colors.at(1))) ==
          lv_color_to_u32(lv_color_hex(0x2962FF)));

    names.reclaim();
    CHECK(lv_xml_get_subject(nullptr, "pooltest_seg_1_label") == nullptr);
}

TEST_CASE_METHOD(HelixTestFixture,
                 "IndexedSubjectPool reclaim unregisters all names and is idempotent",
                 "[xml][pool]") {
    auto pool = std::make_unique<IndexedSubjectPool>("pooltest_rc", IndexedSubjectPool::Type::Int);
    pool->ensure_size(3);
    REQUIRE(lv_xml_get_subject(nullptr, "pooltest_rc_1") != nullptr);
    pool->reclaim();
    REQUIRE(lv_xml_get_subject(nullptr, "pooltest_rc_0") == nullptr);
    REQUIRE(lv_xml_get_subject(nullptr, "pooltest_rc_2") == nullptr);
    pool->reclaim(); // idempotent — no crash / double free
    pool.reset();    // dtor reclaim on empty — safe
}

TEST_CASE_METHOD(HelixTestFixture, "IndexedSubjectPool: a long string is cut between codepoints",
                 "[xml][pool]") {
    IndexedSubjectPool pool("pooltest_utf8", IndexedSubjectPool::Type::String, 8);
    pool.ensure_size(1);
    // Seven bytes fit; the seventh would be the first of the dot's two.
    pool.set_string(0, "abcdef\xc2\xb7x");
    CHECK(std::string(lv_subject_get_string(pool.at(0))) == "abcdef");
    pool.set_string(0, "abc\xc2\xb7"
                       "de");
    CHECK(std::string(lv_subject_get_string(pool.at(0))) == "abc\xc2\xb7"
                                                            "de");
    pool.reclaim();
}
