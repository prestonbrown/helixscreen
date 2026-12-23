#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Verdict logic of scripts/ci/gpu_libs_hidden_smoke.sh, driven by a fake
# helix-screen that answers --probe-egl with FAKE_PROBE_RC and otherwise prints
# FAKE_LOG and runs (or exits with FAKE_EXIT). The real binary runs in CI.

SCRIPT="scripts/ci/gpu_libs_hidden_smoke.sh"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    load helpers.bash
    export GPU_SMOKE_WORK="$BATS_TEST_TMPDIR/work"
    export GPU_SMOKE_TIMEOUT=0.5
    FAKE="$BATS_TEST_TMPDIR/helix-screen"
    cat > "$FAKE" << 'EOF'
#!/bin/sh
if [ "$1" = --probe-egl ]; then
    echo "probe answer"
    exit "${FAKE_PROBE_RC:-0}"
fi
if [ -n "${HELIX_DISPLAY_BACKEND:-}" ]; then
    echo "[DisplayBackend] HELIX_DISPLAY_BACKEND=$HELIX_DISPLAY_BACKEND - using forced backend"
fi
printf '%b\n' "$FAKE_LOG"
[ -z "${FAKE_EXIT:-}" ] || exit "$FAKE_EXIT"
exec sleep 30
EOF
    chmod +x "$FAKE"
    HIDDEN_LOG='[GpuLibs] libdrm.so.2 does not load: not found\n[DisplayBackend] Auto-detected: Framebuffer'
    PRESENT_LOG='[DisplayBackend] Auto-detected: Framebuffer'
}

@test "hidden: probe exits 3 and every run stays up on the framebuffer" {
    FAKE_PROBE_RC=3 FAKE_LOG="$HIDDEN_LOG" run "$SCRIPT" pass hidden "$FAKE"
    [ "$status" -eq 0 ]
    contains "ok: libs hidden, backend auto" "$output"
    contains "ok: libs hidden, backend drm" "$output"
    contains "ok: libs hidden, backend egl" "$output"
}

@test "present: probe exits 1 and every run stays up on the framebuffer" {
    FAKE_PROBE_RC=1 FAKE_LOG="$PRESENT_LOG" run "$SCRIPT" pass present "$FAKE"
    [ "$status" -eq 0 ]
    contains "ok: libs present, backend egl" "$output"
}

@test "a wrong probe answer, an early exit, a crash, no framebuffer or a missing library fails the run" {
    local row mode rc exit_rc log want
    local gone='[GpuLibs] libdrm.so.2 does not load: not found'
    # mode|probe exit|app exit|app log|message
    for row in \
        "hidden|1||$HIDDEN_LOG|--probe-egl exited 1, expected 3" \
        "present|3||$PRESENT_LOG|--probe-egl exited 3, expected 1" \
        "hidden|3|0|$HIDDEN_LOG|exited with 0 before the 0.5s timeout" \
        "hidden|3|139|$HIDDEN_LOG|exited with 139" \
        "hidden|3||$gone|did not come up on the framebuffer" \
        "hidden|3||$HIDDEN_LOG\n[GpuLibs] drmModeGetResources is unavailable; the call fails|called into a library that does not load" \
        "hidden|3||$HIDDEN_LOG\n[GpuLibs] Called into libdrm.so.2 which does not load; its functions fail|called into a library that does not load" \
        "hidden|3||$PRESENT_LOG|libdrm.so.2 still loads, so nothing was hidden" \
        "present|1||[GpuLibs] libinput.so.10 does not load: not found\n$PRESENT_LOG|a library that should be installed does not load"; do
        IFS='|' read -r mode rc exit_rc log want <<<"$row"
        FAKE_PROBE_RC=$rc FAKE_EXIT=$exit_rc FAKE_LOG=$log run "$SCRIPT" pass "$mode" "$FAKE"
        [ "$status" -ne 0 ] && contains "$want" "$output" || { echo "row: $row"; echo "$output"; return 1; }
    done
}

# The release job's `if`, evaluated for every result the smoke can end with. A
# timed-out smoke ends 'cancelled', and that must hold the release as a
# failure does. An unknown term in the expression is a NameError, so a rewrite
# fails here instead of passing unexamined.
@test "release publishes only after the smoke succeeded or was skipped" {
    run python3 - .github/workflows/release.yml <<'PY'
import json, re, sys, yaml
with open(sys.argv[1]) as fh:
    expr = yaml.safe_load(fh)["jobs"]["release"]["if"]
py = re.fullmatch(r"\s*\$\{\{(.*)\}\}\s*", expr, re.S).group(1)
py = re.sub(r"contains\(fromJSON\('([^']*)'\),\s*([^)]*)\)", r"(\2 in json.loads('\1'))", py)
py = re.sub(r"needs\.([\w-]+)\.result", lambda m: f"R[{m.group(1)!r}]", py)
py = (py.replace("!cancelled()", "True").replace("!=", " NE ")
        .replace("&&", " and ").replace("||", " or ").replace("!", " not ")
        .replace(" NE ", " != "))
want = {"success": True, "skipped": True, "failure": False, "cancelled": False}
bad = []
for smoke, publish in want.items():
    R = {"plan": "success", "build-platforms": "success",
         "build-android": "success", "gpu-libs-hidden-smoke": smoke}
    got = eval(py, {"json": json}, {"R": R})
    if got != publish:
        bad.append(f"smoke {smoke}: release runs={got}, want {publish}")
print("\n".join(bad))
sys.exit(1 if bad else 0)
PY
    [ "$status" -eq 0 ] || fail "$output"
}
