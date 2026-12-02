// SPDX-License-Identifier: GPL-3.0-or-later

// The update checker trusts a channel manifest only once its minisign signature verifies
// (docs/devel/RELEASE_SIGNING.md). Fixtures: tests/fixtures/release_signing/README.md.

#include "../test_helpers/loopback_http_server.h"
#include "../test_helpers/minisign_test_key.h"
#include "../test_helpers/scoped_update_urls.h"
#include "../test_helpers/update_checker_test_access.h"
#include "config.h"
#include "system/update_checker.h"

#include <atomic>
#include <chrono>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

std::string fixture(const std::string& name) {
    std::string src = __FILE__;
    const auto pos = src.rfind("/tests/unit/");
    const std::string path = (pos != std::string::npos ? src.substr(0, pos) + "/" : "") +
                             "tests/fixtures/release_signing/" + name;
    std::ifstream f(path, std::ios::binary);
    INFO("unreadable: " << path);
    REQUIRE(f.good());
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

std::string test_key(const std::string& pub_file = "test.pub") {
    const std::string pub = fixture(pub_file);
    const auto first = pub.find('\n');
    return pub.substr(first + 1, pub.find('\n', first + 1) - first - 1);
}

// The fixtures are signed for the dev channel by the test key, which stands in for the release
// key; no dev key.
helix::release_signature::ChannelKeys test_keys(const std::string& release) {
    return {release, ""};
}

const std::vector<std::string> kPi{"pi"};
constexpr const char* kPiZipSha =
    "0000000000000000000000000000000000000000000000000000000000000001";

} // namespace

TEST_CASE("signed manifest: a good signature yields a verified, installable release",
          "[update_checker][signature]") {
    UpdateChecker::ReleaseInfo info;
    std::string error;
    const std::string key = test_key();
    REQUIRE(helix::parse_signed_release_manifest(fixture("manifest.json"), 200,
                                                 fixture("good.minisig"), "dev", test_keys(key),
                                                 info, error, kPi));
    CHECK(info.version == "99.0.0");
    CHECK(info.sha256 == kPiZipSha);
    CHECK(info.signature_verified);
    CHECK(helix::release_is_verified(info));
}

TEST_CASE("signed manifest: unsigned or badly signed manifests are refused untouched",
          "[update_checker][signature]") {
    const std::string manifest = fixture("manifest.json");
    UpdateChecker::ReleaseInfo info;
    info.version = "sentinel";
    std::string error;
    const std::string key = test_key();
    const auto keys = test_keys(key);

    SECTION("no signature served") {
        CHECK_FALSE(helix::parse_signed_release_manifest(manifest, 404, "Not Found", "dev", keys,
                                                         info, error, kPi));
        CHECK(error.find("not signed") != std::string::npos);
    }
    SECTION("signature unreachable") {
        CHECK_FALSE(
            helix::parse_signed_release_manifest(manifest, 0, "", "dev", keys, info, error, kPi));
    }
    SECTION("manifest changed after signing") {
        std::string tampered = manifest;
        tampered.replace(tampered.find(kPiZipSha), 64, std::string(64, 'f'));
        CHECK_FALSE(helix::parse_signed_release_manifest(tampered, 200, fixture("good.minisig"),
                                                         "dev", keys, info, error, kPi));
        CHECK(error.find("signature refused") != std::string::npos);
    }
    SECTION("signed by another key") {
        CHECK_FALSE(helix::parse_signed_release_manifest(manifest, 200, fixture("other.minisig"),
                                                         "dev", keys, info, error, kPi));
    }
    SECTION("legacy signature") {
        CHECK_FALSE(helix::parse_signed_release_manifest(manifest, 200, fixture("legacy.minisig"),
                                                         "dev", keys, info, error, kPi));
    }
    SECTION("signed for another channel") {
        CHECK_FALSE(helix::parse_signed_release_manifest(manifest, 200, fixture("good.minisig"),
                                                         "stable", keys, info, error, kPi));
        CHECK(error.find("another channel") != std::string::npos);
    }
    CHECK(info.version == "sentinel");
    CHECK_FALSE(info.signature_verified);
}

TEST_CASE("signed manifest: a release is installable only when signed and hashed",
          "[update_checker][signature]") {
    // A GitHub-API release parses with no signature and no hash: it may announce, never install.
    UpdateChecker::ReleaseInfo github;
    std::string error;
    REQUIRE(helix::parse_github_release(
        R"({"tag_name":"v99.0.0","assets":[{"name":"helixscreen-pi.zip",)"
        R"("browser_download_url":"https://github.com/x/helixscreen-pi.zip"}]})",
        github, error, kPi));
    REQUIRE_FALSE(github.download_url.empty());
    CHECK_FALSE(helix::release_is_verified(github));

    // A signed manifest with no asset for this board carries no hash to check against.
    UpdateChecker::ReleaseInfo no_asset;
    const std::string key = test_key();
    REQUIRE(helix::parse_signed_release_manifest(fixture("manifest.json"), 200,
                                                 fixture("good.minisig"), "dev", test_keys(key),
                                                 no_asset, error, {"k2"}));
    REQUIRE(no_asset.signature_verified);
    CHECK_FALSE(helix::release_is_verified(no_asset));
}

TEST_CASE("update check verifies the served manifest's signature end to end",
          "[update_checker][signature][slow]") {
    std::string served_manifest = fixture("manifest.json");
    std::string served_sig;
    std::atomic<int> sig_requests{0};
    helix::test::LoopbackHttpServer server;
    server.service().GET("/manifest.json", [&served_manifest](HttpRequest*, HttpResponse* resp) {
        return resp->String(served_manifest);
    });
    server.service().GET("/manifest.json.minisig", [&](HttpRequest*, HttpResponse* resp) {
        ++sig_requests;
        if (served_sig.empty()) {
            resp->status_code = HTTP_STATUS_NOT_FOUND;
            return 404;
        }
        return resp->String(served_sig);
    });
    REQUIRE(server.start());

    auto* config = helix::Config::get_instance();
    config->set<int>("/update/channel", 2); // Dev: reads dev_url and skips the rate limiter
    helix::test::ScopedUpdateUrls urls("helix_sig_check", R"({"dev_url": ")" + server.url("/") +
                                                              R"(", "release_pubkey": ")" +
                                                              test_key() + R"("})");

    auto& checker = UpdateChecker::instance();
    checker.init();
    checker.clear_cache();

    auto run_check = [&checker]() {
        checker.check_for_updates(nullptr);
        for (int i = 0; i < 8000 && checker.get_status() == UpdateChecker::Status::Checking; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return checker.get_status();
    };

    SECTION("a good signature offers the update") {
        served_sig = fixture("good.minisig");
        REQUIRE(run_check() == UpdateChecker::Status::UpdateAvailable);
        const auto cached = checker.get_cached_update();
        REQUIRE(cached);
        CHECK(helix::release_is_verified(*cached));
    }
    SECTION("no signature is an error, not an update") {
        REQUIRE(run_check() == UpdateChecker::Status::Error);
        CHECK(checker.get_error_message().find("not signed") != std::string::npos);
        CHECK_FALSE(checker.get_cached_update());
    }
    SECTION("a signature by another key is an error") {
        served_sig = fixture("other.minisig");
        REQUIRE(run_check() == UpdateChecker::Status::Error);
        CHECK(checker.get_error_message().find("signature refused") != std::string::npos);
        CHECK_FALSE(checker.get_cached_update());
    }
    SECTION("a manifest over 4 MiB is refused before its signature is asked for") {
        served_manifest = fixture("manifest.json") + std::string(4u << 20, ' ');
        served_sig = fixture("good.minisig");
        REQUIRE(run_check() == UpdateChecker::Status::Error);
        CHECK(checker.get_error_message().find("too large") != std::string::npos);
        CHECK(sig_requests == 0);
        CHECK_FALSE(checker.get_cached_update());
    }
    checker.shutdown();
}

TEST_CASE("update check holds each published channel to its own signed channel",
          "[update_checker][signature][slow]") {
    // R2 serves a manifest signed for dev on every channel path; stable and beta must refuse it
    // as made for another channel, which only holds when each fetch names its own channel.
    helix::test::LoopbackHttpServer server;
    for (const char* channel : {"stable", "beta"}) {
        server.service().GET((std::string("/") + channel + "/manifest.json").c_str(),
                             [](HttpRequest*, HttpResponse* resp) {
                                 return resp->String(fixture("manifest.json"));
                             });
        server.service().GET(
            (std::string("/") + channel + "/manifest.json.minisig").c_str(),
            [](HttpRequest*, HttpResponse* resp) { return resp->String(fixture("good.minisig")); });
    }
    REQUIRE(server.start());

    helix::test::ScopedUpdateUrls urls("helix_sig_channel", R"({"r2_url": ")" + server.url("/") +
                                                                R"(", "release_pubkey": ")" +
                                                                test_key() + R"("})");
    auto* config = helix::Config::get_instance();
    auto& checker = UpdateChecker::instance();
    checker.init();

    auto run_check = [&checker]() {
        checker.clear_cache();
        UpdateCheckerTestAccess::reset_rate_limit(checker);
        checker.check_for_updates(nullptr);
        for (int i = 0; i < 8000 && checker.get_status() == UpdateChecker::Status::Checking; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return checker.get_status();
    };

    SECTION("stable") {
        config->set<int>("/update/channel", 0);
        REQUIRE(run_check() == UpdateChecker::Status::Error);
        CHECK(checker.get_error_message().find("another channel") != std::string::npos);
        CHECK_FALSE(checker.get_cached_update());
    }
    SECTION("beta") {
        config->set<int>("/update/channel", 1);
        REQUIRE(run_check() == UpdateChecker::Status::Error);
        CHECK(checker.get_error_message().find("another channel") != std::string::npos);
        CHECK_FALSE(checker.get_cached_update());
    }
    checker.shutdown();
}

TEST_CASE("a Beta check offers the stable release when it is newer than the beta manifest",
          "[update_checker][signature][slow][2205]") {
    // Beta serves 1.0.0, older than this build; stable serves 99.0.0. Read alone, the beta
    // manifest offers a downgrade; read with stable, the check offers 99.0.0 as an update.
    helix::test::LoopbackHttpServer server;
    for (const std::string channel : {"stable", "beta"}) {
        server.service().GET(("/" + channel + "/manifest.json").c_str(),
                             [channel](HttpRequest*, HttpResponse* resp) {
                                 return resp->String(fixture(channel + "_manifest.json"));
                             });
        server.service().GET(("/" + channel + "/manifest.json.minisig").c_str(),
                             [channel](HttpRequest*, HttpResponse* resp) {
                                 return resp->String(fixture(channel + "_manifest.minisig"));
                             });
    }
    REQUIRE(server.start());

    helix::test::ScopedUpdateUrls urls("helix_beta_reads_stable",
                                       R"({"r2_url": ")" + server.url("/") +
                                           R"(", "release_pubkey": ")" + test_key("channels.pub") +
                                           R"("})");
    auto* config = helix::Config::get_instance();
    config->set<int>("/update/channel", 1);
    auto& checker = UpdateChecker::instance();
    checker.init();
    checker.clear_cache();
    UpdateCheckerTestAccess::reset_rate_limit(checker);
    checker.check_for_updates(nullptr);
    for (int i = 0; i < 8000 && checker.get_status() == UpdateChecker::Status::Checking; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    INFO(checker.get_error_message());
    REQUIRE(checker.get_status() == UpdateChecker::Status::UpdateAvailable);
    const auto cached = checker.get_cached_update();
    REQUIRE(cached);
    CHECK(cached->version == "99.0.0");
    CHECK_FALSE(cached->is_downgrade);
    CHECK(helix::release_is_verified(*cached));
    checker.shutdown();
}

namespace {

constexpr const char* kGithubV99 =
    "https://github.com/prestonbrown/helixscreen/releases/download/v99.0.0/release-manifest.json";
constexpr const char* kPiGithubZipSha =
    "0000000000000000000000000000000000000000000000000000000000000002";

// What the GitHub releases API answers for v99.0.0: a version and a zip, no signature, no hash.
UpdateChecker::ReleaseInfo github_api_release(const std::string& tag = "v99.0.0") {
    UpdateChecker::ReleaseInfo info;
    std::string error;
    REQUIRE(helix::parse_github_release(
        R"({"tag_name":")" + tag +
            R"(","assets":[{"name":"helixscreen-pi.zip",)"
            R"("browser_download_url":"https://github.com/x/helixscreen-pi.zip"}]})",
        info, error, kPi));
    return info;
}

// A GitHub stand-in serving @p files by exact URL, 404 for anything else, recording each URL
// and the size limit it was asked with. A file over its limit fails as the real fetch does.
struct FakeGithub {
    std::map<std::string, std::string> files;
    std::vector<std::string> requested;
    std::map<std::string, size_t> limits;

    helix::HttpGet get() {
        return [this](const std::string& url, size_t max_bytes) -> helix::HttpGetResult {
            requested.push_back(url);
            limits[url] = max_bytes;
            const auto it = files.find(url);
            if (it == files.end())
                return {404, "Not Found"};
            if (it->second.size() > max_bytes)
                return {0, "", true};
            return {200, it->second};
        };
    }

    void serve(const std::string& manifest, const std::string& sig,
               const std::string& url = kGithubV99) {
        files[url] = manifest;
        files[url + ".minisig"] = sig;
    }
};

// The key that signed the release_manifest fixtures, standing in for the release key. The
// string outlives every ChannelKeys viewing it.
helix::release_signature::ChannelKeys release_keys() {
    static const std::string key = test_key("release.pub");
    return test_keys(key);
}

} // namespace

TEST_CASE("GitHub fallback: a release's signed manifest makes it installable",
          "[update_checker][signature][2237]") {
    FakeGithub github;
    github.serve(fixture("release_manifest.json"), fixture("release_manifest.minisig"));

    for (const char* channel : {"stable", "beta"}) {
        CAPTURE(channel);
        const auto info = helix::verify_github_fallback_release(
            github_api_release(), "1.0.0", channel, github.get(), release_keys(), kPi);
        CHECK(info.signature_verified);
        CHECK(info.sha256 == kPiGithubZipSha);
        CHECK(info.download_url ==
              "https://github.com/prestonbrown/helixscreen/releases/download/v99.0.0/"
              "helixscreen-pi.zip");
        const auto outcome = helix::decide_check_outcome("1.0.0", info, kPi);
        CHECK(outcome.status == UpdateChecker::Status::UpdateAvailable);
        CHECK(outcome.refusal == helix::CheckRefusal::None);
    }
    CHECK(github.requested.front() == kGithubV99);
    CHECK(github.limits ==
          std::map<std::string, size_t>{{kGithubV99, 4u << 20},
                                        {std::string(kGithubV99) + ".minisig", 1024}});
}

TEST_CASE("GitHub fallback: a release without a good signed manifest stays refused",
          "[update_checker][signature][2237]") {
    FakeGithub github;
    const std::string manifest = fixture("release_manifest.json");
    std::string channel = "stable";
    const std::string other_key = test_key();
    auto keys = release_keys();

    SECTION("no manifest on the release (published before #2237)") {}
    SECTION("manifest without a signature") {
        github.files[kGithubV99] = manifest;
    }
    SECTION("signed for the dev channel only") {
        github.serve(manifest, fixture("release_manifest_dev.minisig"));
    }
    SECTION("signed for stable and beta, checked on dev") {
        github.serve(manifest, fixture("release_manifest.minisig"));
        channel = "dev";
    }
    SECTION("signed for another release") {
        github.serve(manifest, fixture("release_manifest_other_tag.minisig"));
    }
    SECTION("signed for this tag over a manifest describing another release") {
        github.serve(fixture("release_manifest_v98.json"), fixture("release_manifest_v98.minisig"));
    }
    SECTION("sha256 changed after signing") {
        std::string tampered = manifest;
        const auto pos = tampered.find(kPiGithubZipSha);
        REQUIRE(pos != std::string::npos);
        tampered.replace(pos, 64, std::string(64, 'f'));
        github.serve(tampered, fixture("release_manifest.minisig"));
    }
    SECTION("signed by a key this build does not trust") {
        github.serve(manifest, fixture("release_manifest.minisig"));
        keys = test_keys(other_key);
    }
    SECTION("an oversized signature") {
        github.serve(manifest, fixture("release_manifest.minisig") + std::string(1100, '\n'));
    }

    const auto info = helix::verify_github_fallback_release(github_api_release(), "1.0.0", channel,
                                                            github.get(), keys, kPi);
    CHECK_FALSE(info.signature_verified);
    CHECK(info.sha256.empty());
    const auto outcome = helix::decide_check_outcome("1.0.0", info, kPi);
    CHECK(outcome.status == UpdateChecker::Status::Error);
    CHECK(outcome.refusal == helix::CheckRefusal::Unverified);
}

TEST_CASE("GitHub fallback: a dev-key release manifest vouches on the dev channel only",
          "[update_checker][signature]") {
    static const std::string release_key = test_key("release.pub");
    static const std::string dev_key = test_key("dev.pub");
    const helix::release_signature::ChannelKeys keys{release_key, dev_key};
    const auto check = [&keys](const char* sig, const char* channel) {
        FakeGithub github;
        github.serve(fixture("release_manifest.json"), fixture(sig));
        return helix::verify_github_fallback_release(github_api_release(), "1.0.0", channel,
                                                     github.get(), keys, kPi)
            .signature_verified;
    };
    CHECK(check("release_manifest_devkey.minisig", "dev"));
    CHECK(check("release_manifest_devkey_stable.minisig", "dev"));
    for (const char* channel : {"stable", "beta"}) {
        CAPTURE(channel);
        CHECK_FALSE(check("release_manifest_devkey.minisig", channel));
        // The dev key naming stable and beta in its comment buys it nothing there.
        CHECK_FALSE(check("release_manifest_devkey_stable.minisig", channel));
    }
}

TEST_CASE("the Dev channel's GitHub answer is the newest prerelease", "[update_checker]") {
    const auto release = [](const std::string& tag, bool prerelease, bool draft = false) {
        return R"({"tag_name":")" + tag + R"(","prerelease":)" + (prerelease ? "true" : "false") +
               R"(,"draft":)" + (draft ? "true" : "false") +
               R"(,"assets":[{"name":"helixscreen-pi.zip","browser_download_url":"https://github.com/x/)" +
               tag + R"(/helixscreen-pi.zip"}]})";
    };
    UpdateChecker::ReleaseInfo info;
    std::string error;
    SECTION("alphas and betas of every line, a newer stable and a newer draft") {
        const std::string list =
            "[" + release("v99.0.0", false) + "," + release("v1.3.0-alpha.2", true) + "," +
            release("v1.3.0-alpha.10", true) + "," + release("v1.2.0-beta.1", true) + "," +
            release("v1.4.0-alpha.1", true, true) + "]";
        REQUIRE(helix::parse_github_dev_release(list, info, error, kPi));
        CHECK(info.tag_name == "v1.3.0-alpha.10");
    }
    SECTION("no prerelease at all") {
        CHECK_FALSE(helix::parse_github_dev_release("[" + release("v1.1.1", false) + "]", info,
                                                    error, kPi));
    }
}

TEST_CASE("a Dev check reads GitHub when the dev manifest cannot be reached",
          "[update_checker][signature][slow]") {
    // An alpha older than this build, so no release manifest is looked up on github.com.
    helix::test::LoopbackHttpServer github;
    github.service().GET("/releases", [](HttpRequest*, HttpResponse* resp) {
        return resp->String(
            R"([{"tag_name":"v0.0.1-alpha.1","prerelease":true,"draft":false,"assets":[)"
            R"({"name":"helixscreen-pi.zip","browser_download_url":"https://github.com/x/p.zip"}]}])");
    });
    REQUIRE(github.start());
    helix::test::ScopedUpdateUrls urls("helix_dev_github", R"({"r2_url": "http://127.0.0.1:1"})");
    auto* config = helix::Config::get_instance();
    config->set<int>("/update/channel", 2);

    auto& checker = UpdateChecker::instance();
    checker.init();
    checker.clear_cache();
    UpdateCheckerTestAccess::reset_rate_limit(checker);
    UpdateCheckerTestAccess::set_github_releases_url(checker, github.url("/releases"));
    std::optional<UpdateChecker::ReleaseInfo> seen;
    checker.check_for_updates(
        [&seen](UpdateChecker::Status, std::optional<UpdateChecker::ReleaseInfo> info) {
            seen = std::move(info);
        });
    for (int i = 0; i < 8000 && checker.get_status() == UpdateChecker::Status::Checking; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    helix::ui::UpdateQueue::instance().drain();

    INFO(checker.get_error_message());
    REQUIRE(seen);
    CHECK(seen->version == "0.0.1-alpha.1");
    CHECK_FALSE(seen->signature_verified);
    UpdateCheckerTestAccess::set_github_releases_url(checker, "");
    checker.shutdown();
}

TEST_CASE("GitHub fallback: a release's manifest is never used for another tag",
          "[update_checker][signature][2237]") {
    // The API names v98.0.0, and the v98.0.0 download serves v99.0.0's signed manifest.
    FakeGithub github;
    github.serve(fixture("release_manifest.json"), fixture("release_manifest.minisig"),
                 "https://github.com/prestonbrown/helixscreen/releases/download/v98.0.0/"
                 "release-manifest.json");
    const auto info = helix::verify_github_fallback_release(
        github_api_release("v98.0.0"), "1.0.0", "stable", github.get(), release_keys(), kPi);
    CHECK_FALSE(info.signature_verified);
    CHECK(info.version == "98.0.0");
}

TEST_CASE("GitHub fallback: a release not newer than the install is never looked up",
          "[update_checker][signature][2237]") {
    // Every release keeps its signed manifest; vouching for an older one would let whoever
    // steers the API offer any past release as a downgrade.
    FakeGithub github;
    github.serve(fixture("release_manifest.json"), fixture("release_manifest.minisig"));
    for (const char* installed : {"99.0.0", "100.0.0"}) {
        CAPTURE(installed);
        const auto info = helix::verify_github_fallback_release(
            github_api_release(), installed, "stable", github.get(), release_keys(), kPi);
        CHECK_FALSE(info.signature_verified);
    }
    CHECK(github.requested.empty());
}

TEST_CASE("GitHub fallback: the manifest URL is built from a release tag only",
          "[update_checker][signature][2237]") {
    CHECK(helix::github_release_asset_url("v1.2.0-beta.3", "release-manifest.json") ==
          "https://github.com/prestonbrown/helixscreen/releases/download/v1.2.0-beta.3/"
          "release-manifest.json");
    for (const char* tag : {"", "1.2.0", "v1.2.0/../../evil", "v1.2.0?x=1", "vnext", "v1.2.0+b1"}) {
        CAPTURE(tag);
        CHECK(helix::github_release_asset_url(tag, "release-manifest.json").empty());
    }
}

TEST_CASE("a release file on the CDN has its GitHub copy as a mirror", "[update_checker]") {
    const std::string r2 = "https://releases.helixscreen.org";
    CHECK(helix::release_mirror_url(r2 + "/releases/v1.1.1/helixscreen-pi.zip", r2, "v1.1.1") ==
          "https://github.com/prestonbrown/helixscreen/releases/download/v1.1.1/"
          "helixscreen-pi.zip");
    CHECK(helix::release_mirror_url(r2 + "/releases/v1.2.0-alpha.4/helixscreen-k1.zip", r2,
                                    "v1.2.0-alpha.4") ==
          "https://github.com/prestonbrown/helixscreen/releases/download/v1.2.0-alpha.4/"
          "helixscreen-k1.zip");

    SECTION("a file anywhere else has none") {
        for (const std::string& url :
             {std::string("https://dev.example.com/releases/v1.1.1/helixscreen-pi.zip"),
              r2 + "/releases/v1.1.0/helixscreen-pi.zip", r2 + "/beta/helixscreen-pi.zip",
              r2 + "/releases/v1.1.1/", r2 + "/releases/v1.1.1/sub/helixscreen-pi.zip",
              r2 + "/releases/v1.1.1/helixscreen-pi.zip?x=1",
              r2 + "/releases/v1.1.1/../v1.0.0/helixscreen-pi.zip", r2 + "/releases/v1.1.1/..",
              r2 + "/releases/v1.1.1/.", r2 + "/releases/v1.1.1/.hidden.zip"}) {
            CAPTURE(url);
            CHECK(helix::release_mirror_url(url, r2, "v1.1.1").empty());
        }
    }
    SECTION("nor without a CDN or a release tag") {
        CHECK(helix::release_mirror_url(r2 + "/releases/v1.1.1/helixscreen-pi.zip", "", "v1.1.1")
                  .empty());
        CHECK(helix::release_mirror_url(r2 + "/releases//helixscreen-pi.zip", r2, "").empty());
        CHECK(helix::release_mirror_url(r2 + "/releases/latest/helixscreen-pi.zip", r2, "latest")
                  .empty());
    }
}

TEST_CASE("a download tries the mirror only after the first source fails", "[update_checker]") {
    std::vector<std::string> tried;
    std::map<std::string, size_t> sizes;
    const auto download = [&](const std::string& url) {
        tried.push_back(url);
        return sizes[url];
    };
    const auto never = [] { return false; };
    std::string used;

    SECTION("the first source answers") {
        sizes = {{"cdn", 100}, {"mirror", 200}};
        CHECK(helix::download_first_available({"cdn", "mirror"}, download, never, &used) == 100);
        CHECK(tried == std::vector<std::string>{"cdn"});
        CHECK(used == "cdn");
    }
    SECTION("the first source fails") {
        sizes = {{"cdn", 0}, {"mirror", 200}};
        CHECK(helix::download_first_available({"cdn", "mirror"}, download, never, &used) == 200);
        CHECK(tried == std::vector<std::string>{"cdn", "mirror"});
        CHECK(used == "mirror");
    }
    SECTION("every source fails, or there is no mirror") {
        CHECK(helix::download_first_available({"cdn", "mirror"}, download, never) == 0);
        CHECK(tried == std::vector<std::string>{"cdn", "mirror"});
        tried.clear();
        CHECK(helix::download_first_available({"cdn", ""}, download, never) == 0);
        CHECK(tried == std::vector<std::string>{"cdn"});
    }
    SECTION("a cancel after the first failure stops it") {
        bool cancelled = false;
        const auto failing_then_cancel = [&](const std::string& url) {
            tried.push_back(url);
            cancelled = true;
            return size_t{0};
        };
        CHECK(helix::download_first_available({"cdn", "mirror"}, failing_then_cancel,
                                              [&] { return cancelled; }) == 0);
        CHECK(tried == std::vector<std::string>{"cdn"});
    }
}

TEST_CASE(
    "GitHub fallback: a release manifest over 4 MiB is refused unread, with no signature fetch",
    "[update_checker][signature][2237][2239]") {
    // Validly signed and valid JSON (trailing whitespace), so only the size limit refuses it.
    const helix::test::MinisignTestKey key(9);
    const std::string pub = key.pub();
    const std::string manifest =
        fixture("release_manifest.json") + std::string((4u << 20) + 1, ' ');
    FakeGithub github;
    github.serve(manifest,
                 key.sign(manifest, "file:release-manifest.json tag:v99.0.0 channels:stable"));

    const auto info = helix::verify_github_fallback_release(github_api_release(), "1.0.0", "stable",
                                                            github.get(), test_keys(pub), kPi);
    CHECK_FALSE(info.signature_verified);
    CHECK(info.sha256.empty());
    CHECK(github.requested == std::vector<std::string>{kGithubV99});
}
