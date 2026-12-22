// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/minisign_test_key.h"
#include "system/release_signature.h"

#include <array>
#include <cstdint>
#include <fstream>
#include <sstream>
#include <string>

#include "../catch_amalgamated.hpp"

using helix::release_signature::ChannelKeys;
using helix::release_signature::Verdict;
using helix::release_signature::verify;
using helix::release_signature::verify_channel_manifest;

namespace {

std::string repo_root() {
    std::string src = __FILE__;
    const auto pos = src.rfind("/tests/unit/");
    return pos != std::string::npos ? src.substr(0, pos) + "/" : "";
}

std::string read_file(const std::string& rel) {
    std::ifstream f(repo_root() + rel, std::ios::binary);
    INFO("unreadable: " << repo_root() + rel);
    REQUIRE(f.good());
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

std::string fixture(const std::string& name) {
    return read_file("tests/fixtures/release_signing/" + name);
}

// The base64 key line (line 2) of a minisign .pub file.
std::string key_line(const std::string& pub) {
    const auto first = pub.find('\n');
    const auto second = pub.find('\n', first + 1);
    return pub.substr(first + 1, second - first - 1);
}

using TestKey = helix::test::MinisignTestKey;

std::string channel_comment(const std::string& channel) {
    return "file:manifest.json channel:" + channel;
}

// Whether a .pub file's text holds a real minisign key line, not a placeholder.
bool holds_key(const std::string& pub) {
    const std::string line = key_line(pub);
    return line.size() == 56 && line.rfind("RW", 0) == 0;
}

} // namespace

TEST_CASE("release signature: only an untouched prehashed signature by the key verifies",
          "[release_signature]") {
    const std::string manifest = fixture("manifest.json");
    const std::string pub = fixture("test.pub");
    const std::string good = fixture("good.minisig");

    std::string changed = manifest;
    const auto version = changed.find("99.0.0");
    REQUIRE(version != std::string::npos);
    changed[version] = '8';
    std::string edited_comment = good;
    const auto channel = edited_comment.find("channel:dev");
    REQUIRE(channel != std::string::npos);
    edited_comment.replace(channel, 11, "channel:stb");

    struct Row {
        const char* name;
        std::string manifest;
        std::string sig;
        std::string key;
        Verdict verdict;
    };
    const Row rows[] = {
        {"the key file", manifest, good, pub, Verdict::Ok},
        {"its key line", manifest, good, key_line(pub), Verdict::Ok},
        {"a changed byte", changed, good, pub, Verdict::BadSignature},
        {"an added byte", manifest + "\n", good, pub, Verdict::BadSignature},
        {"signed by another key", manifest, fixture("other.minisig"), pub, Verdict::WrongKey},
        {"checked against another key", manifest, good, fixture("other.pub"), Verdict::WrongKey},
        {"legacy, not prehashed", manifest, fixture("legacy.minisig"), pub,
         Verdict::LegacySignature},
        {"edited trusted comment", manifest, edited_comment, pub, Verdict::BadSignature},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CHECK(verify(row.manifest, row.sig, row.key) == row.verdict);
    }
}

TEST_CASE("release signature: malformed inputs are refused, never accepted",
          "[release_signature]") {
    const std::string manifest = fixture("manifest.json");
    const std::string pub = fixture("test.pub");
    const std::string sig = fixture("good.minisig");

    CHECK(verify(manifest, "", pub) == Verdict::MalformedSignature);
    CHECK(verify(manifest, "<html>404</html>", pub) == Verdict::MalformedSignature);
    // Three of the four lines.
    CHECK(verify(manifest, sig.substr(0, sig.rfind("trusted comment:")), pub) ==
          Verdict::MalformedSignature);
    // A character outside base64 in the signature line.
    std::string bad_b64 = sig;
    bad_b64[bad_b64.find('\n') + 5] = '*';
    CHECK(verify(manifest, bad_b64, pub) == Verdict::MalformedSignature);

    CHECK(verify(manifest, sig, "") == Verdict::MalformedKey);
    CHECK(verify(manifest, sig, "RWQ=") == Verdict::MalformedKey);
}

TEST_CASE("release signature: the compiled-in key is the one release.yml verifies with",
          "[release_signature]") {
    // sign-release-manifest.sh checks every signature against .github/release-minisign.pub;
    // a client compiled with any other key would refuse every release.
    CHECK(key_line(read_file(".github/release-minisign.pub")) ==
          std::string(helix::release_signature::kReleasePublicKey));
}

TEST_CASE("release signature: the dev key is trusted on the dev channel only",
          "[release_signature]") {
    const TestKey release(1);
    const TestKey dev(2);
    const std::string release_pub = release.pub();
    const std::string dev_pub = dev.pub();
    const std::string manifest = R"({"version":"9.9.9","assets":{}})";
    const std::string tampered = R"({"version":"9.9.8","assets":{}})";
    constexpr auto kOk = Verdict::Ok;
    constexpr auto kKey = Verdict::WrongKey;
    constexpr auto kChannel = Verdict::WrongChannel;
    constexpr auto kBad = Verdict::BadSignature;

    struct Row {
        const TestKey* key;
        const char* signed_for;
        const char* checked_on;
        bool dev_trusted;
        Verdict valid;
        Verdict changed;
    };
    const Row rows[] = {
        {&release, "stable", "stable", true, kOk, kBad},
        {&release, "beta", "beta", true, kOk, kBad},
        {&release, "dev", "dev", true, kOk, kBad},
        // The release key's dev manifest replayed onto stable or beta.
        {&release, "dev", "stable", true, kChannel, kBad},
        {&release, "dev", "beta", true, kChannel, kBad},
        {&dev, "stable", "stable", true, kKey, kKey},
        {&dev, "beta", "beta", true, kKey, kKey},
        {&dev, "dev", "stable", true, kKey, kKey},
        {&dev, "stable", "dev", true, kChannel, kBad},
        {&dev, "dev", "dev", true, kOk, kBad},
        // With no dev key, the dev channel trusts the release key alone.
        {&dev, "dev", "dev", false, kKey, kKey},
        {&release, "dev", "dev", false, kOk, kBad},
    };
    for (const auto& row : rows) {
        INFO((row.key == &dev ? "dev" : "release")
             << " key, signed for " << row.signed_for << ", checked on " << row.checked_on
             << (row.dev_trusted ? "" : ", no dev key"));
        const ChannelKeys keys{release_pub,
                               row.dev_trusted ? std::string_view(dev_pub) : std::string_view()};
        const std::string sig = row.key->sign(manifest, channel_comment(row.signed_for));
        CHECK(verify_channel_manifest(manifest, sig, row.checked_on, keys) == row.valid);
        CHECK(verify_channel_manifest(tampered, sig, row.checked_on, keys) == row.changed);
    }
}

TEST_CASE("release signature: a malformed key is named as the key it is", "[release_signature]") {
    const TestKey release(1);
    const TestKey dev(2);
    const std::string release_pub = release.pub();
    const std::string dev_pub = dev.pub();
    const std::string manifest = R"({"version":"9.9.9","assets":{}})";
    const std::string by_dev = dev.sign(manifest, channel_comment("dev"));

    const auto bad_dev =
        verify_channel_manifest(manifest, by_dev, "dev", ChannelKeys{release_pub, "RWQ="});
    CHECK(bad_dev == Verdict::MalformedDevKey);
    CHECK(std::string(helix::release_signature::describe(bad_dev)).find("dev-channel") !=
          std::string::npos);

    const auto bad_release =
        verify_channel_manifest(manifest, by_dev, "dev", ChannelKeys{"RWQ=", dev_pub});
    CHECK(bad_release == Verdict::MalformedKey);
    CHECK(std::string(helix::release_signature::describe(bad_release)).find("release") !=
          std::string::npos);
}

TEST_CASE("release signature: the compiled-in dev key is the one release.yml signs alphas with",
          "[release_signature]") {
    // The header may carry the dev key while .github/release-minisign-dev.pub is still a
    // placeholder, so the two are compared only once that file holds a key.
    const std::string pub = read_file(".github/release-minisign-dev.pub");
    const std::string compiled(helix::release_signature::kDevPublicKey);
    if (holds_key(pub)) {
        CHECK(key_line(pub) == compiled);
    }
    if (!compiled.empty()) {
        CHECK(compiled != std::string(helix::release_signature::kReleasePublicKey));
        CHECK(verify("", "", compiled) != Verdict::MalformedKey);
    }
}

TEST_CASE("release signature: a manifest signed for one channel is refused on another",
          "[release_signature]") {
    const TestKey release(1);
    const std::string release_pub = release.pub();
    const ChannelKeys pub{release_pub, ""};
    const std::string manifest = R"({"version":"9.9.9","assets":{}})";

    for (const char* channel : {"stable", "beta", "dev"}) {
        INFO(channel);
        const std::string sig = release.sign(manifest, channel_comment(channel));
        CHECK(verify_channel_manifest(manifest, sig, channel, pub) == Verdict::Ok);
        for (const char* other : {"stable", "beta", "dev"}) {
            if (std::string(other) != channel) {
                CHECK(verify_channel_manifest(manifest, sig, other, pub) == Verdict::WrongChannel);
            }
        }
        // A signature check still comes first.
        CHECK(verify_channel_manifest(manifest + " ", sig, channel, pub) == Verdict::BadSignature);
    }

    // Only the exact comment counts: one channel token, after the file token.
    for (const char* comment :
         {"file:manifest.json channel:devel", "file:manifest.json", "channel:dev",
          "channel:dev file:manifest.json", "file:manifest.json channel:stable channel:dev",
          "file:manifest.json channel:dev channel:stable", "file:manifest.json  channel:dev",
          "file:manifest.json channel:dev ", "file:other.json channel:dev",
          "timestamp:1 file:manifest.json channel:dev"}) {
        INFO(comment);
        CHECK(verify_channel_manifest(manifest, release.sign(manifest, comment), "dev", pub) ==
              Verdict::WrongChannel);
    }

    // The fixtures are signed for dev.
    CHECK(verify_channel_manifest(fixture("manifest.json"), fixture("good.minisig"), "dev",
                                  ChannelKeys{fixture("test.pub"), ""}) == Verdict::Ok);
    CHECK(verify_channel_manifest(fixture("manifest.json"), fixture("good.minisig"), "stable",
                                  ChannelKeys{fixture("test.pub"), ""}) == Verdict::WrongChannel);
}

TEST_CASE("release signature: a per-release manifest is bound to its tag and its channels",
          "[release_signature][2237]") {
    const TestKey release(1);
    const std::string release_pub = release.pub();
    const ChannelKeys keys{release_pub, ""};
    const std::string manifest = R"({"version":"1.2.0","tag":"v1.2.0","assets":{}})";
    auto sign = [&](const std::string& comment) { return release.sign(manifest, comment); };

    struct Row {
        const char* comment;
        const char* channel;
        Verdict expected;
    };
    const Row rows[] = {
        {"file:release-manifest.json tag:v1.2.0 channels:stable,beta", "stable", Verdict::Ok},
        {"file:release-manifest.json tag:v1.2.0 channels:stable,beta", "beta", Verdict::Ok},
        {"file:release-manifest.json tag:v1.2.0 channels:beta,dev", "dev", Verdict::Ok},
        {"file:release-manifest.json tag:v1.2.0 channels:stable,beta", "dev",
         Verdict::WrongChannel},
        {"file:release-manifest.json tag:v1.2.0 channels:dev", "stable", Verdict::WrongChannel},
        {"file:release-manifest.json tag:v1.2.0 channels:stablex,beta", "stable",
         Verdict::WrongChannel},
        {"file:release-manifest.json tag:v1.2.0 channels:", "stable", Verdict::WrongChannel},
        {"file:release-manifest.json tag:v1.2.1 channels:stable", "stable", Verdict::WrongRelease},
        {"file:release-manifest.json tag:v1.2.0-rc.1 channels:stable", "stable",
         Verdict::WrongRelease},
        {"file:release-manifest.json tag:v1.2 channels:stable", "stable", Verdict::WrongRelease},
        {"file:manifest.json channel:stable", "stable", Verdict::WrongRelease},
        {"file:release-manifest.json channels:stable tag:v1.2.0", "stable", Verdict::WrongRelease},
    };
    for (const auto& row : rows) {
        INFO(row.comment << " on " << row.channel);
        CHECK(verify_release_manifest(manifest, sign(row.comment), "v1.2.0", row.channel, keys) ==
              row.expected);
    }
    CHECK(verify_release_manifest(manifest,
                                  sign("file:release-manifest.json tag:v1.2.0 channels:stable"), "",
                                  "stable", keys) == Verdict::WrongRelease);
}

TEST_CASE("release signature: a per-release manifest takes the channel manifests' keys",
          "[release_signature][2237]") {
    const TestKey release(1);
    const TestKey dev(2);
    const std::string release_pub = release.pub();
    const std::string dev_pub = dev.pub();
    const ChannelKeys keys{release_pub, dev_pub};
    const std::string manifest = R"({"version":"1.2.0","tag":"v1.2.0","assets":{}})";
    const std::string comment = "file:release-manifest.json tag:v1.2.0 channels:stable,beta,dev";

    CHECK(verify_release_manifest(manifest, dev.sign(manifest, comment), "v1.2.0", "stable",
                                  keys) == Verdict::WrongKey);
    CHECK(verify_release_manifest(manifest, dev.sign(manifest, comment), "v1.2.0", "beta", keys) ==
          Verdict::WrongKey);
    CHECK(verify_release_manifest(manifest, dev.sign(manifest, comment), "v1.2.0", "dev", keys) ==
          Verdict::Ok);
    CHECK(verify_release_manifest(manifest + " ", release.sign(manifest, comment), "v1.2.0",
                                  "stable", keys) == Verdict::BadSignature);
}
