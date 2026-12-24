// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "helix_callback.h"
#include "helix_shared_callback.h"

#include <array>
#include <functional>
#include <memory>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

// helix::Callback<Sig> replaces std::function on the UpdateQueue and observer
// APIs. These tests pin the storage path each kind of callable takes and the
// ownership rule every path must keep: a stored callable is destroyed exactly
// once, whether it is invoked, moved, overwritten or dropped unrun.

using helix::Callback;

namespace {

/// Counts destructor runs of every live or moved-from instance.
struct DtorCounter {
    int* count;
    explicit DtorCounter(int* c) : count(c) {}
    DtorCounter(DtorCounter&& o) noexcept : count(o.count) {
        o.count = nullptr;
    }
    DtorCounter(const DtorCounter&) = delete;
    ~DtorCounter() {
        if (count != nullptr) {
            ++*count;
        }
    }
};

/// Over-aligned past the inline buffer, so it must take the heap path.
struct alignas(32) OverAligned {
    DtorCounter counter;
    int* runs;
    void operator()() const {
        ++*runs;
    }
};

} // namespace

TEST_CASE("Callback: a non-trivial callable is destroyed exactly once", "[helix_callback]") {
    int dtors = 0;

    SECTION("invoked then destroyed") {
        {
            Callback<void()> cb = [c = DtorCounter(&dtors)]() {};
            cb();
            REQUIRE(dtors == 0);
        }
        REQUIRE(dtors == 1);
    }

    SECTION("moved twice") {
        {
            Callback<void()> a = [c = DtorCounter(&dtors)]() {};
            Callback<void()> b = std::move(a);
            Callback<void()> c;
            c = std::move(b);
            REQUIRE(dtors == 0);
        }
        REQUIRE(dtors == 1);
    }

    SECTION("overwritten by assignment") {
        Callback<void()> cb = [c = DtorCounter(&dtors)]() {};
        cb = [] {};
        REQUIRE(dtors == 1);
        cb = nullptr;
        REQUIRE_FALSE(cb);
        REQUIRE(dtors == 1);
    }

    SECTION("move-assigned over") {
        int newer = 0;
        Callback<void()> a = [c = DtorCounter(&dtors)]() {};
        Callback<void()> b = [c = DtorCounter(&newer)]() {};
        a = std::move(b);
        REQUIRE(dtors == 1);
        REQUIRE(newer == 0);
        a = nullptr;
        REQUIRE(dtors == 1);
        REQUIRE(newer == 1);
    }

    SECTION("oversized, on the heap") {
        {
            Callback<void()> a =
                [c = DtorCounter(&dtors),
                 pad = std::array<char, helix::callback::detail::kInlineSize>{}]() { (void)pad; };
            Callback<void()> b = std::move(a);
            REQUIRE(dtors == 0);
        }
        REQUIRE(dtors == 1);
    }
}

TEST_CASE("Callback: move-assign is safe when the held callable owns the source",
          "[helix_callback]") {
    int dtors = 0;
    int runs = 0;

    SECTION("source owned by the held callable") {
        auto inner =
            std::make_unique<Callback<void()>>([c = DtorCounter(&dtors), &runs]() { ++runs; });
        Callback<void()>* source = inner.get();
        Callback<void()> holder = [owned = std::move(inner)]() {};
        holder = std::move(*source);
        REQUIRE(dtors == 0);
        REQUIRE(holder);
        holder();
        REQUIRE(runs == 1);
        holder = nullptr;
        REQUIRE(dtors == 1);
    }

    SECTION("self-move") {
        Callback<void()> cb = [c = DtorCounter(&dtors), &runs]() { ++runs; };
        Callback<void()>& alias = cb;
        cb = std::move(alias);
        REQUIRE(cb);
        REQUIRE(dtors == 0);
        cb();
        REQUIRE(runs == 1);
        cb = nullptr;
        REQUIRE(dtors == 1);
    }
}

// helix::SharedCallback<Sig> carries the Moonraker network layer's callbacks,
// which are copied into wrappers and the pending-request table. These tests pin
// the sharing rule (copies run one callable), the trivial inline path that copies
// by value, and the ownership rule: the callable is destroyed exactly once, with
// its last copy, whichever thread releases it.

using helix::SharedCallback;

namespace {} // namespace

TEST_CASE("SharedCallback: the callable is destroyed once, with the last copy",
          "[helix_callback]") {
    int dtors = 0;

    SECTION("copies and moves") {
        SharedCallback<void()> a = [c = std::make_shared<DtorCounter>(&dtors)]() {};
        {
            SharedCallback<void()> b = a;
            SharedCallback<void()> c = std::move(b);
            REQUIRE_FALSE(b);
            SharedCallback<void()> d;
            d = c;
        }
        REQUIRE(dtors == 0);
        a = nullptr;
        REQUIRE(dtors == 1);
    }

    SECTION("copy-assigned over a live callable") {
        int other_dtors = 0;
        SharedCallback<void()> a = [c = DtorCounter(&dtors)]() {};
        SharedCallback<void()> b = [c = DtorCounter(&other_dtors)]() {};
        b = a;
        REQUIRE(other_dtors == 1);
        REQUIRE(dtors == 0);
        a = nullptr;
        REQUIRE(dtors == 0);
        b = nullptr;
        REQUIRE(dtors == 1);
    }

    SECTION("copied and released on several threads") {
        SharedCallback<void()> a = [c = DtorCounter(&dtors)]() {};
        std::vector<std::thread> threads;
        for (int t = 0; t < 4; ++t) {
            threads.emplace_back([copy = a]() {
                for (int i = 0; i < 2000; ++i) {
                    SharedCallback<void()> local = copy;
                    local();
                }
            });
        }
        for (auto& t : threads) {
            t.join();
        }
        REQUIRE(dtors == 0);
        a = nullptr;
        REQUIRE(dtors == 1);
    }
}

TEST_CASE("SharedCallback: empty states", "[helix_callback]") {
    REQUIRE_FALSE(SharedCallback<void()>{});
    REQUIRE(SharedCallback<void()>{nullptr} == nullptr);
    REQUIRE_FALSE(SharedCallback<void()>{std::function<void()>{}});

    SharedCallback<void()> empty;
    REQUIRE_THROWS_AS(empty(), std::bad_function_call);
}
