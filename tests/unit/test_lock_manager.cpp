// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "../lvgl_test_fixture.h"
#include "../test_helpers/lock_manager_test_access.h"
#include "core/secret_compare.h"
#include "lock_manager.h"
#include "system/sha256_util.h"

#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::PinAttempt;
using Result = helix::PinAttempt::Result;
using std::chrono::seconds;

namespace {

/// The answer to @p pin, with the result and wait in one comparable value.
std::pair<Result, int> answer_to(const std::string& pin,
                                 helix::PinSource source = helix::PinSource::Local) {
    const PinAttempt a = helix::LockManager::instance().attempt_pin(pin, source);
    return {a.result, a.wait_seconds};
}

/// Misses @p n times, moving @p clock past each wait so every miss is checked.
void miss(LockManagerFakeClock& clock, int n, helix::PinSource source = helix::PinSource::Local) {
    for (int i = 0; i < n; ++i) {
        const PinAttempt a = helix::LockManager::instance().attempt_pin("0000", source);
        REQUIRE(a.result == Result::Wrong);
        clock.at += seconds(a.wait_seconds);
    }
}

} // namespace

TEST_CASE("LockManager: no PIN set by default", "[lock]") {
    auto& mgr = helix::LockManager::instance();
    LockManagerTestAccess::reset(mgr);

    CHECK_FALSE(mgr.has_pin());
    CHECK_FALSE(mgr.is_locked());
}

TEST_CASE("LockManager: set and verify PIN", "[lock]") {
    auto& mgr = helix::LockManager::instance();
    LockManagerTestAccess::reset(mgr);

    mgr.set_pin("1234");
    CHECK(mgr.has_pin());
    CHECK(mgr.attempt_pin("1234", helix::PinSource::Local).result == Result::Accepted);
    CHECK(mgr.attempt_pin("0000", helix::PinSource::Local).result == Result::Wrong);
    CHECK(mgr.attempt_pin("12345", helix::PinSource::Local).result == Result::Wrong);
    CHECK(mgr.attempt_pin("", helix::PinSource::Local).result == Result::Wrong);
    mgr.remove_pin();
}

TEST_CASE("LockManager: the same PIN stored twice gives two hashes, each verifying", "[lock]") {
    LockManagerFakeClock clock;
    auto& mgr = helix::LockManager::instance();

    REQUIRE(mgr.set_pin("1234"));
    const std::string first = LockManagerTestAccess::pin_hash(mgr);
    CHECK(answer_to("1234") == std::pair{Result::Accepted, 0});
    REQUIRE(mgr.set_pin("1234"));
    const std::string second = LockManagerTestAccess::pin_hash(mgr);
    CHECK(answer_to("1234") == std::pair{Result::Accepted, 0});

    CHECK(first.rfind("pbkdf2-sha512$", 0) == 0);
    CHECK(first != second); // a salt of its own
    CHECK(first.find(helix::sha256_hex("1234")) == std::string::npos);
}

TEST_CASE("LockManager: every stored PIN record carries its own random 16-byte salt", "[lock]") {
    LockManagerFakeClock clock;
    auto& mgr = helix::LockManager::instance();

    // pbkdf2-sha512$<iters>$<32 hex salt>$<hex key>
    struct Record {
        std::string salt;
        std::string key;
    };
    const auto parse = [](const std::string& record) {
        std::vector<std::string> parts;
        size_t from = 0;
        for (size_t at; (at = record.find('$', from)) != std::string::npos; from = at + 1) {
            parts.push_back(record.substr(from, at - from));
        }
        parts.push_back(record.substr(from));
        REQUIRE(parts.size() == 4);
        return Record{parts[2], parts[3]};
    };

    REQUIRE(mgr.set_pin("1234"));
    const Record first = parse(LockManagerTestAccess::pin_hash(mgr));
    REQUIRE(mgr.set_pin("1234"));
    const Record second = parse(LockManagerTestAccess::pin_hash(mgr));

    for (const Record* r : {&first, &second}) {
        CHECK(r->salt.size() == 32);
        CHECK(r->salt.find_first_not_of("0123456789abcdef") == std::string::npos);
        CHECK(r->salt != std::string(32, '0'));
    }
    CHECK(first.salt != second.salt);
    CHECK(first.key != second.key);
}

TEST_CASE("LockManager: the PIN key is PBKDF2-HMAC-SHA512", "[lock]") {
    // Expected keys from Python's hashlib.pbkdf2_hmac('sha512', ...)[:32].
    CHECK(helix::pin_kdf_hex("password", "salt", 1) ==
          "867f70cf1ade02cff3752599a3a53dc4af34c7a669815ae5d513554e1c8cf252");
    CHECK(helix::pin_kdf_hex("password", "salt", 2) ==
          "e1d9c16aa681708a45f5c7c4e215ceb66e011a2e9f0040713f18aefdb866d53c");
}

TEST_CASE("LockManager: the stored PIN record is the one release/1.1 writes", "[lock]") {
    // The same case, with the same literal, is in release/1.1's test_lock_manager.cpp:
    // change one, change both. Key from hashlib.pbkdf2_hmac('sha512', b'1234',
    // bytes(range(16)), 4000)[:32].
    const std::string salt{"\x00\x01\x02\x03\x04\x05\x06\x07\x08\x09\x0a\x0b\x0c\x0d\x0e\x0f", 16};
    CHECK(helix::pin_record("1234", salt) ==
          "pbkdf2-sha512$4000$000102030405060708090a0b0c0d0e0f$"
          "cd6937de89d79703ea0620c5faeb50bee2f433ae47c0925c04a4e6c33665559b");
}

TEST_CASE("LockManager: a stored PIN is checked with the salt and rounds it names", "[lock]") {
    LockManagerFakeClock clock;
    auto& mgr = helix::LockManager::instance();
    // hashlib.pbkdf2_hmac('sha512', b'1234', b'0123456789abcdef', 1200)[:32]
    LockManagerTestAccess::set_pin_hash(
        mgr, "pbkdf2-sha512$1200$30313233343536373839616263646566$"
             "14de4bb835d7089051337eef2b837476f90db14848aa4ed364b14dad2937c046");

    CHECK(answer_to("4321").first == Result::Wrong);
    CHECK(answer_to("1234").first == Result::Accepted);
}

TEST_CASE("LockManager: a stored record outside the format verifies no PIN", "[lock]") {
    // Each key is the right one for PIN 1234 (hashlib), so only the format check refuses it.
    LockManagerFakeClock clock;
    auto& mgr = helix::LockManager::instance();
    SECTION("64000 rounds, the most a record may name, is read") {
        LockManagerTestAccess::set_pin_hash(
            mgr, "pbkdf2-sha512$64000$30313233343536373839616263646566$"
                 "88f8c99e27f1af7932182cada924b40a671aa0b07f793bb47f14fbefbe2a712d");
        CHECK(answer_to("1234").first == Result::Accepted);
    }
    SECTION("64001 rounds") {
        LockManagerTestAccess::set_pin_hash(
            mgr, "pbkdf2-sha512$64001$30313233343536373839616263646566$"
                 "a579247341df4ffccf44ac570661f7d0edc0e38b51b0262d8ad483c2bf9cbbc1");
        CHECK(answer_to("1234").first == Result::Wrong);
    }
    SECTION("a 15-byte salt") {
        LockManagerTestAccess::set_pin_hash(
            mgr, "pbkdf2-sha512$1200$303132333435363738396162636465$"
                 "ce13d2201894aca647f91b55085e062204255aba5db368b765a4c6a2efcf8d49");
        CHECK(answer_to("1234").first == Result::Wrong);
    }
}

TEST_CASE("LockManager: an unsalted SHA-256 PIN verifies once, then is stored salted", "[lock]") {
    LockManagerFakeClock clock;
    auto& mgr = helix::LockManager::instance();
    const std::string legacy = "03ac674216f3e15c761ee1a5e255f067953623c8b388b4459e13f978d7c846f4";
    LockManagerTestAccess::set_pin_hash(mgr, legacy); // sha256("1234")
    const uint32_t epoch = mgr.pin_epoch();

    SECTION("a wrong PIN leaves it as it is") {
        CHECK(answer_to("4321").first == Result::Wrong);
        CHECK(LockManagerTestAccess::pin_hash(mgr) == legacy);
    }
    SECTION("the right PIN rewrites and saves it") {
        CHECK(answer_to("1234").first == Result::Accepted);
        const std::string moved = LockManagerTestAccess::pin_hash(mgr);
        CHECK(moved.rfind("pbkdf2-sha512$", 0) == 0);
        CHECK(mgr.pin_epoch() == epoch); // the same PIN: nothing granted under it ends

        LockManagerTestAccess::restart(mgr);
        CHECK(LockManagerTestAccess::pin_hash(mgr) == moved);
        CHECK(answer_to("1234").first == Result::Accepted);
        CHECK(answer_to("4321").first == Result::Wrong);
    }
}

TEST_CASE("LockManager: misses before the fifth start no wait", "[lock]") {
    LockManagerFakeClock clock;
    auto& mgr = helix::LockManager::instance();
    REQUIRE(mgr.set_pin("1234"));

    for (int i = 0; i < 4; ++i) {
        CHECK(answer_to("0000") == std::pair{Result::Wrong, 0});
    }
    CHECK(mgr.retry_wait_seconds(helix::PinSource::Local) == 0);
    CHECK(answer_to("1234") == std::pair{Result::Accepted, 0});
}

TEST_CASE("LockManager: the fifth miss starts a wait in which no PIN is taken", "[lock]") {
    LockManagerFakeClock clock;
    auto& mgr = helix::LockManager::instance();
    REQUIRE(mgr.set_pin("1234"));
    mgr.lock();
    miss(clock, 4);

    CHECK(answer_to("0000") == std::pair{Result::Wrong, 30});
    CHECK(mgr.try_unlock("1234", helix::PinSource::Local).result ==
          Result::Refused); // the right PIN too
    CHECK(mgr.is_locked());
    clock.at += seconds(29);
    CHECK(answer_to("1234") == std::pair{Result::Refused, 1});
    CHECK(mgr.retry_wait_seconds(helix::PinSource::Local) == 1);

    clock.at += seconds(1);
    CHECK(mgr.retry_wait_seconds(helix::PinSource::Local) == 0);
    CHECK(mgr.try_unlock("1234", helix::PinSource::Local).result == Result::Accepted);
    CHECK_FALSE(mgr.is_locked());
}

TEST_CASE("LockManager: each further miss doubles the wait, up to 15 minutes", "[lock]") {
    LockManagerFakeClock clock;
    REQUIRE(helix::LockManager::instance().set_pin("1234"));
    miss(clock, 4);

    std::vector<int> waits;
    for (int i = 0; i < 7; ++i) {
        const auto [result, wait] = answer_to("0000");
        REQUIRE(result == Result::Wrong);
        waits.push_back(wait);
        clock.at += seconds(wait);
    }
    CHECK(waits == std::vector<int>{30, 60, 120, 240, 480, 900, 900});
}

TEST_CASE("LockManager: a right PIN starts the miss count over", "[lock]") {
    LockManagerFakeClock clock;
    REQUIRE(helix::LockManager::instance().set_pin("1234"));
    miss(clock, 6);
    REQUIRE(answer_to("1234").first == Result::Accepted);

    miss(clock, 4); // each with no wait, or miss() would have moved the clock
    CHECK(answer_to("0000") == std::pair{Result::Wrong, 30});
}

TEST_CASE("LockManager: a remote wait never refuses a local PIN", "[lock]") {
    LockManagerFakeClock clock;
    auto& mgr = helix::LockManager::instance();
    REQUIRE(mgr.set_pin("1234"));
    miss(clock, 4, helix::PinSource::Remote);
    REQUIRE(answer_to("0000", helix::PinSource::Remote) == std::pair{Result::Wrong, 30});
    REQUIRE(answer_to("1234", helix::PinSource::Remote).first == Result::Refused);

    CHECK(mgr.retry_wait_seconds(helix::PinSource::Local) == 0);
    CHECK(answer_to("0000") == std::pair{Result::Wrong, 0}); // a local miss, still free
    CHECK(answer_to("1234") == std::pair{Result::Accepted, 0});
    // The right local PIN cleared the remote count too.
    CHECK(mgr.retry_wait_seconds(helix::PinSource::Remote) == 0);
    miss(clock, 4, helix::PinSource::Remote);
    CHECK(answer_to("0000", helix::PinSource::Remote) == std::pair{Result::Wrong, 30});
}

TEST_CASE("LockManager: a right remote PIN clears the local count", "[lock]") {
    LockManagerFakeClock clock;
    REQUIRE(helix::LockManager::instance().set_pin("1234"));
    miss(clock, 6);
    REQUIRE(answer_to("1234", helix::PinSource::Remote).first == Result::Accepted);
    miss(clock, 4);
    CHECK(answer_to("0000") == std::pair{Result::Wrong, 30});
}

TEST_CASE("LockManager: a restart keeps the miss count and starts its wait again", "[lock]") {
    LockManagerFakeClock clock;
    auto& mgr = helix::LockManager::instance();
    REQUIRE(mgr.set_pin("1234"));

    SECTION("in a wait") {
        miss(clock, 5);
        CHECK(answer_to("0000") == std::pair{Result::Wrong, 60});
        clock.at += seconds(50);
        LockManagerTestAccess::restart(mgr);
        CHECK(mgr.retry_wait_seconds(helix::PinSource::Local) == 60);
        clock.at += seconds(60);
        CHECK(answer_to("1234").first == Result::Accepted); // it still ends
    }
    SECTION("a remote one, kept apart") {
        miss(clock, 5, helix::PinSource::Remote);
        LockManagerTestAccess::restart(mgr);
        CHECK(mgr.retry_wait_seconds(helix::PinSource::Remote) == 30);
        CHECK(mgr.retry_wait_seconds(helix::PinSource::Local) == 0);
    }
    SECTION("before one") {
        miss(clock, 4);
        LockManagerTestAccess::restart(mgr);
        CHECK(mgr.retry_wait_seconds(helix::PinSource::Local) == 0);
        CHECK(answer_to("0000") == std::pair{Result::Wrong, 30});
    }
}

TEST_CASE("LockManager: lock and unlock", "[lock]") {
    auto& mgr = helix::LockManager::instance();
    LockManagerTestAccess::reset(mgr);
    mgr.set_pin("5678");

    CHECK_FALSE(mgr.is_locked());

    mgr.lock();
    CHECK(mgr.is_locked());

    CHECK(mgr.try_unlock("0000", helix::PinSource::Local).result == Result::Wrong);
    CHECK(mgr.is_locked());

    CHECK(mgr.try_unlock("5678", helix::PinSource::Local).result == Result::Accepted);
    CHECK_FALSE(mgr.is_locked());
}

TEST_CASE("LockManager: lock without PIN does nothing", "[lock]") {
    auto& mgr = helix::LockManager::instance();
    LockManagerTestAccess::reset(mgr);

    mgr.lock();
    CHECK_FALSE(mgr.is_locked());
}

TEST_CASE("LockManager: remove PIN unlocks", "[lock]") {
    auto& mgr = helix::LockManager::instance();
    LockManagerTestAccess::reset(mgr);
    mgr.set_pin("1234");
    mgr.lock();
    CHECK(mgr.is_locked());

    mgr.remove_pin();
    CHECK_FALSE(mgr.has_pin());
    CHECK_FALSE(mgr.is_locked());
}

TEST_CASE("LockManager: PIN validation rejects invalid lengths", "[lock]") {
    auto& mgr = helix::LockManager::instance();
    LockManagerTestAccess::reset(mgr);

    CHECK_FALSE(mgr.set_pin("123"));     // too short
    CHECK_FALSE(mgr.set_pin("1234567")); // too long
    CHECK_FALSE(mgr.has_pin());

    CHECK_FALSE(mgr.set_pin("abcd")); // non-digit characters
    CHECK_FALSE(mgr.set_pin("12a4")); // mixed
    CHECK_FALSE(mgr.has_pin());

    CHECK(mgr.set_pin("1234")); // 4 digits OK
    mgr.remove_pin();
    CHECK(mgr.set_pin("12345")); // 5 digits OK
    mgr.remove_pin();
    CHECK(mgr.set_pin("123456")); // 6 digits OK
}

TEST_CASE("LockManager: auto-lock setting", "[lock]") {
    auto& mgr = helix::LockManager::instance();
    LockManagerTestAccess::reset(mgr);

    CHECK_FALSE(mgr.auto_lock_enabled());

    mgr.set_auto_lock(true);
    CHECK(mgr.auto_lock_enabled());

    mgr.set_auto_lock(false);
    CHECK_FALSE(mgr.auto_lock_enabled());
}

TEST_CASE("LockManager: lock is idempotent", "[lock]") {
    auto& mgr = helix::LockManager::instance();
    LockManagerTestAccess::reset(mgr);
    mgr.set_pin("1234");

    mgr.lock();
    mgr.lock(); // second call should be harmless
    CHECK(mgr.is_locked());

    CHECK(mgr.try_unlock("1234", helix::PinSource::Local).result == Result::Accepted);
    CHECK_FALSE(mgr.is_locked());
}

TEST_CASE("LockManager: set_pin while locked updates PIN", "[lock]") {
    auto& mgr = helix::LockManager::instance();
    LockManagerTestAccess::reset(mgr);
    mgr.set_pin("1234");
    mgr.lock();

    CHECK(mgr.set_pin("5678")); // change PIN while locked
    CHECK(mgr.is_locked());     // stays locked
    CHECK(mgr.try_unlock("1234", helix::PinSource::Local).result == Result::Wrong);
    CHECK(mgr.try_unlock("5678", helix::PinSource::Local).result == Result::Accepted);
}

TEST_CASE_METHOD(LVGLTestFixture, "LockManager: lock_pin_set follows setting and removing the PIN",
                 "[lock]") {
    auto& mgr = helix::LockManager::instance();
    mgr.remove_pin();
    mgr.init_subjects();
    lv_subject_t* pin_set = lv_xml_get_subject(nullptr, "lock_pin_set");
    REQUIRE(pin_set != nullptr);

    REQUIRE(mgr.set_pin("1234"));
    CHECK(lv_subject_get_int(pin_set) == 1);
    mgr.remove_pin();
    CHECK(lv_subject_get_int(pin_set) == 0);
}

TEST_CASE("LockManager: setting or removing the PIN moves its epoch", "[lock]") {
    auto& mgr = helix::LockManager::instance();
    LockManagerTestAccess::reset(mgr);

    const uint32_t start = mgr.pin_epoch();
    mgr.set_pin("1234");
    const uint32_t set = mgr.pin_epoch();
    CHECK(set != start);
    CHECK(mgr.attempt_pin("1234", helix::PinSource::Local).result ==
          Result::Accepted); // a right PIN changes nothing
    CHECK(mgr.pin_epoch() == set);
    mgr.set_pin("5678"); // a change, though a PIN was set already
    CHECK(mgr.pin_epoch() != set);
    const uint32_t changed = mgr.pin_epoch();
    mgr.remove_pin();
    CHECK(mgr.pin_epoch() != changed);
}

TEST_CASE("secret_equal compares whole secrets", "[lock]") {
    CHECK(helix::secret_equal("abc123", "abc123"));
    CHECK_FALSE(helix::secret_equal("abc123", "abc124"));
    CHECK_FALSE(helix::secret_equal("xbc123", "abc123"));
    CHECK_FALSE(helix::secret_equal("abc12", "abc123"));
    CHECK(helix::secret_equal("", ""));
}
