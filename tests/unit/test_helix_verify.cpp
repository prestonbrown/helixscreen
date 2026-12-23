// SPDX-License-Identifier: GPL-3.0-or-later
// helix-verify's command line: exit status per outcome, and which keys it trusts. The
// signature checks themselves are [release_signature]'s.

#include "system/helix_verify.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::verify_cli::helix_verify_main;
using helix::verify_cli::kExitRefused;
using helix::verify_cli::kExitUsage;
using helix::verify_cli::kExitVerified;

namespace {

std::string fixture_path(const std::string& name) {
    std::string src = __FILE__;
    const auto pos = src.rfind("/tests/unit/");
    const std::string root = pos != std::string::npos ? src.substr(0, pos) + "/" : "";
    return root + "tests/fixtures/release_signing/" + name;
}

std::string read_fixture(const std::string& name) {
    std::ifstream f(fixture_path(name), std::ios::binary);
    REQUIRE(f.good());
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// The base64 key line (line 2) of a minisign .pub fixture.
std::string key_of(const std::string& pub_name) {
    const std::string pub = read_fixture(pub_name);
    const auto first = pub.find('\n');
    const auto second = pub.find('\n', first + 1);
    return pub.substr(first + 1, second - first - 1);
}

int run(std::vector<std::string> args) {
    args.insert(args.begin(), "helix-verify");
    std::vector<const char*> argv;
    for (const auto& a : args)
        argv.push_back(a.c_str());
    return helix_verify_main(static_cast<int>(argv.size()), argv.data());
}

// `manifest <channel> <manifest> <sig>.minisig <sig>.pqsig`, then @p keys' arguments.
int verify(const std::string& channel, const std::string& manifest, const std::string& sig,
           std::vector<std::string> keys) {
    std::vector<std::string> args{"manifest", channel, manifest, fixture_path(sig + ".minisig"),
                                  fixture_path(sig + ".pqsig")};
    args.insert(args.end(), keys.begin(), keys.end());
    return run(args);
}

// `--key <line> --pq-keys <file>` for the fixture key pair @p name ("test").
std::vector<std::string> keys(const std::string& name) {
    return {"--key", key_of(name + ".pub"), "--pq-keys", fixture_path(name + ".pq.pub")};
}

} // namespace

TEST_CASE("helix-verify accepts good signatures by the given keys", "[helix_verify]") {
    const auto manifest = fixture_path("manifest.json");
    CHECK(verify("dev", manifest, "good", keys("test")) == kExitVerified);
    // The keys may come before the subcommand too.
    auto args = keys("test");
    for (const char* a : {"manifest", "dev"})
        args.push_back(a);
    args.push_back(manifest);
    args.push_back(fixture_path("good.minisig"));
    args.push_back(fixture_path("good.pqsig"));
    CHECK(run(args) == kExitVerified);
}

TEST_CASE("helix-verify refuses signatures by other keys", "[helix_verify]") {
    const auto manifest = fixture_path("manifest.json");
    CHECK(verify("dev", manifest, "other", keys("test")) == kExitRefused);
    CHECK(verify("dev", manifest, "good", keys("other")) == kExitRefused);
    // The right minisign key with another post-quantum pair, and the other way round.
    CHECK(verify("dev", manifest, "good",
                 {"--key", key_of("test.pub"), "--pq-keys", fixture_path("other.pq.pub")}) ==
          kExitRefused);
    CHECK(verify("dev", manifest, "good",
                 {"--key", key_of("other.pub"), "--pq-keys", fixture_path("test.pq.pub")}) ==
          kExitRefused);
}

TEST_CASE("helix-verify trusts only its compiled-in keys without --key", "[helix_verify]") {
    // Signed by throwaway keys, so the compiled-in release and dev keys refuse them.
    CHECK(verify("dev", fixture_path("manifest.json"), "good", {}) == kExitRefused);
    CHECK(verify("stable", fixture_path("stable_manifest.json"), "stable_manifest", {}) ==
          kExitRefused);
}

TEST_CASE("helix-verify reports usage errors and unreadable files apart from refusals",
          "[helix_verify]") {
    const auto manifest = fixture_path("manifest.json");
    const auto sig = fixture_path("good.minisig");
    const auto pqsig = fixture_path("good.pqsig");
    const auto key = key_of("test.pub");
    const auto pq = fixture_path("test.pq.pub");
    CHECK(run({}) == kExitUsage);
    CHECK(run({"verify", "dev", manifest, sig, pqsig}) == kExitUsage);
    CHECK(run({"manifest", "dev", manifest, sig}) == kExitUsage);
    CHECK(run({"manifest", "", manifest, sig, pqsig, "--key", key, "--pq-keys", pq}) == kExitUsage);
    CHECK(run({"manifest", "dev", manifest, sig, pqsig, "--key"}) == kExitUsage);
    CHECK(run({"manifest", "dev", manifest, sig, pqsig, "--key", "", "--pq-keys", pq}) ==
          kExitUsage);
    // A test key replaces every compiled-in key, so one without the other is refused.
    CHECK(run({"manifest", "dev", manifest, sig, pqsig, "--key", key}) == kExitUsage);
    CHECK(run({"manifest", "dev", manifest, sig, pqsig, "--pq-keys", pq}) == kExitUsage);
    CHECK(run({"manifest", "dev", manifest, sig, pqsig, "--key", key, "--key", key, "--pq-keys",
               pq}) == kExitUsage);
    CHECK(run({"manifest", "dev", "/nonexistent/manifest.json", sig, pqsig, "--key", key,
               "--pq-keys", pq}) == kExitUsage);
    CHECK(run({"manifest", "dev", manifest, sig, "/nonexistent/manifest.json.pqsig", "--key", key,
               "--pq-keys", pq}) == kExitUsage);
}

TEST_CASE("helix-verify version-compare orders by the app's semver precedence", "[helix_verify]") {
    const auto compare = [](const char* a, const char* b, std::string* printed) {
        std::FILE* out = std::tmpfile();
        REQUIRE(out != nullptr);
        const char* argv[] = {"helix-verify", "version-compare", a, b};
        const int rc = helix_verify_main(4, argv, out);
        std::rewind(out);
        char buf[16] = {};
        printed->assign(std::fgets(buf, sizeof(buf), out) ? buf : "");
        std::fclose(out);
        return rc;
    };
    std::string printed;
    CHECK(compare("1.1.0-beta.2", "v1.1.0", &printed) == kExitVerified);
    CHECK(printed == "-1\n");
    CHECK(compare("1.2.0", "1.1.9", &printed) == kExitVerified);
    CHECK(printed == "1\n");
    CHECK(compare("v1.2.0", "1.2.0", &printed) == kExitVerified);
    CHECK(printed == "0\n");
    CHECK(compare("1.2.0", "latest", &printed) == kExitUsage);
}

namespace {

struct ScratchDir {
    std::filesystem::path path;
    ScratchDir() {
        std::string tmpl =
            (std::filesystem::temp_directory_path() / "helix-verify-XXXXXX").string();
        REQUIRE(mkdtemp(tmpl.data()) != nullptr);
        path = tmpl;
    }
    ~ScratchDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
    std::string write(const std::string& name, const std::string& content) const {
        const auto p = (path / name).string();
        std::ofstream(p, std::ios::binary) << content;
        return p;
    }
};

} // namespace

TEST_CASE("helix-verify refuses a manifest with one changed byte", "[helix_verify]") {
    ScratchDir dir;
    std::string manifest = read_fixture("manifest.json");
    REQUIRE(manifest.size() > 10);
    manifest[10] = manifest[10] == 'x' ? 'y' : 'x';
    const auto tampered = dir.write("manifest.json", manifest);
    CHECK(verify("dev", tampered, "good", keys("test")) == kExitRefused);
}

TEST_CASE("helix-verify refuses a malformed, legacy or other-channel signature", "[helix_verify]") {
    ScratchDir dir;
    const auto manifest = fixture_path("manifest.json");
    const auto garbage = dir.write("bad.sig", "untrusted comment: x\nnot base64\n");
    auto args = keys("test");
    for (const auto& sigs : {std::vector<std::string>{garbage, fixture_path("good.pqsig")},
                             std::vector<std::string>{fixture_path("good.minisig"), garbage}}) {
        std::vector<std::string> call{"manifest", "dev", manifest, sigs[0], sigs[1]};
        call.insert(call.end(), args.begin(), args.end());
        CHECK(run(call) == kExitRefused);
    }
    CHECK(verify("dev", manifest, "legacy", keys("test")) == kExitRefused);
    // good.minisig and good.pqsig name channel:dev in their trusted comment.
    CHECK(verify("stable", manifest, "good", keys("test")) == kExitRefused);
}
