#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# release.yml, ccache-warm.yml and cache-prune.yml each name the Android ABI list.
# A disagreement ships an ABI missing or builds it cold, and nothing else goes red.

load helpers

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
}

# Prints one line per disagreement between the four ABI lists.
abi_list_drift() {
    python3 - <<'PY'
import json, re, yaml

def load(p):
    with open(p) as fh:
        return yaml.safe_load(fh)

gradle = open("android/app/build.gradle").read()
m = re.search(r"def helixAbis = .*?\n\s*:\s*\[([^\]]*)\]", gradle, re.S)
default_abis = [a.strip().strip("'\"") for a in m.group(1).split(",")]

release = load(".github/workflows/release.yml")["jobs"]["build-android-native"]["strategy"]["matrix"]["abi"]
warm = load(".github/workflows/ccache-warm.yml")["jobs"]["warm-android"]["strategy"]["matrix"]["abi"]
prune_run = load(".github/workflows/cache-prune.yml")["jobs"]["prune"]["steps"][0]["run"]
families = re.findall(r'"ccache-release-android-([^"]+)-"', prune_run)

bad = []
for name, abis in [("release.yml build-android-native", release),
                   ("ccache-warm.yml warm-android", warm),
                   ("cache-prune.yml release families", families)]:
    if sorted(abis) != sorted(default_abis):
        bad.append(f"{name}: {sorted(abis)} != build.gradle helixAbis {sorted(default_abis)}")
print("\n".join(bad))
PY
}

@test "every Android ABI list matches build.gradle's default helixAbis" {
    run abi_list_drift
    [ "$status" -eq 0 ] || fail "$output"
    [ -z "$output" ] || fail "$output"
}
