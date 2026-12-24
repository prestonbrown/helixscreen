#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# Tests for the translations.xml rule in mk/translations.mk, driven as the
# real make rule via command-line variable overrides, so the fixture needs
# neither the tree's venv nor its YAML masters.

load helpers

setup() {
    cd "$(scratch_tree)" || return 1

    T="${BATS_TEST_TMPDIR:-$(mktemp -d)}/tr"
    mkdir -p "$T"

    cat > "$T/py" <<'EOF'
#!/bin/sh
if [ "$1" = "-c" ]; then
    exit 0
fi
: > "$MASTER"
if [ -n "$GEN_DIES" ]; then
    exit 1
fi
: > "$MASTER_PACK"
exit 0
EOF
    chmod +x "$T/py"

    : > "$T/gen.py"
    : > "$T/master.yml"

    export MASTER="$T/translations.xml"
    export MASTER_PACK="$T/de.xml"
    unset GEN_DIES
}

run_rule() {
    make -s \
        TRANS_XML="$T/translations.xml" \
        TRANS_SCRIPT="$T/gen.py" \
        TRANS_YAML="$T/master.yml" \
        TRANS_GEN_DIR="$T/gen" \
        VENV_PYTHON_TRANS="$T/py" \
        "$T/translations.xml"
}

@test "a generation that dies after writing the master fails and leaves no master" {
    GEN_DIES=1 run run_rule
    [ "$status" -ne 0 ]
    # The discriminator: the recipe must not leave a fresh-mtime master for
    # the next build to treat as current.
    [ ! -e "$T/translations.xml" ]
}
