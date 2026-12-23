// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// helix::Callback<Sig> replaces std::function on the UpdateQueue and observer
// APIs. These tests pin the storage path each kind of callable takes and the
// ownership rule every path must keep: a stored callable is destroyed exactly
// once, whether it is invoked, moved, overwritten or dropped unrun.

#include "helix_callback.h"

#include <array>
#include <memory>

#include "../catch_amalgamated.hpp"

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
