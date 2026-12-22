#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The Android release compiles each ABI in its own job (release.yml
# build-android-native), packages them once from the prebuilt libraries
# (build-android), and reads per-ABI ccaches that ccache-warm.yml's warm-android
# writes and cache-prune.yml trims. Four files name the ABI list; when they
# disagree, an ABI either ships missing, builds cold every release, or has its
# warm cache pruned away by another ABI's newer one. Nothing goes red on its own
# in any of those cases.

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

# Runs cache-prune.yml's own selection program over a cache listing and prints
# the keys it would delete.
doomed_keys() {
    local caches="$1" include_release="$2"
    python3 - "$caches" "$include_release" <<'PY'
import json, re, subprocess, sys, yaml
with open(".github/workflows/cache-prune.yml") as fh:
    step = yaml.safe_load(fh)["jobs"]["prune"]["steps"][0]
prefixes = json.loads(step["env"]["PREFIXES"])
if sys.argv[2] == "yes":
    extra = re.search(r"PREFIXES=\$\(jq -c '\. \+ (\[.*?\])'", step["run"], re.S).group(1)
    prefixes += json.loads(extra)
prog = re.search(r"jq -r --argjson prefixes \"\$PREFIXES\" --argjson keep \"\$KEEP\" '(.*?)' /tmp/caches.json",
                 step["run"], re.S).group(1)
out = subprocess.run(["jq", "-r", "--argjson", "prefixes", json.dumps(prefixes),
                      "--argjson", "keep", str(step["env"]["KEEP"]), prog, sys.argv[1]],
                     check=True, capture_output=True, text=True).stdout
for line in out.splitlines():
    print(line.split("\t")[3])
PY
}

