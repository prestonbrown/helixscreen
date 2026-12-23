// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#include "../test_helpers/pq_test_key.h"
#include "core/file_io.h"
#include "system/release_page.h"
#include "system/release_signature.h"
#include "system/sha256_util.h"
#include "test_helpers/unique_temp_dir.h"

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::release_signature::ChannelKeys;
using helix::release_signature::Signatures;
using helix::release_signature::Verdict;
using helix::release_signature::verify;
using helix::release_signature::verify_channel_manifest;
using TestKey = helix::test::ReleaseTestKey;
using helix::release_page_url;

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

TEST_CASE(
    "release signature: the compiled-in post-quantum keys are the ones release.yml signs with",
    "[release_signature]") {
    // sign-release-manifest.sh checks every .pqsig against these files; the header may stay
    // empty only while a file is still the placeholder, and then nothing verifies.
    for (const auto& [file, compiled] :
         {std::pair{".github/release-pq.pub", helix::release_signature::kReleasePqKeys},
          std::pair{".github/release-pq-dev.pub", helix::release_signature::kDevPqKeys}}) {
        INFO(file);
        const std::string pub = read_file(file);
        if (pub.find("untrusted comment: placeholder") == std::string::npos) {
            CHECK(pub == std::string(compiled));
        } else {
            CHECK(compiled.empty());
        }
    }
}

TEST_CASE("release signature: a manifest needs both post-quantum signatures by trusted keys",
          "[release_signature]") {
    const TestKey release(1);
    const TestKey other(3);
    const std::string release_pub = release.pub();
    const std::string release_pq = release.pq_pub();
    const ChannelKeys keys{release_pub, "", release_pq, ""};
    const std::string manifest = R"({"version":"9.9.9","assets":{}})";
    const auto good = release.sign(manifest, channel_comment("stable"));
    const auto lines = [](const std::string& text) {
        std::vector<std::string> out;
        std::stringstream ss(text);
        for (std::string line; std::getline(ss, line);)
            out.push_back(line);
        return out;
    };
    const auto join = [](const std::vector<std::string>& ls) {
        std::string out;
        for (const auto& l : ls)
            out += l + "\n";
        return out;
    };
    const auto pq = lines(good.pqsig); // untrusted, trusted, M8, S1
    REQUIRE(pq.size() == 4);
    const auto other_pq = lines(other.pq().sign(manifest, channel_comment("stable")));

    struct Row {
        const char* name;
        std::string pqsig;
        Verdict verdict;
    };
    const Row rows[] = {
        {"both signatures", good.pqsig, Verdict::Ok},
        {"lines in either order, an unknown algorithm skipped",
         join({pq[0], pq[1], "WFgAAAAAAAAAAA==", pq[3], pq[2]}), Verdict::Ok},
        {"no .pqsig", "", Verdict::MissingPqSignature},
        {"ML-DSA only", join({pq[0], pq[1], pq[2]}), Verdict::MissingPqSignature},
        {"SLH-DSA only", join({pq[0], pq[1], pq[3]}), Verdict::MissingPqSignature},
        {"ML-DSA by an untrusted key", join({pq[0], pq[1], other_pq[2], pq[3]}), Verdict::WrongKey},
        {"SLH-DSA by an untrusted key", join({pq[0], pq[1], pq[2], other_pq[3]}),
         Verdict::WrongKey},
        {"a line repeated", join({pq[0], pq[1], pq[2], pq[2], pq[3]}),
         Verdict::MalformedPqSignature},
        {"made for another channel",
         join({pq[0], "trusted comment: " + channel_comment("beta"), pq[2], pq[3]}),
         Verdict::PqCommentMismatch},
        {"an HTML error page", "<html>404</html>", Verdict::MalformedPqSignature},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CHECK(verify_channel_manifest(manifest, {good.minisig, row.pqsig}, "stable", keys) ==
              row.verdict);
    }
    // One changed byte in either signature, by the trusted keys, in the trusted comment.
    for (const size_t line : {size_t{2}, size_t{3}}) {
        auto changed = pq;
        auto& c = changed[line][changed[line].size() / 2];
        c = c == 'A' ? 'B' : 'A';
        INFO("line " << line);
        CHECK(verify_channel_manifest(manifest, {good.minisig, join(changed)}, "stable", keys) ==
              Verdict::BadSignature);
    }
    // Post-quantum signatures do not stand in for the minisign one.
    CHECK(verify_channel_manifest(
              manifest, {other.ed().sign(manifest, channel_comment("stable")), good.pqsig},
              "stable", keys) == Verdict::WrongKey);
    // Keys that lack an algorithm, or are not key lines, trust nothing.
    const std::string ml_only = join({lines(release_pq)[0], lines(release_pq)[1]});
    for (const std::string& bad : {std::string(), ml_only, std::string("RWQ=")}) {
        CHECK(verify_channel_manifest(manifest, good, "stable",
                                      ChannelKeys{release_pub, "", bad, ""}) ==
              Verdict::MalformedPqKey);
    }
}

TEST_CASE("release signature: the dev key is trusted on the dev channel only",
          "[release_signature][slow]") {
    // [slow]: six SLH-DSA signatures, about 35 ms each.
    const TestKey release(1);
    const TestKey dev(2);
    const std::string release_pub = release.pub();
    const std::string dev_pub = dev.pub();
    const std::string release_pq = release.pq_pub();
    const std::string dev_pq = dev.pq_pub();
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
        const ChannelKeys keys{
            release_pub, row.dev_trusted ? std::string_view(dev_pub) : std::string_view(),
            release_pq, row.dev_trusted ? std::string_view(dev_pq) : std::string_view()};
        const auto sig = row.key->sign(manifest, channel_comment(row.signed_for));
        CHECK(verify_channel_manifest(manifest, sig, row.checked_on, keys) == row.valid);
        CHECK(verify_channel_manifest(tampered, sig, row.checked_on, keys) == row.changed);
    }
    // The dev key's post-quantum halves beside a release-key minisig: dev only.
    const ChannelKeys keys{release_pub, dev_pub, release_pq, dev_pq};
    for (const char* channel : {"stable", "dev"}) {
        INFO("release minisig, dev .pqsig, on " << channel);
        const std::string minisig = release.sign(manifest, channel_comment(channel)).minisig;
        const std::string pqsig = dev.pq().sign(manifest, channel_comment(channel));
        CHECK(verify_channel_manifest(manifest, Signatures{minisig, pqsig}, channel, keys) ==
              (std::string_view(channel) == "dev" ? kOk : kKey));
    }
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

TEST_CASE("release signature: a per-release manifest is bound to its tag and its channels",
          "[release_signature][2237][slow]") {
    // [slow]: one SLH-DSA signature per trusted comment, about 35 ms each.
    const TestKey release(1);
    const std::string release_pub = release.pub();
    const std::string release_pq = release.pq_pub();
    const ChannelKeys keys{release_pub, "", release_pq, ""};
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
    const std::string release_pq = release.pq_pub();
    const std::string dev_pq = dev.pq_pub();
    const ChannelKeys keys{release_pub, dev_pub, release_pq, dev_pq};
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

TEST_CASE("compute_file_sha256 hashes a file and reports one it cannot read", "[sha256_util]") {
    const std::string path = helix::test::unique_temp_file("test_sha256_util", "bin");
    const std::string contents = "the quick brown fox\n";
    std::error_code ec;

    SECTION("a readable file hashes to what its bytes hash to") {
        REQUIRE(helix::text_io::write_file_atomic(path, contents));
        // Expected independently: the same bytes through the in-memory hash.
        CHECK(helix::compute_file_sha256(path) == helix::sha256_hex(contents));
    }

    SECTION("a file that cannot be opened answers with nothing") {
        CHECK(helix::compute_file_sha256(path) == "");
    }

    SECTION("a file that opens and cannot be read answers with nothing") {
        // fopen() takes a directory; every read of it then fails. The digest
        // of what was read before the failure is not the file's digest.
        std::filesystem::create_directories(path, ec);
        REQUIRE(std::filesystem::is_directory(path));
        CHECK(helix::compute_file_sha256(path) == "");
    }

    std::filesystem::remove_all(path, ec);
}

TEST_CASE("Sha256Hasher hashes data fed in pieces as one block", "[sha256_util]") {
    std::string data;
    for (int i = 0; i < 1000; ++i)
        data += static_cast<char>(i * 37);
    // Pieces of 1, 63, 64 and 65 bytes cross the 64-byte block boundary every way.
    helix::Sha256Hasher hasher;
    size_t pos = 0;
    for (size_t piece : {1u, 63u, 64u, 65u, 7u}) {
        hasher.update(data.data() + pos, piece);
        pos += piece;
    }
    hasher.update(data.data() + pos, data.size() - pos);
    CHECK(hasher.hex_digest() == helix::sha256_hex(data));
    // FIPS 180-2 appendix B.1.
    CHECK(helix::sha256_hex("abc") ==
          "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
}

namespace {
constexpr const char* kTagBase = "https://github.com/prestonbrown/helixscreen/releases/tag/";
constexpr const char* kLatest = "https://github.com/prestonbrown/helixscreen/releases/latest";
} // namespace

TEST_CASE("release_page_url: the offered release's tag page", "[release_page]") {
    CHECK(release_page_url({"v1.2.3", "1.2.3", true}) == std::string(kTagBase) + "v1.2.3");
    CHECK(release_page_url({"", "1.2.3", true}) == std::string(kTagBase) + "v1.2.3");
    CHECK(release_page_url({"", "v1.2.3", true}) == std::string(kTagBase) + "v1.2.3");
    CHECK(release_page_url({"", "1.1.0-beta.3", true}) == std::string(kTagBase) + "v1.1.0-beta.3");
}

TEST_CASE("release_page_url: falls back to the latest release", "[release_page]") {
    SECTION("a channel not published on GitHub") {
        CHECK(release_page_url({"v1.3.0-dev.42", "1.3.0-dev.42", false}) == kLatest);
    }
    SECTION("no usable version") {
        CHECK(release_page_url({"", "", true}) == kLatest);
        CHECK(release_page_url({"", "v", true}) == kLatest);
    }
    SECTION("a manifest version never carries a path or query into the URL") {
        CHECK(release_page_url({"", "1.2.3/../../evil", true}) == kLatest);
        CHECK(release_page_url({"v1.2.3?x=1", "1.2.3", true}) == kLatest);
    }
}
