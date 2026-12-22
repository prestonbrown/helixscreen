#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_esp32_stub_coverage.py: a class the firmware stubs
# has its vtable in the image, and that vtable names every virtual the class has,
# so a virtual only an excluded file defines fails the ELF link with no firmware
# caller in sight. The fixture is a tiny repo: one interface-backed class, its
# excluded implementation, a listed source and a firmware stub file.

load helpers

GATE="scripts/check_esp32_stub_coverage.py"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    ROOT="${BATS_TEST_TMPDIR:-$(mktemp -d)}/repo"
    APP="$ROOT/fw/components/helixapp"
    mkdir -p "$ROOT/src/api" "$ROOT/src/ui" "$ROOT/include" "$APP"
    cat > "$ROOT/include/api.h" <<'EOF'
class IApi {
  public:
    virtual ~IApi() = default;
    virtual void fetch() = 0;
    virtual void currency() = 0;
};
class Api : public IApi {
  public:
    Api();
    void fetch() override;
    void currency() override;
    void helper();
    static Api& instance();
    int inline_size() const { return 1; }
};
EOF
    cat > "$ROOT/src/api/api.cpp" <<'EOF'
#include "api.h"
Api::Api() {}
void Api::fetch() {}
void Api::currency() {}
void Api::helper() {}
Api& Api::instance() { static Api a; return a; }
EOF
    printf '#include "api.h"\nvoid use(IApi& a) { a.currency(); }\n' > "$ROOT/src/ui/user.cpp"
    printf 'src/ui/user.cpp\n' > "$APP/app_srcs.txt"
    printf 'src/api/api.cpp  # stubbed\n' > "$APP/app_srcs_excluded.txt"
    : > "$APP/CMakeLists.txt"
}

stub() {
    printf '#include "api.h"\n%s\n' "$1" > "$APP/stubs.cpp"
}

run_gate() {
    run python3 "$GATE" --manifest "$APP/app_srcs.txt" \
        --exclusions "$APP/app_srcs_excluded.txt" \
        --src-root "$ROOT/src" --firmware-root "$ROOT/fw" "$@"
}

# the catch half

@test "flags a virtual the stub's vtable names and only the excluded file defines" {
    stub 'Api::Api() {}
void Api::fetch() {}'
    run_gate
    [ "$status" -eq 1 ]
    contains "src/api/api.cpp  Api::currency  (virtual; its vtable is emitted in $APP/stubs.cpp)" "$output"
    lacks "Api::helper" "$output"
}

# the quiet half

@test "passes once every virtual has a stub" {
    stub 'Api::Api() {}
void Api::fetch() {}
void Api::currency() {}'
    run_gate
    [ "$status" -eq 0 ]
    [[ "$output" == OK:* ]]
}

# the wiring

