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

@test "passing one as a std::function, building a std::function from it, or make_unique is refused" {
    local body bodies=('take(ok);')
    # libc++ allocates through std::allocator, so it refuses only the first.
    uses_libcxx || bodies+=('std::function<void()> g(ok);'
        'std::function<void()> g; g = ok;'
        'std::vector<std::function<void()>> v; v.emplace_back(ok);'
        'auto boxed = std::make_unique<Ok>(ok);')
    for body in "${bodies[@]}"; do
        compile_case <<EOF
void f(Ok ok) { $body }
EOF
        [ "$status" -ne 0 ] || { echo "row: '$body' compiled"; return 1; }
        uses_libcxx || [[ "$output" == *"$REFUSAL"* ]] ||
            { echo "row: '$body' failed for another reason: $output"; return 1; }
    done
}
