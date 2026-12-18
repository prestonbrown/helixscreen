// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_update_channel_effective.cpp
 * @brief The update channel followed is the stored one, beta features or not.
 *
 * Stable, Beta and Dev are all offered on every install (update_channel_rows.xml), so
 * get_channel() reads /update/channel as it is; only an unknown value falls back to
 * Stable. The mapping itself is pinned by tests/fixtures/update_channel_mapping.tsv.
 */

#include "../helix_test_fixture.h"
#include "config.h"
#include "system/update_checker.h"

#include <string>
#include <utility>

#include "../catch_amalgamated.hpp"

namespace {

/// Sets a config key for the duration of a test, then puts back what was there.
template <typename T> class ScopedConfigValue {
  public:
    ScopedConfigValue(std::string key, T value, T fallback) : key_(std::move(key)) {
        auto* cfg = helix::Config::get_instance();
        prev_ = cfg->get<T>(key_, fallback);
        cfg->set<T>(key_, value);
    }
    ~ScopedConfigValue() {
        helix::Config::get_instance()->set<T>(key_, prev_);
    }

  private:
    std::string key_;
    T prev_;
};

} // namespace

TEST_CASE_METHOD(HelixTestFixture, "A stored Dev update channel is followed without beta features",
                 "[update_checker][channel]") {
    ScopedConfigValue<bool> beta("/beta_features", false, false);
    ScopedConfigValue<int> chan("/update/channel", 2, 0);
    auto& checker = UpdateChecker::instance();
    CHECK(checker.get_channel() == UpdateChecker::UpdateChannel::Dev);
    CHECK(std::string(UpdateChecker::channel_name(checker.get_channel())) == "dev");
}
