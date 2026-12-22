// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "tips_manager.h"

#include <algorithm>
#include <fstream>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

// PID-unique paths keep parallel test shards apart.
class TipsManagerTestFixture {
  protected:
    const std::string test_tips_file =
        "/tmp/test_printing_tips_" + std::to_string(getpid()) + ".json";

  public:
    TipsManagerTestFixture() {
        write(R"({"version": "1.0.0-test", "categories": {
            "first": {"name": "First", "tips": [
                {"id": "tip-001", "title": "Test Tip 1", "content": "One"}]},
            "second": {"name": "Second", "tips": [
                {"id": "tip-002", "title": "Test Tip 2", "content": "Two"}]}}})");
    }
    // The file is removed however a case ends.
    ~TipsManagerTestFixture() {
        remove(test_tips_file.c_str());
    }

  protected:
    void write(const char* json) {
        std::ofstream(test_tips_file) << json;
    }
};

TEST_CASE_METHOD(TipsManagerTestFixture, "TipsManager: init() takes a tips database or refuses it",
                 "[ui][init]") {
    TipsManager* mgr = TipsManager::get_instance();
    REQUIRE(mgr->init(test_tips_file));
    REQUIRE(mgr->get_total_tips() == 2);
    REQUIRE(mgr->get_version() == "1.0.0-test");
    auto titles = mgr->get_all_titles();
    std::sort(titles.begin(), titles.end());
    CHECK(titles == std::vector<std::string>{"Test Tip 1", "Test Tip 2"});

    // FIXED_TMP_OK: read-only input: the file does not exist
    CHECK_FALSE(mgr->init("/tmp/nonexistent_tips.json"));
    write(R"({"invalid": "json", "missing": ["categories"]})");
    CHECK_FALSE(mgr->init(test_tips_file));
    write(R"({"version": "1.0.0", "categories": {}})");
    REQUIRE(mgr->init(test_tips_file));
    CHECK(mgr->get_total_tips() == 0);
}

TEST_CASE_METHOD(TipsManagerTestFixture,
                 "TipsManager: get_random_unique_tip() resets after exhaustion", "[ui][unique]") {
    TipsManager* mgr = TipsManager::get_instance();
    REQUIRE(mgr->init(test_tips_file));

    const std::string first = mgr->get_random_unique_tip().id;
    const std::string second = mgr->get_random_unique_tip().id;
    REQUIRE_FALSE(first.empty());
    REQUIRE_FALSE(second.empty());
    CHECK(first != second);
    // Every tip shown: the next call starts over.
    CHECK_FALSE(mgr->get_random_unique_tip().id.empty());
}
