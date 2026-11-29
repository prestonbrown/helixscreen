#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# A helix::SharedCallback never becomes a std::function: an empty one would become a
# non-empty std::function whose call aborts. The refusal is a static_assert inside a
# function body, which no type trait can see, so these cases compile small files
# against include/helix_shared_callback.h with -fsyntax-only and read the verdict.

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    REPO_ROOT="$PWD"
    load helpers
    # CXX may be a command line (make exports `ccache c++`), so it is split into words.
    read -ra CXX_CMD <<<"${CXX:-c++}"
    command -v "${CXX_CMD[0]}" >/dev/null || skip "no C++ compiler"
    SRC="$BATS_TEST_TMPDIR/case.cpp"
    REFUSAL="a SharedCallback is never allocated with a plain new"
}

# Compile $SRC against the tree's headers; the body comes from stdin.
compile_case() {
    {
        printf '#include "helix_shared_callback.h"\n#include <functional>\n#include <memory>\n#include <vector>\n'
        printf 'using Ok = helix::SharedCallback<void()>;\n'
        printf 'using Err = helix::SharedCallback<void(const int&)>;\n'
        printf 'void take(std::function<void()>) {}\n'
        cat
    } > "$SRC"
    run "${CXX_CMD[@]}" -std=c++17 -fsyntax-only -I "$REPO_ROOT/include" \
        -isystem "$REPO_ROOT/lib/spdlog/include" "$SRC"
}

uses_libcxx() {
    printf '#include <functional>\n' | "${CXX_CMD[@]}" -std=c++17 -dM -E -x c++ - | grep -q _LIBCPP_VERSION
}

@test "passing one where a std::function parameter is expected is refused" {
    compile_case <<'EOF'
void f(Ok ok) { take(ok); }
EOF
    [ "$status" -ne 0 ]
    uses_libcxx || contains "$REFUSAL" "$output"
}

@test "direct-initializing, assigning or emplacing a std::function, or make_unique, is refused" {
    uses_libcxx && skip "libc++ allocates through std::allocator and accepts these"
    for body in 'std::function<void()> g(ok);' \
        'std::function<void()> g; g = ok;' \
        'std::vector<std::function<void()>> v; v.emplace_back(ok);' \
        'auto boxed = std::make_unique<Ok>(ok);'; do
        compile_case <<EOF
void f(Ok ok) { $body }
EOF
        [ "$status" -ne 0 ]
        contains "$REFUSAL" "$output"
    done
}

@test "every way it is called, held and handed on still compiles" {
    compile_case <<'EOF'
#include <optional>
void f(Ok ok, const Err& err) {
    ok();
    err(1);
    std::move(ok)();
    auto by_value = [ok]() { ok(); };
    by_value();
    take([ok]() { if (ok) ok(); });
    std::function<void(const int&)> wrapped = [err](const int& e) { if (err) err(e); };
    helix::Callback<void()> moved_on{ok};
    std::vector<Ok> held{ok};
    held.emplace_back(ok);
    std::optional<Ok> maybe;
    maybe.emplace(ok);
    auto shared = std::make_shared<Ok>(ok);
    alignas(Ok) unsigned char slot[sizeof(Ok)];
    Ok* placed = new (slot) Ok(ok);
    placed->~Ok();
    (void)wrapped;
}
EOF
    [ "$status" -eq 0 ]
}
