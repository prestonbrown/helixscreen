// SPDX-License-Identifier: GPL-3.0-or-later

#include "../helix_test_fixture.h"
#include "app_constants.h"
#include "config.h"
#include "system/config_trust.h"
#include "system/update_checker.h"
#include "test_helpers/unique_temp_dir.h"

#include <fstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#include "../catch_amalgamated.hpp"

namespace {

// Points the trusted update-URL file at a scratch state dir so the tests see
// real ownership/mode state and never the developer machine's
// /var/lib/helixscreen.
class StateDirGuard {
  public:
    StateDirGuard()
        : prev_(helix::app_constants::update::detail::state_dir_ref()),
          dir_(helix::test::unique_temp_dir("helix_ct_state")) {
        std::filesystem::create_directories(dir_);
        // The trust gate refuses update_urls.json in a group/world-writable
        // directory, so pin the mode rather than trusting the umask.
        REQUIRE(::chmod(dir_.c_str(), 0755) == 0);
        helix::app_constants::update::detail::state_dir_ref() = dir_;
    }
    ~StateDirGuard() {
        helix::app_constants::update::detail::state_dir_ref() = prev_;
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }
    const std::string& dir() const {
        return dir_;
    }
    std::string file() const {
        return dir_ + "/update_urls.json";
    }
    void write(const std::string& body, mode_t mode) {
        std::ofstream f(file(), std::ios::trunc);
        f << body;
        f.close();
        REQUIRE(chmod(file().c_str(), mode) == 0);
    }

  private:
    std::string prev_;
    std::string dir_;
};

// /var/tmp is outside the rule's /tmp and /var/log roots, so a scratch dir
// there isolates the install-root branch of log_path_allowed.
class InstallRootGuard {
  public:
    InstallRootGuard()
        : prev_(helix::config_trust::detail::install_root_override_ref()),
          dir_("/var/tmp/helix_ct_root_" + helix::test::unique_suffix()) {
        std::filesystem::create_directories(dir_);
        REQUIRE(chmod(dir_.c_str(), 0755) == 0);
        helix::config_trust::detail::install_root_override_ref() = dir_;
    }
    ~InstallRootGuard() {
        helix::config_trust::detail::install_root_override_ref() = prev_;
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }
    const std::string& dir() const {
        return dir_;
    }

  private:
    std::string prev_;
    std::string dir_;
};

} // namespace

TEST_CASE("config_trust: update_urls.json is read only from a locked file and directory",
          "[config-trust][update]") {
    struct Row {
        const char* name;
        mode_t file_mode; // 0: no file
        mode_t dir_mode;
        bool read;
    };
    const Row row = GENERATE(Row{"absent", 0, 0755, false}, Row{"locked", 0644, 0755, true},
                             Row{"group-writable file", 0664, 0755, false},
                             Row{"world-writable file", 0666, 0755, false},
                             Row{"loose directory", 0644, 0777, false});
    CAPTURE(row.name);
    StateDirGuard guard;
    if (row.file_mode != 0) {
        guard.write("{\"r2_url\": \"https://mirror.example.com/rel\", \"dev_url\": "
                    "\"https://dev.example.com\"}",
                    row.file_mode);
    }
    REQUIRE(::chmod(guard.dir().c_str(), row.dir_mode) == 0);
    const helix::config_trust::UpdateUrls urls = helix::config_trust::read_update_urls();
    CHECK(urls.r2_url == (row.read ? "https://mirror.example.com/rel" : ""));
    CHECK(urls.dev_url == (row.read ? "https://dev.example.com" : ""));
}

TEST_CASE("config_trust: update_urls.json takes only string URLs from a JSON object",
          "[config-trust][update]") {
    struct Row {
        const char* body;
        const char* dev_url;
    };
    const Row rows[] = {
        {"[\"https://mirror.example.com\"]", ""},
        {"{\"r2_url\": \"https://mirror.example.com\"", ""},
        {"{\"r2_url\": 1, \"dev_url\": true}", ""},
        {"{\"r2_url\": 1, \"dev_url\": \"https://dev.example.com\"}", "https://dev.example.com"},
    };
    StateDirGuard guard;
    for (const Row& row : rows) {
        CAPTURE(row.body);
        guard.write(row.body, 0644);
        const helix::config_trust::UpdateUrls urls = helix::config_trust::read_update_urls();
        CHECK(urls.r2_url.empty());
        CHECK(urls.dev_url == row.dev_url);
    }
}

TEST_CASE_METHOD(HelixTestFixture, "config trust: update URLs are not read from settings.json",
                 "[config-trust][update]") {
    StateDirGuard guard;
    auto* config = helix::Config::get_instance();
    config->set<std::string>("/update/r2_url", "https://mirror.example.com/rel");
    config->set<std::string>("/update/dev_url", "https://dev.example.com");
    REQUIRE(UpdateChecker::effective_r2_base_url() ==
            std::string(UpdateChecker::kDefaultR2BaseUrl));
    const helix::config_trust::UpdateUrls urls = helix::config_trust::read_update_urls();
    REQUIRE(urls.dev_url.empty());
    REQUIRE(urls.r2_url.empty());
}

TEST_CASE_METHOD(HelixTestFixture, "UpdateChecker: trusted update_urls.json overrides r2 base",
                 "[config-trust][update]") {
    StateDirGuard guard;
    guard.write("{\"r2_url\": \"https://mirror.example.com/rel///\"}", 0644);
    REQUIRE(UpdateChecker::effective_r2_base_url() == "https://mirror.example.com/rel");
}

TEST_CASE("config_trust: log path roots", "[config-trust][log-path]") {
    // FIXED_TMP_OK: read-only input: log_path_allowed only compares the string
    REQUIRE(helix::config_trust::log_path_allowed("/tmp/helix-screen.log"));
    REQUIRE(helix::config_trust::log_path_allowed("/var/log/helix-screen.log"));
    REQUIRE_FALSE(helix::config_trust::log_path_allowed("helix-screen.log"));
    // FIXED_TMP_OK: read-only input: log_path_allowed only compares the string
    REQUIRE_FALSE(helix::config_trust::log_path_allowed("/tmp/helix-screen.txt"));
    // FIXED_TMP_OK: read-only input: log_path_allowed only compares the string
    REQUIRE_FALSE(helix::config_trust::log_path_allowed("/tmp/../etc/helix-screen.log"));
    // FIXED_TMP_OK: read-only input: log_path_allowed only compares the string
    REQUIRE_FALSE(helix::config_trust::log_path_allowed("/tmp/./helix-screen.log"));
    REQUIRE_FALSE(helix::config_trust::log_path_allowed("/proc/helix-screen.log"));
    // Short values must be refused, never throw: a 2-3 char path wraps the
    // ".log" suffix arithmetic and would boot-loop the app.
    REQUIRE_FALSE(helix::config_trust::log_path_allowed(""));
    REQUIRE_FALSE(helix::config_trust::log_path_allowed("/ab"));
    REQUIRE_FALSE(helix::config_trust::log_path_allowed("/.log"));
}

TEST_CASE("config_trust: log path subdirectory must be owner-locked", "[config-trust][log-path]") {
    const std::string dir = "/tmp/helix_ct_sub_" + helix::test::unique_suffix();
    std::filesystem::create_directories(dir);
    REQUIRE(chmod(dir.c_str(), 0755) == 0);
    REQUIRE(helix::config_trust::log_path_allowed(dir + "/helix-screen.log"));
    REQUIRE(chmod(dir.c_str(), 0777) == 0);
    REQUIRE_FALSE(helix::config_trust::log_path_allowed(dir + "/helix-screen.log"));
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("config_trust: log path may sit in the install dir", "[config-trust][log-path]") {
    InstallRootGuard guard;
    const std::string sub = guard.dir() + "/logs";
    std::filesystem::create_directories(sub);
    REQUIRE(chmod(sub.c_str(), 0755) == 0);
    REQUIRE(helix::config_trust::log_path_allowed(guard.dir() + "/helix-screen.log"));
    REQUIRE(helix::config_trust::log_path_allowed(sub + "/helix-screen.log"));
    REQUIRE(chmod(sub.c_str(), 0777) == 0);
    REQUIRE_FALSE(helix::config_trust::log_path_allowed(sub + "/helix-screen.log"));
}

TEST_CASE("config_trust: an existing log path must be a single-link regular file",
          "[config-trust][log-path]") {
    const std::string dir = "/tmp/helix_ct_hard_" + helix::test::unique_suffix();
    std::filesystem::create_directories(dir);
    // 0755 so only the link, not a loose parent, can be the refusing condition.
    REQUIRE(chmod(dir.c_str(), 0755) == 0);
    const std::string log = dir + "/helix-screen.log";
    { std::ofstream f(log); }
    REQUIRE(chmod(log.c_str(), 0644) == 0);
    REQUIRE(helix::config_trust::log_path_allowed(log));

    std::error_code ec;
    std::filesystem::create_symlink(log, dir + "/link.log", ec);
    REQUIRE_FALSE(ec);
    REQUIRE_FALSE(helix::config_trust::log_path_allowed(dir + "/link.log"));

    // A second name for the same inode means an attacker can still reach the
    // file the app appends to as root.
    std::filesystem::create_hard_link(log, dir + "/twin.log", ec);
    REQUIRE_FALSE(ec);
    REQUIRE_FALSE(helix::config_trust::log_path_allowed(log));
    REQUIRE_FALSE(helix::config_trust::log_path_allowed(dir + "/twin.log"));
    std::filesystem::remove_all(dir, ec);
}
