#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The KIAUH extension loads the way KIAUH loads it. A malformed metadata.json
# crashes KIAUH's menu (#3), and an import through "kiauh." makes a second
# BaseExtension class that fails issubclass() (#30).

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

setup() {
    load helpers

    # KIAUH's own modules, reduced to the names the extension imports.
    local k="$BATS_TEST_TMPDIR/kiauh"
    mkdir -p "$k/core" "$k/utils" "$k/extensions"
    : > "$k/core/__init__.py"
    : > "$k/utils/__init__.py"
    : > "$k/extensions/__init__.py"
    echo 'class Logger: pass' > "$k/core/logger.py"
    echo 'class BaseExtension: pass' > "$k/extensions/base_extension.py"
    echo 'def get_confirm(*a, **kw): return False' > "$k/utils/input_utils.py"
    cp -r "$WORKTREE_ROOT/scripts/kiauh/helixscreen" "$k/extensions/"
}

@test "KIAUH can read the metadata and load the extension class" {
    cd "$BATS_TEST_TMPDIR/kiauh"
    PYTHONDONTWRITEBYTECODE=1 run python3 - <<'EOF'
import importlib, json
from extensions.base_extension import BaseExtension

meta = json.load(open("extensions/helixscreen/metadata.json"))["metadata"]
for key, kind in (("index", int), ("module", str), ("maintained_by", str),
                  ("display_name", str), ("description", list), ("repo", str),
                  ("updates", bool)):
    assert isinstance(meta.get(key), kind), f"metadata {key}: {meta.get(key)!r}"

module = importlib.import_module("extensions.helixscreen." + meta["module"])
found = [c for c in vars(module).values()
         if isinstance(c, type) and issubclass(c, BaseExtension) and c is not BaseExtension]
assert [c.__name__ for c in found] == ["HelixscreenExtension"], found
for name in ("install_extension", "update_extension", "remove_extension"):
    assert name in vars(found[0]), f"missing {name}"

package = importlib.import_module("extensions.helixscreen")
assert callable(package.find_install_dir) and package.HELIXSCREEN_REPO
EOF
    [ "$status" -eq 0 ] || fail "$output"
}
