// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_web_setup_pin.cpp
 * @brief Web Setup's lock PIN gate: locked and unlocked flows, wrong-PIN limits,
 * expiry, and what ends an unlock.
 */

#include "lock_manager.h"
#include "remote_screen_control.h"
#include "web_setup_pin.h"

#include <set>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::web_setup;
using json = nlohmann::json;

namespace {

constexpr const char* kPin = "2468";

/// A gate over a PIN and a clock the case moves by hand.
struct FakeGate {
    bool has_pin = true;
    std::string pin = kPin;
    uint32_t epoch = 1;
    int verifies = 0;
    std::chrono::steady_clock::time_point at{std::chrono::hours(1000)};
    std::set<std::string> unpaired; ///< Tokens no longer paired
    std::vector<std::string> unpair_calls;
    PinGate gate;

    FakeGate() : gate(make_env(this)) {}
    static PinGate::Env make_env(FakeGate* self) {
        PinGate::Env env;
        env.has_pin = [self] { return self->has_pin; };
        env.verify_pin = [self](const std::string& p) {
            ++self->verifies;
            return p == self->pin;
        };
        env.pin_epoch = [self] { return self->epoch; };
        env.now = [self] { return self->at; };
        env.still_paired = [self](const std::string& t) { return !self->unpaired.count(t); };
        env.unpair = [self](const std::string& t) {
            self->unpair_calls.push_back(t);
            self->unpaired.insert(t);
        };
        return env;
    }
    /// The status of an unlock attempt, and its body.
    int unlock(const std::string& token, const std::string& pin, json* body = nullptr) {
        const SetupReply r = gate.unlock(token, json{{"pin", pin}}.dump());
        CHECK(r.body.find(pin) == std::string::npos); // never answered back
        if (body) {
            *body = json::parse(r.body, nullptr, false);
        }
        return r.status;
    }
    bool passes(const std::string& token) {
        return !gate.check(token).has_value();
    }
};

} // namespace

TEST_CASE("web pin: with no PIN set nothing is asked", "[web_setup][web_pin]") {
    FakeGate fx;
    fx.has_pin = false;
    CHECK(fx.passes("tok"));
    CHECK(fx.unlock("tok", "1111") == 200);
    CHECK(fx.verifies == 0);
}

TEST_CASE("web pin: a PIN locks every token until that token unlocks", "[web_setup][web_pin]") {
    FakeGate fx;
    const auto refused = fx.gate.check("tok");
    REQUIRE(refused.has_value());
    CHECK(refused->status == 401);
    CHECK(json::parse(refused->body, nullptr, false)["reason"] == "pin_required");

    json body;
    CHECK(fx.unlock("tok", "1357", &body) == 401);
    CHECK(body["reason"] == "wrong_pin");
    CHECK_FALSE(fx.passes("tok"));

    CHECK(fx.unlock("tok", kPin) == 200);
    CHECK(fx.passes("tok"));
    CHECK_FALSE(fx.passes("other")); // an unlock belongs to one pair token
}

TEST_CASE("web pin: a body that is no PIN is refused without a guess counted",
          "[web_setup][web_pin]") {
    FakeGate fx;
    for (const std::string& body :
         {std::string("not json"), json{{"pin", 2468}}.dump(), json{{"other", "2468"}}.dump(),
          json{{"pin", "24a8"}}.dump(), json{{"pin", ""}}.dump(),
          json{{"pin", std::string(kMaxPinChars + 1, '2')}}.dump()}) {
        INFO(body);
        CHECK(fx.gate.unlock("tok", body).status == 400);
    }
    CHECK(fx.verifies == 0);
    CHECK(fx.unlock("tok", kPin) == 200);
}

TEST_CASE("web pin: wrong PINs are limited per token and in total, the PIN then unchecked",
          "[web_setup][web_pin]") {
    FakeGate fx;
    for (int i = 0; i < kMaxWrongPinsPerToken; ++i) {
        CHECK(fx.unlock("tok", "0000") == 401);
    }
    const int checked = fx.verifies;
    json body;
    CHECK(fx.unlock("tok", kPin, &body) == 429); // the right PIN too, while blocked
    CHECK(body["reason"] == "too_many_tries");
    CHECK(body["retry_after"].get<int>() > 0);
    CHECK(fx.verifies == checked);
    CHECK(fx.unlock("other", kPin) == 200); // another token is not held up

    fx.at += kWrongPinWindow;
    CHECK(fx.unlock("tok", kPin) == 200);

    SECTION("every token together") {
        fx.at += kWrongPinWindow;
        int wrong = 0;
        for (int t = 0; wrong < kMaxWrongPinsTotal; ++t) {
            for (int i = 0; i < kMaxWrongPinsPerToken - 1 && wrong < kMaxWrongPinsTotal; ++i) {
                CHECK(fx.unlock("t" + std::to_string(t), "0000") == 401);
                ++wrong;
            }
        }
        CHECK(fx.unlock("fresh", kPin) == 429);
        fx.at += kWrongPinWindow;
        CHECK(fx.unlock("fresh", kPin) == 200);
    }
}

TEST_CASE("web pin: an unlock ends when idle, and at its cap however busy",
          "[web_setup][web_pin]") {
    FakeGate fx;
    REQUIRE(fx.unlock("tok", kPin) == 200);

    SECTION("idle") {
        fx.at += kUnlockIdle - std::chrono::seconds(1);
        CHECK(fx.passes("tok")); // a request keeps it going
        fx.at += kUnlockIdle - std::chrono::seconds(1);
        CHECK(fx.passes("tok"));
        fx.at += kUnlockIdle;
        CHECK_FALSE(fx.passes("tok"));
        CHECK_FALSE(fx.passes("tok")); // gone, not paused
    }
    SECTION("cap") {
        const auto step = kUnlockIdle - std::chrono::minutes(1);
        auto used = std::chrono::steady_clock::duration::zero();
        while (used + step < kUnlockMax) {
            fx.at += step;
            used += step;
            REQUIRE(fx.passes("tok"));
        }
        fx.at += step;
        CHECK_FALSE(fx.passes("tok"));
    }
}

TEST_CASE("web pin: forgetting ends every unlock and resets the counts", "[web_setup][web_pin]") {
    FakeGate fx;
    REQUIRE(fx.unlock("tok", kPin) == 200);
    for (int i = 0; i < kMaxWrongPinsPerToken; ++i) {
        fx.unlock("bad", "0000");
    }
    REQUIRE(fx.unlock("bad", kPin) == 429);
    fx.gate.forget();
    CHECK_FALSE(fx.passes("tok"));
    CHECK(fx.unlock("bad", kPin) == 200);
}

TEST_CASE("web pin: removing or changing the device's PIN ends an unlock", "[web_setup][web_pin]") {
    auto& lock = LockManager::instance();
    lock.remove_pin();
    PinGate gate(app_pin_env(std::make_shared<PairingStore>(
        "123456", std::vector<std::string>{"tok"}, PairingStore::Persist{})));
    REQUIRE(lock.set_pin(kPin));
    REQUIRE(gate.unlock("tok", json{{"pin", kPin}}.dump()).status == 200);
    REQUIRE_FALSE(gate.check("tok").has_value());

    lock.remove_pin();
    CHECK_FALSE(gate.check("tok").has_value()); // no PIN: nothing asked
    REQUIRE(lock.set_pin(kPin));                // the same PIN set again is a new one
    CHECK(gate.check("tok").has_value());

    REQUIRE(gate.unlock("tok", json{{"pin", kPin}}.dump()).status == 200);
    REQUIRE(lock.set_pin("1357"));
    CHECK(gate.check("tok").has_value());
    lock.remove_pin();
}

TEST_CASE("web pin: a token that keeps guessing across windows is unpaired",
          "[web_setup][web_pin]") {
    FakeGate fx;
    REQUIRE(fx.unlock("tok", kPin) == 200);
    // A right PIN starts the count over.
    for (int i = 0; i < kMaxWrongPinsBeforeUnpair - 1; ++i) {
        if (i > 0 && i % kMaxWrongPinsPerToken == 0) {
            fx.at += kWrongPinWindow;
        }
        REQUIRE(fx.unlock("tok", "0000") == 401);
    }
    fx.at += kWrongPinWindow;
    REQUIRE(fx.unlock("tok", kPin) == 200);
    for (int i = 0; i < kMaxWrongPinsBeforeUnpair - 1; ++i) {
        if (i > 0 && i % kMaxWrongPinsPerToken == 0) {
            fx.at += kWrongPinWindow;
        }
        REQUIRE(fx.unlock("tok", "0000") == 401);
    }
    CHECK(fx.unpair_calls.empty());

    json body;
    CHECK(fx.unlock("tok", "0000", &body) == 401);
    CHECK(body["reason"] == "unpaired");
    CHECK(fx.unpair_calls == std::vector<std::string>{"tok"});
    CHECK_FALSE(fx.passes("tok")); // its unlock went with it
}

TEST_CASE("web pin: what the gate holds for a token goes when the token is unpaired",
          "[web_setup][web_pin]") {
    FakeGate fx;
    for (int i = 0; i < kMaxWrongPinsPerToken; ++i) {
        REQUIRE(fx.unlock("old", "0000") == 401);
    }
    REQUIRE(fx.unlock("old", kPin) == 429);
    fx.unpaired.insert("old"); // forgotten on the screen, say, then the same token returns
    fx.unlock("other", "1111");
    fx.unpaired.erase("old");
    CHECK(fx.unlock("old", kPin) == 200);
}

TEST_CASE("web pin: unpairing in the app takes the token out of the pairing store, saved",
          "[web_setup][web_pin]") {
    const std::string token(32, 'd');
    const std::string other(32, 'e');
    std::vector<std::string> saved;
    PairingStore::Persist persist;
    persist.save_tokens = [&saved](const std::vector<std::string>& t) { saved = t; };
    auto store =
        std::make_shared<PairingStore>("123456", std::vector<std::string>{token, other}, persist);
    auto& lock = LockManager::instance();
    lock.remove_pin();
    REQUIRE(lock.set_pin(kPin));
    PinGate::Env env = app_pin_env(store);
    auto at = std::chrono::steady_clock::time_point(std::chrono::hours(1000));
    env.now = [&at] { return at; };
    PinGate gate(env);

    const std::string wrong = json{{"pin", "0000"}}.dump();
    for (int i = 0; i < kMaxWrongPinsBeforeUnpair; ++i) {
        if (i > 0 && i % kMaxWrongPinsPerToken == 0) {
            at += kWrongPinWindow;
        }
        gate.unlock(token, wrong);
    }
    CHECK_FALSE(store->holds(token));
    CHECK(store->holds(other));
    CHECK(saved == std::vector<std::string>{other});
    lock.remove_pin();
}
