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

int run(std::vector<std::string> args) {
    args.insert(args.begin(), "helix-verify");
    std::vector<const char*> argv;
    for (const auto& a : args)
        argv.push_back(a.c_str());
    return helix_verify_main(static_cast<int>(argv.size()), argv.data());
}

} // namespace

TEST_CASE("helix-verify accepts a good prehashed signature by the given key", "[helix_verify]") {
    CHECK(run({"manifest", "dev", fixture_path("manifest.json"), fixture_path("good.minisig"),
               "--key", key_of("test.pub")}) == kExitVerified);
    // --key may come before the subcommand too.
    CHECK(run({"--key", key_of("test.pub"), "manifest", "dev", fixture_path("manifest.json"),
               fixture_path("good.minisig")}) == kExitVerified);
}

TEST_CASE("helix-verify refuses a manifest with one changed byte", "[helix_verify]") {
    ScratchDir dir;
    std::string manifest = read_fixture("manifest.json");
    REQUIRE(manifest.size() > 10);
    manifest[10] = manifest[10] == 'x' ? 'y' : 'x';
    const auto tampered = dir.write("manifest.json", manifest);
    CHECK(run({"manifest", "dev", tampered, fixture_path("good.minisig"), "--key",
               key_of("test.pub")}) == kExitRefused);
}

TEST_CASE("helix-verify refuses a signature by another key", "[helix_verify]") {
    CHECK(run({"manifest", "dev", fixture_path("manifest.json"), fixture_path("other.minisig"),
               "--key", key_of("test.pub")}) == kExitRefused);
    CHECK(run({"manifest", "dev", fixture_path("manifest.json"), fixture_path("good.minisig"),
               "--key", key_of("other.pub")}) == kExitRefused);
}

TEST_CASE("helix-verify trusts only its compiled-in keys without --key", "[helix_verify]") {
    // Signed by a throwaway key, so the compiled-in release and dev keys refuse it.
    CHECK(run({"manifest", "dev", fixture_path("manifest.json"), fixture_path("good.minisig")}) ==
          kExitRefused);
    CHECK(run({"manifest", "stable", fixture_path("stable_manifest.json"),
               fixture_path("stable_manifest.minisig")}) == kExitRefused);
}

TEST_CASE("helix-verify refuses a malformed, legacy or other-channel signature", "[helix_verify]") {
    ScratchDir dir;
    const auto garbage = dir.write("bad.minisig", "untrusted comment: x\nnot base64\n");
    CHECK(run({"manifest", "dev", fixture_path("manifest.json"), garbage, "--key",
               key_of("test.pub")}) == kExitRefused);
    CHECK(run({"manifest", "dev", fixture_path("manifest.json"), fixture_path("legacy.minisig"),
               "--key", key_of("test.pub")}) == kExitRefused);
    // good.minisig names channel:dev in its trusted comment.
    CHECK(run({"manifest", "stable", fixture_path("manifest.json"), fixture_path("good.minisig"),
               "--key", key_of("test.pub")}) == kExitRefused);
}

TEST_CASE("helix-verify reports usage errors and unreadable files apart from refusals",
          "[helix_verify]") {
    const auto manifest = fixture_path("manifest.json");
    const auto sig = fixture_path("good.minisig");
    const auto key = key_of("test.pub");
    CHECK(run({}) == kExitUsage);
    CHECK(run({"verify", "dev", manifest, sig}) == kExitUsage);
    CHECK(run({"manifest", "dev", manifest}) == kExitUsage);
    CHECK(run({"manifest", "", manifest, sig, "--key", key}) == kExitUsage);
    CHECK(run({"manifest", "dev", manifest, sig, "--key"}) == kExitUsage);
    CHECK(run({"manifest", "dev", manifest, sig, "--key", ""}) == kExitUsage);
    CHECK(run({"manifest", "dev", manifest, sig, "--key", key, "--key", key}) == kExitUsage);
    CHECK(run({"manifest", "dev", "/nonexistent/manifest.json", sig, "--key", key}) == kExitUsage);
    CHECK(run({"manifest", "dev", manifest, "/nonexistent/manifest.json.minisig", "--key", key}) ==
          kExitUsage);
}

TEST_CASE("helix-verify refuses a manifest padded past any real one, never reports it unread",
          "[helix_verify]") {
    ScratchDir dir;
    std::string padded = read_fixture("manifest.json");
    padded.append((4u << 20) - padded.size() + 1, ' ');
    const auto big = dir.write("manifest.json", padded);
    CHECK(run({"manifest", "dev", big, fixture_path("good.minisig"), "--key",
               key_of("test.pub")}) == kExitRefused);
    const auto big_sig = dir.write("big.minisig", padded);
    CHECK(run({"manifest", "dev", fixture_path("manifest.json"), big_sig, "--key",
               key_of("test.pub")}) == kExitRefused);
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
