// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/pq_test_key.h"
#include "system/ota_update.h"
#include "system/sha256_util.h"

#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::ota;
using helix::release_signature::ChannelKeys;

namespace {

constexpr std::uint64_t kSlotBytes = 0x680000;
constexpr const char* kBoard = "esp32-ktouch";

using Signed = helix::test::ReleaseTestKey::Signed;

const helix::test::ReleaseTestKey& release_key() {
    static const helix::test::ReleaseTestKey key(0x31);
    return key;
}

ChannelKeys test_keys() {
    static const std::string pub = release_key().pub();
    static const std::string pq = release_key().pq_pub();
    return ChannelKeys{pub, {}, pq, {}};
}

std::string image_bytes(std::size_t n) {
    std::string s(n, '\0');
    for (std::size_t i = 0; i < n; ++i)
        s[i] = static_cast<char>((i * 131u + 7u) & 0xff);
    return s;
}

std::string manifest_json(const std::string& version, const std::string& sha256, std::uint64_t size,
                          const std::string& tag_override = {}) {
    const std::string tag = tag_override.empty() ? "v" + version : tag_override;
    return R"({"version":")" + version + R"(","tag":")" + tag +
           R"(","notes":"- Faster boot","assets":{"pi":{"url":"https://x/helixscreen-pi.zip"},")" +
           kBoard +
           R"(":{"url":"https://x/z.zip","sha256":"00","size":1,"app":{"url":"https://releases.helixscreen.org/releases/)" +
           tag + "/helixscreen-esp32-ktouch-app-" + tag + R"(.bin","sha256":")" + sha256 +
           R"(","size":)" + std::to_string(size) + "}}}}";
}

Signed sign_for(const std::string& manifest, const std::string& channel) {
    return release_key().sign(manifest, "file:manifest.json channel:" + channel);
}

Selection select_from(const std::string& manifest, const Signed& sig,
                      const std::string& channel = "stable", const std::string& installed = "1.2.0",
                      std::uint64_t slot = kSlotBytes,
                      DowngradePolicy downgrade = DowngradePolicy::Refuse) {
    return select_release(manifest, sig, channel, test_keys(), installed, kBoard, slot, downgrade);
}

/// Serves @p body in chunks of at most @p chunk, then ends (or fails, or stops early).
class FakeSource : public ImageSource {
  public:
    std::string body;
    std::int64_t declared = -2; ///< -2: declare body.size()
    std::size_t chunk = 1000;
    std::size_t fail_after = SIZE_MAX; ///< bytes served before reads fail
    bool open_ok = true;
    std::string opened_url;

    bool open(const std::string& url, std::int64_t& content_length, std::string& error) override {
        opened_url = url;
        if (!open_ok) {
            error = "HTTP 404";
            return false;
        }
        content_length = declared == -2 ? static_cast<std::int64_t>(body.size()) : declared;
        return true;
    }

    int read(std::uint8_t* buf, std::size_t len) override {
        if (pos_ >= fail_after)
            return -1;
        const std::size_t n = std::min({len, chunk, body.size() - pos_, fail_after - pos_});
        std::copy_n(body.data() + pos_, n, reinterpret_cast<char*>(buf));
        pos_ += n;
        return static_cast<int>(n);
    }

  protected:
    std::size_t pos_ = 0;
};

class FakeSlot : public SlotWriter {
  public:
    std::string written;
    int begins = 0, finishes = 0, aborts = 0, activations = 0;
    bool finish_ok = true;

    bool begin(std::uint64_t, std::string&) override {
        ++begins;
        return true;
    }
    bool write(const std::uint8_t* data, std::size_t len, std::string&) override {
        written.append(reinterpret_cast<const char*>(data), len);
        return true;
    }
    bool finish(std::string& error) override {
        ++finishes;
        if (!finish_ok)
            error = "image invalid";
        return finish_ok;
    }
    void abort() override {
        ++aborts;
    }
    bool activate(std::string&) override {
        ++activations;
        return true;
    }
};

ApplyResult apply_from(const ImageEntry& image, FakeSource& src, FakeSlot& slot,
                       ApplyOptions options = {}) {
    std::vector<std::uint8_t> buf(4096);
    std::string error;
    return apply_image(image, "http://dl.example/releases/v1.3.0/a.bin", src, slot, buf.data(),
                       buf.size(), nullptr, options, error);
}

ImageEntry entry_for(const std::string& bytes) {
    return ImageEntry{"helixscreen-esp32-ktouch-app-v1.3.0.bin", helix::sha256_hex(bytes),
                      bytes.size()};
}

} // namespace

TEST_CASE("OTA select: a signed newer release names its app image", "[ota_update]") {
    const std::string bytes = image_bytes(5000);
    const std::string manifest = manifest_json("1.3.0", helix::sha256_hex(bytes), bytes.size());
    const Selection s = select_from(manifest, sign_for(manifest, "stable"));

    REQUIRE(s.verdict == Verdict::Available);
    CHECK(s.release.version == "1.3.0");
    CHECK(s.release.tag == "v1.3.0");
    CHECK(s.release.notes == "- Faster boot");
    CHECK(s.release.app.file_name == "helixscreen-esp32-ktouch-app-v1.3.0.bin");
    CHECK(s.release.app.sha256 == helix::sha256_hex(bytes));
    CHECK(s.release.app.size == 5000);
    CHECK(mirror_image_url("http://dl.helixscreen.org/", s.release, s.release.app) ==
          "http://dl.helixscreen.org/releases/v1.3.0/helixscreen-esp32-ktouch-app-v1.3.0.bin");
    CHECK(channel_manifest_url("http://dl.helixscreen.org", "beta") ==
          "http://dl.helixscreen.org/beta/manifest.json");
}

TEST_CASE("OTA select: a manifest whose signature does not hold is refused", "[ota_update]") {
    using Sig = helix::release_signature::Verdict;
    const std::string manifest = manifest_json("1.3.0", std::string(64, 'a'), 5000);
    const Signed sig = sign_for(manifest, "stable");
    std::string tampered = manifest;
    tampered.replace(tampered.find("1.3.0"), 5, "9.3.0");

    struct Row {
        const char* name;
        std::string manifest;
        Signed sig;
        std::optional<Sig> why; // unset = not pinned
    };
    const Row rows[] = {
        {"a byte changed after signing", tampered, sig, Sig::BadSignature},
        {"signed for another channel", manifest, sign_for(manifest, "dev"), Sig::WrongChannel},
        {"no signature", manifest, {}, std::nullopt},
        {"no post-quantum signature", manifest, {sig.minisig, ""}, Sig::MissingPqSignature},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const Selection s = select_from(row.manifest, row.sig);
        CHECK(s.verdict == Verdict::BadSignature);
        CHECK(s.release.version.empty());
        if (row.why) {
            CHECK(s.signature == *row.why);
        }
    }
}

TEST_CASE("OTA select: only a newer version is offered, or an older one once confirmed",
          "[ota_update]") {
    const std::string manifest = manifest_json("1.2.0", std::string(64, 'a'), 5000);
    const Signed sig = sign_for(manifest, "stable");
    constexpr auto kRefuse = DowngradePolicy::Refuse;
    constexpr auto kConfirmed = DowngradePolicy::AllowConfirmed;
    struct Row {
        const char* installed;
        DowngradePolicy policy;
        Verdict verdict;
        bool downgrade;
    };
    const Row rows[] = {
        {"1.2.0", kRefuse, Verdict::UpToDate, false},
        {"1.2.1", kRefuse, Verdict::Downgrade, false},
        // A prerelease of 1.2.0 sorts below 1.2.0, so the release is an update for it.
        {"1.2.0-beta.3", kRefuse, Verdict::Available, false},
        {"not-a-version", kRefuse, Verdict::UnknownVersion, false},
        {"1.3.0-beta.2", kConfirmed, Verdict::Available, true},
        {"1.2.0", kConfirmed, Verdict::UpToDate, false},
        {"1.1.0", kConfirmed, Verdict::Available, false},
    };
    for (const Row& row : rows) {
        CAPTURE(row.installed, row.policy == kConfirmed);
        const Selection s =
            select_from(manifest, sig, "stable", row.installed, kSlotBytes, row.policy);
        CHECK(s.verdict == row.verdict);
        if (s.verdict == Verdict::Available) {
            CHECK(s.downgrade == row.downgrade);
            CHECK(s.release.app.size == 5000);
        }
    }
}

TEST_CASE("OTA apply: a good image is written whole and activated", "[ota_update]") {
    const std::string bytes = image_bytes(10000);
    FakeSource src;
    src.body = bytes;
    src.chunk = 777; // chunks that straddle the hash's 64-byte blocks
    FakeSlot slot;

    CHECK(apply_from(entry_for(bytes), src, slot) == ApplyResult::Activated);
    CHECK(slot.written == bytes);
    CHECK(slot.finishes == 1);
    CHECK(slot.activations == 1);
    CHECK(slot.aborts == 0);
}

TEST_CASE("OTA apply: a bad or cancelled download is never activated", "[ota_update]") {
    static const std::atomic<bool> cancelled{true};
    struct Row {
        const char* name;
        void (*arrange)(FakeSource&, FakeSlot&, ApplyOptions&);
        ApplyResult result;
        int begins, aborts;
    };
    const Row rows[] = {
        {"one byte differs", [](auto& src, auto&, auto&) { src.body[6000] ^= 0x01; },
         ApplyResult::HashMismatch, 1, 1},
        {"ends early, no declared length",
         [](auto& src, auto&, auto&) {
             src.body.resize(9000);
             src.declared = -1;
         },
         ApplyResult::Truncated, 1, 1},
        {"connection fails partway", [](auto& src, auto&, auto&) { src.fail_after = 4000; },
         ApplyResult::ReadFailed, 1, 1},
        {"longer than the manifest's size",
         [](auto& src, auto&, auto&) {
             src.body += "trailing";
             src.declared = -1;
         },
         ApplyResult::TooLong, 1, 1},
        {"another declared length", [](auto& src, auto&, auto&) { src.declared = 20000; },
         ApplyResult::LengthMismatch, 0, 0},
        {"the GET fails", [](auto& src, auto&, auto&) { src.open_ok = false; },
         ApplyResult::OpenFailed, 0, 0},
        {"the slot refuses at finish", [](auto&, auto& slot, auto&) { slot.finish_ok = false; },
         ApplyResult::FinishFailed, 1, 0},
        {"cancelled before the first read",
         [](auto&, auto&, auto& options) { options.cancel = &cancelled; }, ApplyResult::Cancelled,
         0, 0},
    };
    const std::string bytes = image_bytes(10000);
    for (const Row& row : rows) {
        INFO(row.name);
        FakeSource src;
        src.body = bytes;
        FakeSlot slot;
        ApplyOptions options;
        row.arrange(src, slot, options);

        CHECK(apply_from(entry_for(bytes), src, slot, options) == row.result);
        CHECK(slot.begins == row.begins);
        CHECK(slot.aborts == row.aborts);
        CHECK(slot.finishes == (row.result == ApplyResult::FinishFailed ? 1 : 0));
        CHECK(slot.activations == 0);
        CHECK(slot.written.size() <= bytes.size());
        if (row.begins == 0) {
            CHECK(slot.written.empty());
        }
    }
}

namespace {

constexpr std::size_t kSector = 4096;

/// Flash-like: erase sets bytes to 0xff, and a write onto bytes that are not erased fails.
class FakePartition : public PartitionIo {
  public:
    explicit FakePartition(std::size_t size) : mem(size, 0x5a) {}

    std::vector<std::uint8_t> mem;
    std::vector<std::uint64_t> write_offsets;

    std::uint64_t size() const override {
        return mem.size();
    }
    bool erase(std::uint64_t offset, std::uint64_t len, std::string& error) override {
        if (offset % kSector || len % kSector || offset + len > mem.size()) {
            error = "unaligned erase";
            return false;
        }
        std::fill_n(mem.begin() + static_cast<std::ptrdiff_t>(offset), len, 0xff);
        return true;
    }
    bool write(std::uint64_t offset, const std::uint8_t* data, std::size_t len,
               std::string& error) override {
        if (offset + len > mem.size()) {
            error = "write past the partition";
            return false;
        }
        for (std::size_t i = 0; i < len; ++i) {
            if (mem[offset + i] != 0xff) {
                error = "write onto flash that was not erased";
                return false;
            }
        }
        std::copy_n(data, len, mem.begin() + static_cast<std::ptrdiff_t>(offset));
        write_offsets.push_back(offset);
        return true;
    }

    bool header_erased() const {
        return std::all_of(mem.begin(), mem.begin() + kSector,
                           [](std::uint8_t b) { return b == 0xff; });
    }
};

ApplyResult apply_to_partition(const std::string& served, const ImageEntry& image,
                               FakePartition& part) {
    FakeSource src;
    src.body = served;
    src.declared = -1;
    src.chunk = 777; // straddles every sector boundary at a different offset
    HeaderLastWriter writer(part, kSector);
    std::vector<std::uint8_t> buf(4096);
    std::string error;
    return apply_image(image, "http://dl.example/releases/v1.3.0/s.bin", src, writer, buf.data(),
                       buf.size(), nullptr, {}, error);
}

} // namespace

TEST_CASE("Asset write: a good image lands whole, its header sector written last", "[ota_update]") {
    const std::string bytes = image_bytes(3 * kSector + 1234);
    FakePartition part(8 * kSector);

    REQUIRE(apply_to_partition(bytes, entry_for(bytes), part) == ApplyResult::Activated);
    CHECK(std::equal(bytes.begin(), bytes.end(), part.mem.begin(),
                     [](char a, std::uint8_t b) { return static_cast<std::uint8_t>(a) == b; }));
    REQUIRE_FALSE(part.write_offsets.empty());
    CHECK(part.write_offsets.back() == 0);
    CHECK(std::count(part.write_offsets.begin(), part.write_offsets.end(), 0u) == 1);
}

TEST_CASE("Asset write: an image that never verifies leaves nothing mountable", "[ota_update]") {
    const std::string bytes = image_bytes(3 * kSector + 1234);
    FakePartition part(8 * kSector);

    SECTION("the bytes do not hash to the expected sha256") {
        std::string corrupt = bytes;
        corrupt[2 * kSector] ^= 0x01;
        CHECK(apply_to_partition(corrupt, entry_for(bytes), part) == ApplyResult::HashMismatch);
    }
    SECTION("the download ends early") {
        CHECK(apply_to_partition(bytes.substr(0, 2 * kSector), entry_for(bytes), part) ==
              ApplyResult::Truncated);
    }
    CHECK(part.header_erased());
}

TEST_CASE("OTA apply: the erase is noted before the slot begins", "[ota_update]") {
    const std::string bytes = image_bytes(10000);
    FakeSource src;
    src.body = bytes;
    src.fail_after = 3000; // the download drops after it began
    FakeSlot slot;
    int begins_when_noted = -1;
    int erases_noted = 0;
    ApplyOptions options;
    options.before_begin = [&] {
        ++erases_noted;
        begins_when_noted = slot.begins;
    };

    CHECK(apply_from(entry_for(bytes), src, slot, options) == ApplyResult::ReadFailed);
    CHECK(erases_noted == 1);
    // Noted while the slot was still untouched, so a reset during the erase is counted too.
    CHECK(begins_when_noted == 0);
    CHECK(slot.begins == 1);
}

namespace {

/// One failed attempt: how it ended, and whether it had erased the partition first.
struct Attempt {
    ApplyResult result;
    bool erased;
};

RecoveryHistory history_of(std::initializer_list<Attempt> attempts) {
    RecoveryHistory history;
    for (const Attempt& a : attempts) {
        if (a.erased)
            note_recovery_erase(history);
        note_recovery_failure(history, a.result, a.erased);
    }
    return history;
}

constexpr Attempt kNoAnswer{ApplyResult::OpenFailed, false};
constexpr Attempt kDropped{ApplyResult::ReadFailed, true};
constexpr Attempt kWrongBytes{ApplyResult::HashMismatch, true};

} // namespace

TEST_CASE("Asset recovery: only a confirmed image keeps its history across restarts",
          "[ota_update]") {
    // A pending image's count would refuse the same release, unfetched, after the rollback.
    CHECK_FALSE(keeps_recovery_history(true));
    CHECK(keeps_recovery_history(false));
}

TEST_CASE("Asset recovery: a confirmed release image retries a network that never answers",
          "[ota_update]") {
    RecoveryHistory history;
    for (int i = 0; i < 50; ++i)
        note_recovery_failure(history, ApplyResult::OpenFailed, false);
    const RecoveryStep waiting = next_recovery_step(true, false, history);
    CHECK(waiting.action == RecoveryAction::Fetch);
    CHECK(waiting.retry_after_ms == 300'000);
    CHECK(next_recovery_step(true, false, history_of({kNoAnswer})).retry_after_ms == 10'000);
    CHECK(next_recovery_step(true, false, history_of({kNoAnswer, kDropped})).retry_after_ms ==
          20'000);
}

TEST_CASE("Asset recovery: an attempt a power-on reset kills still counts and backs off",
          "[ota_update]") {
    const std::string sha(64, 'c');
    RecoveryHistory history;
    std::string kept; // what NVS holds
    for (int boot = 1; boot <= 3; ++boot) {
        RecoveryHistory run = decode_recovery_history(kept, sha);
        note_boot(run, true); // the supply dip reads as a power-on
        // The erase is counted and kept, then the reset lands before any result.
        note_recovery_erase(run);
        kept = encode_recovery_history(run, sha);
        history = run;
    }
    CHECK(history.failures == 3);
    CHECK(next_recovery_step(true, false, history).retry_after_ms == 40'000);

    // An attempt that erased and then failed is one failure, not two.
    RecoveryHistory once;
    note_recovery_erase(once);
    note_recovery_failure(once, ApplyResult::Truncated, true);
    CHECK(once.failures == 1);
}

TEST_CASE("Asset recovery: the history survives a restart only for the same asset image",
          "[ota_update]") {
    const std::string sha(64, 'c');
    const RecoveryHistory history = history_of({kWrongBytes, kNoAnswer, kDropped});
    const RecoveryHistory back =
        decode_recovery_history(encode_recovery_history(history, sha), sha);
    CHECK(back.failures == 3);
    CHECK(back.hash_failures == 1);
    CHECK(back.erases == 2);

    // A new app build brings another image and starts over.
    CHECK(decode_recovery_history(encode_recovery_history(history, sha), std::string(64, 'd'))
              .failures == 0);
    CHECK(decode_recovery_history("h1 " + sha + " 3 x 1", sha).failures == 0);
    CHECK(decode_recovery_history("", sha).failures == 0);
}

TEST_CASE("OTA select: a board takes only the image its flash layout names", "[ota_update]") {
    const std::string bytes = image_bytes(5000);
    std::string manifest = manifest_json("1.3.0", helix::sha256_hex(bytes), bytes.size());
    // Publish a second image beside `app` under `main`, with a different size.
    const std::string main_entry =
        R"(,"main":{"url":"https://x/releases/v1.3.0/helixscreen-esp32-ktouch-main-v1.3.0.bin","sha256":")" +
        std::string(64, 'b') + R"(","size":7000})";
    manifest.insert(manifest.size() - 3, main_entry);
    const Signed sig = sign_for(manifest, "stable");

    const Selection two_slot = select_from(manifest, sig);
    REQUIRE(two_slot.verdict == Verdict::Available);
    CHECK(two_slot.release.app.file_name == "helixscreen-esp32-ktouch-app-v1.3.0.bin");

    const Selection single_slot =
        select_release(manifest, sig, "stable", test_keys(), "1.2.0", kBoard, kSlotBytes,
                       DowngradePolicy::Refuse, "main");
    REQUIRE(single_slot.verdict == Verdict::Available);
    CHECK(single_slot.release.app.file_name == "helixscreen-esp32-ktouch-main-v1.3.0.bin");
    CHECK(single_slot.release.app.size == 7000);

    // A release that publishes only the two-slot image has nothing for a single-slot board.
    const std::string old_only = manifest_json("1.3.0", helix::sha256_hex(bytes), bytes.size());
    CHECK(select_release(old_only, sign_for(old_only, "stable"), "stable", test_keys(), "1.2.0",
                         kBoard, kSlotBytes, DowngradePolicy::Refuse, "main")
              .verdict == Verdict::NoBuild);
}

TEST_CASE("OTA select: an unusable manifest or app entry is refused", "[ota_update][slow]") {
    // [slow]: each row is its own signed manifest, about 35 ms of SLH-DSA signing apiece.
    const std::string sha(64, 'a');
    std::string oversized = manifest_json("1.3.0", sha, 5000);
    oversized.append(kMaxManifestBytes, ' ');
    const std::string too_large = manifest_json("1.3.0", sha, kSlotBytes + 1);
    struct Row {
        const char* name;
        std::string manifest;
        Verdict verdict;
    };
    const Row rows[] = {
        {"tag is not the version's", manifest_json("1.3.0", sha, 5000, "v1.1.0"),
         Verdict::Malformed},
        {"manifest over the size cap", oversized, Verdict::Malformed},
        {"image larger than the slot", too_large, Verdict::TooLarge},
        {"sha256 not lowercase hex", manifest_json("1.3.0", std::string(64, 'A'), 5000),
         Verdict::BadImageEntry},
        {"size zero", manifest_json("1.3.0", sha, 0), Verdict::BadImageEntry},
        {"no app image for this board",
         R"({"version":"1.3.0","tag":"v1.3.0","assets":{"esp32-ktouch":{"url":"https://x/z.zip"}}})",
         Verdict::NoBuild},
        {"file name leaves the release's directory",
         R"({"version":"1.3.0","tag":"v1.3.0","assets":{"esp32-ktouch":{"app":{"url":"https://x/a%2F..%2Fb.bin","sha256":")" +
             sha + R"(","size":5}}}})",
         Verdict::BadImageEntry},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(select_from(row.manifest, sign_for(row.manifest, "stable")).verdict == row.verdict);
    }
    CHECK(select_from(too_large, sign_for(too_large, "stable"), "stable", "1.2.0", kSlotBytes + 1)
              .verdict == Verdict::Available);
}

TEST_CASE("Asset write: an image larger than the partition erases nothing", "[ota_update]") {
    const std::string bytes = image_bytes(3 * kSector);
    FakePartition part(2 * kSector);

    CHECK(apply_to_partition(bytes, entry_for(bytes), part) == ApplyResult::BeginFailed);
    CHECK(part.mem[0] == 0x5a);
}

/// A body that drops after `drop_at` bytes on its first response, then resumes (206) or restarts.
class DroppingSource : public FakeSource {
  public:
    bool resume = true;
    std::int64_t reopen_total = -2; ///< -2: the body's size
    std::size_t reopens = 0;
    std::uint64_t reopened_at = 0;

    bool reopen(const std::string&, std::uint64_t offset, std::int64_t& total, std::uint64_t& from,
                std::string&) override {
        ++reopens;
        reopened_at = offset;
        from = resume ? offset : 0;
        total = reopen_total == -2 ? static_cast<std::int64_t>(body.size()) : reopen_total;
        pos_ = static_cast<std::size_t>(from);
        fail_after = reopens < fails ? pos_ + drop_at : SIZE_MAX;
        return true;
    }
    std::size_t drop_at = 0, fails = 1;
};

TEST_CASE("read_small: a read that drops resumes, and its limits end a dead link", "[ota_update]") {
    const std::string bytes = image_bytes(3000);
    DroppingSource src;
    src.body = bytes;
    src.drop_at = src.fail_after = 1200;
    std::int64_t now = 0, step = 0;
    int admits = 0;
    SmallReadLimits limits;
    SmallReadHooks hooks{[&] { return now += step; }, [&](std::int64_t ms) { now += ms; },
                         [&](std::size_t, std::string&) { return ++admits > 0; }, [](auto&) {}};
    std::string body, error;

    SECTION("it continues at the byte it reached") {
        CHECK(read_small(src, "u", 4000, body, error, limits, hooks));
        CHECK(body == bytes);
        CHECK(src.reopened_at == 1200);
        CHECK(admits == 1);
    }
    SECTION("a server that restarts at 0 still yields the whole body once") {
        src.resume = false;
        CHECK(read_small(src, "u", 4000, body, error, limits, hooks));
        CHECK(body == bytes);
    }
    SECTION("a length that changes between tries is an error") {
        src.reopen_total = 3001;
        CHECK_FALSE(read_small(src, "u", 4000, body, error, limits, hooks));
    }
    SECTION("a body past its declared length is an error") {
        src.body += "x";
        src.declared = 3000;
        src.fail_after = SIZE_MAX;
        CHECK_FALSE(read_small(src, "u", 4000, body, error, limits, hooks));
    }
    SECTION("a link that keeps dropping ends at the resume limit") {
        src.fails = 100;
        src.drop_at = 0;
        CHECK_FALSE(read_small(src, "u", 4000, body, error, limits, hooks));
        CHECK(src.reopens == static_cast<std::size_t>(limits.max_resumes));
    }
    SECTION("a link that trickles ends at the hard limit") {
        src.fail_after = SIZE_MAX;
        src.chunk = 1;
        step = 100;
        CHECK_FALSE(read_small(src, "u", 4000, body, error, limits, hooks));
        CHECK(body.size() < 3000);
    }
    SECTION("a link that keeps dropping ends at the time limit") {
        src.fails = 100;
        src.drop_at = 0;
        limits.pause_ms = 20000;
        CHECK_FALSE(read_small(src, "u", 4000, body, error, limits, hooks));
        CHECK(now <= limits.budget_ms);
    }
}

TEST_CASE("OTA apply: nothing is begun until the response's first bytes arrive", "[ota_update]") {
    const std::string bytes = image_bytes(10000);
    FakeSource src;
    src.body = bytes;
    FakeSlot slot;
    int erases_noted = 0;
    ApplyOptions options;
    options.before_begin = [&] { ++erases_noted; };

    SECTION("the body fails before its first byte") {
        src.fail_after = 0;
        CHECK(apply_from(entry_for(bytes), src, slot, options) == ApplyResult::ReadFailed);
    }
    SECTION("the body is empty") {
        src.body.clear();
        src.declared = -1;
        CHECK(apply_from(entry_for(bytes), src, slot, options) == ApplyResult::Truncated);
    }
    SECTION("a required length is not declared") {
        src.declared = -1;
        options.require_declared_length = true;
        CHECK(apply_from(entry_for(bytes), src, slot, options) == ApplyResult::LengthMismatch);
    }
    CHECK(slot.begins == 0);
    CHECK(erases_noted == 0);
}

TEST_CASE("Asset recovery: a dev build never fetches", "[ota_update]") {
    // A dev build's version names no published asset image.
    CHECK(next_recovery_step(false, false, {}).action == RecoveryAction::ReflashOverUsb);
    // A pending one returns to its predecessor, whose assets nothing has touched.
    CHECK(next_recovery_step(false, true, {}).action == RecoveryAction::RollBack);
    // A release build fetches at once.
    const RecoveryStep first = next_recovery_step(true, false, {});
    CHECK(first.action == RecoveryAction::Fetch);
    CHECK(first.retry_after_ms == 0);
}

TEST_CASE("Asset recovery: a pending release image rolls back after its attempts", "[ota_update]") {
    RecoveryHistory history;
    for (int i = 1; i < kPendingImageAssetAttempts; ++i) {
        note_recovery_failure(history, ApplyResult::OpenFailed, false);
        CHECK(next_recovery_step(true, true, history).action == RecoveryAction::Fetch);
    }
    note_recovery_erase(history);
    note_recovery_failure(history, ApplyResult::HashMismatch, true);
    CHECK(next_recovery_step(true, true, history).action == RecoveryAction::RollBack);
}

TEST_CASE("Asset recovery: a confirmed release image stops on wrong bytes or on too many erases",
          "[ota_update]") {
    CHECK(
        next_recovery_step(true, false, history_of({kWrongBytes, kNoAnswer, kWrongBytes})).action ==
        RecoveryAction::Fetch);
    CHECK(next_recovery_step(true, false,
                             history_of({kWrongBytes, kNoAnswer, kWrongBytes, kWrongBytes}))
              .action == RecoveryAction::ReflashOverUsb);

    // Downloads that drop after they began each erased the partition.
    RecoveryHistory dropping;
    for (int i = 1; i < kAssetEraseLimit; ++i) {
        note_recovery_erase(dropping);
        note_recovery_failure(dropping, ApplyResult::Truncated, true);
    }
    CHECK(next_recovery_step(true, false, dropping).action == RecoveryAction::Fetch);
    note_recovery_erase(dropping);
    CHECK(next_recovery_step(true, false, dropping).action == RecoveryAction::EraseLimit);

    // Unplugging the board starts the erase count over; a brownout or watchdog reset does not.
    RecoveryHistory after_reset = dropping;
    note_boot(after_reset, false);
    CHECK(next_recovery_step(true, false, after_reset).action == RecoveryAction::EraseLimit);
    note_boot(dropping, true);
    CHECK(next_recovery_step(true, false, dropping).action == RecoveryAction::Fetch);
}
