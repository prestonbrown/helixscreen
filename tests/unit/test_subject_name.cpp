// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_subject_name.cpp
 * @brief helix::SubjectName interns subject names: one node per distinct text,
 *        shared by every handle, freed with the last one.
 */

#include "../lvgl_test_fixture.h"
#include "core/subject.h"
#include "core/subject_name.h"
#include "subject_debug_registry.h"
#include "subject_managed_panel.h"

#include <string>
#include <utility>

#include "../catch_amalgamated.hpp"

using helix::SubjectName;

TEST_CASE("SubjectName: equal text shares one node", "[subject_name]") {
    const size_t before = SubjectName::pool_size();
    std::string text = "subject_name_probe_shared_node";
    SubjectName a(text);
    SubjectName b(text.c_str());

    CHECK(a == b);
    CHECK(a.c_str() == b.c_str());
    CHECK(a == std::string_view("subject_name_probe_shared_node"));
    CHECK(SubjectName::pool_size() == before + 1);

    SubjectName other("subject_name_probe_other");
    CHECK(other != a);
    CHECK(SubjectName::pool_size() == before + 2);
}

TEST_CASE("SubjectName: the last handle frees the node", "[subject_name]") {
    const size_t before = SubjectName::pool_size();
    {
        SubjectName a("subject_name_probe_freed");
        SubjectName copy = a;
        a = SubjectName();
        CHECK(SubjectName::find("subject_name_probe_freed") == copy);
        CHECK(copy.view() == "subject_name_probe_freed");
        SubjectName moved = std::move(copy);
        CHECK(SubjectName::pool_size() == before + 1);
        CHECK(moved.view() == "subject_name_probe_freed");
    }
    CHECK(SubjectName::pool_size() == before);
    CHECK(SubjectName::find("subject_name_probe_freed") == SubjectName());
}

TEST_CASE("SubjectName: find never interns", "[subject_name]") {
    const size_t before = SubjectName::pool_size();
    SubjectName missing = SubjectName::find("subject_name_probe_never_interned");
    CHECK(missing == SubjectName());
    CHECK(SubjectName::pool_size() == before);
}

TEST_CASE("SubjectName: no name reads as empty text", "[subject_name]") {
    SubjectName none;
    SubjectName from_null(static_cast<const char*>(nullptr));
    CHECK(none.empty());
    CHECK(std::string(none.c_str()).empty());
    CHECK(from_null == none);
    SubjectName blank("");
    CHECK(blank.empty());
    CHECK(blank != none);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "SubjectDebugRegistry: reverse lookup outlives the caller's name string",
                 "[subject_name][subject_debug][registry]") {
    SubjectDebugRegistry& registry = SubjectDebugRegistry::instance();
    helix::Subject subject;
    helix::subject_init_int(subject, 0);
    const size_t before = SubjectName::pool_size();
    {
        std::string name = std::string("subject_name_probe_") + "dynamic";
        registry.register_subject(subject.get(), name, LV_SUBJECT_TYPE_INT, __FILE__, __LINE__);
    }
    CHECK(registry.lookup_by_name("subject_name_probe_dynamic") == subject.get());
    CHECK(SubjectName::pool_size() == before + 1);

    registry.unregister_subject(subject.get());
    CHECK(registry.lookup_by_name("subject_name_probe_dynamic") == nullptr);
    CHECK(SubjectName::pool_size() == before);
}

TEST_CASE_METHOD(LVGLTestFixture, "The publish helpers record a null name as empty",
                 "[subject_name][subject_debug][registry]") {
    helix::Subject plain;
    helix::Subject managed;
    SubjectManager manager;
    helix::subject_init_int(plain, 0);
    helix::subject_init_int(managed, 0);
    helix::publish_subject(plain.get(), nullptr, LV_SUBJECT_TYPE_INT, __FILE__, __LINE__);
    helix::publish_managed_subject(manager, managed.get(), nullptr, LV_SUBJECT_TYPE_INT, __FILE__,
                                   __LINE__);

    for (lv_subject_t* s : {plain.get(), managed.get()}) {
        const SubjectDebugInfo* info = SubjectDebugRegistry::instance().lookup(s);
        REQUIRE(info != nullptr);
        CHECK(info->name.empty());
    }
    SubjectDebugRegistry::instance().unregister_subject(plain.get());
}
