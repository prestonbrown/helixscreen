#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_platform_manifest.py and scripts/platform_manifest.py.
#
# The gate exists because platform facts had no home: panel geometry, install prefixes
# and which size class a package ships were restated in shell, make, C++ and prose, and
# the copies disagreed. It is ADVISORY, so the one thing these tests must pin hardest is
# that advisory does not mean inert - it has to report a real regression and it has to
# exit non-zero under --strict. config-in-payload is the exception: user config inside
# the payload is deleted by the next update, so that finding fails without --strict. A gate that cannot go red is a gate that reports nothing
# forever and reads exactly like a passing one.
#
# The deriver half matters just as much: an unknown platform must fail loudly rather than
# fall through to "generate every size class", which is a success-shaped no-op that would
# ship a working package and hide the typo.

load helpers

GATE="scripts/check_platform_manifest.py"
DERIVE="scripts/platform_manifest.py"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    WORK="${BATS_TEST_TMPDIR:-$(mktemp -d)}/manifest"
    mkdir -p "$WORK"
}

# A tree the gate can inspect, holding only the files it reads. Findings are
# provoked by editing this copy, never the working tree: these run in a checkout
# other sessions commit from, so a test that aborts between damage and repair
# would leave the repo broken.
make_tree() {
    TREE="$WORK/tree"
    rm -rf "$TREE"
    mkdir -p "$TREE/mk" "$TREE/assets/config" "$TREE/scripts/lib/installer" "$TREE/src/system" "$TREE/src/diagnostics" "$TREE/src/update" "$TREE/src/settings" "$TREE/include" "$TREE/config"
    cp assets/config/platforms.json "$TREE/assets/config/"
    cp config/restore-user-config.sh "$TREE/config/"
    cp mk/cross.mk mk/images.mk "$TREE/mk/"
    cp scripts/lib/installer/common.sh scripts/lib/installer/platform.sh "$TREE/scripts/lib/installer/"
    cp src/diagnostics/log_collector.cpp src/diagnostics/debug_bundle_collector.cpp "$TREE/src/diagnostics/"
    cp src/update/update_checker.cpp "$TREE/src/update/"
    cp src/settings/helix_cache_dir.cpp "$TREE/src/settings/"
    cp include/helix_install_roots.h "$TREE/include/"
}

# The deriver

@test "deriver: resolution, splash classes and image size follow the effective panel" {
    local row query platform want
    # k2 is a 480x800 panel rotated to landscape; k1 and mips carry a hedge class
    # for an unmeasured board; pi's panel is only known at runtime.
    for row in "effective-resolution|k2|800x480" "effective-resolution|ad5x|800x480" \
        "splash-3d-sizes|k2|medium" "splash-3d-sizes|cc1|micro" "splash-3d-sizes|k1|medium small" \
        "splash-3d-sizes|mips|medium small" "splash-3d-sizes|pi|" "printer-image-size|k2|300"; do
        IFS='|' read -r query platform want <<< "$row"
        run python3 "$DERIVE" "$query" "$platform"
        [ "$status" -eq 0 ] && [ "$output" = "$want" ] || { echo "row $row: got $status '$output'"; return 1; }
    done
}

@test "deriver: an unknown platform fails instead of silently selecting everything" {
    run python3 "$DERIVE" splash-3d-sizes not-a-platform
    [ "$status" -ne 0 ] || fail "expected a non-zero exit, got: $output"
    contains "unknown platform" "$output"
}

# The gate

@test "gate: reports a package target wired to another platform's splash classes" {
    make_tree
    sed -i 's|^package-k2: \(.*\)gen-splash-3d-k2|package-k2: \1gen-splash-3d-k1|' "$TREE/mk/cross.mk"
    run python3 "$GATE" --quiet --root "$TREE"
    contains "package-k2 depends on gen-splash-3d-k1" "$output"
}

@test "check_cache_rungs reports a manifest cache_dir the cascade lacks" {
    make_tree
    run python3 "$GATE" --quiet --root "$TREE"
    lacks "[cache-rungs]" "$output"

    python3 -c 'import json,sys; p=sys.argv[1]; d=json.load(open(p)); \
d["platforms"]["k2"]["storage"]["cache_dir"]="/brand-new-mount/helixscreen-state/cache"; \
json.dump(d,open(p,"w"),indent=2)' "$TREE/assets/config/platforms.json"
    run python3 "$GATE" --quiet --root "$TREE"
    contains "[cache-rungs]" "$output"
    contains "/brand-new-mount/helixscreen-state/cache" "$output"
}

# Edit one storage field of the scratch tree's manifest: platform, key, JSON value
# (null deletes the key).
set_storage() {
    python3 -c 'import json,sys; p,pid,k,v=sys.argv[1:]; d=json.load(open(p)); \
st=d["platforms"][pid]["storage"]; v=json.loads(v); \
st.pop(k,None) if v is None else st.__setitem__(k,v); \
json.dump(d,open(p,"w"),indent=2)' "$TREE/assets/config/platforms.json" "$@"
}

@test "check_user_config_outside_payload reports a config dir inside the payload root" {
    make_tree
    run python3 "$GATE" --quiet --root "$TREE"
    lacks "[config-in-payload]" "$output"

    set_storage ad5x user_config_dir '"/srv/helixscreen/config"'
    run python3 "$GATE" --quiet --root "$TREE"
    contains "[config-in-payload]" "$output"
    contains "ad5x: user_config_dir /srv/helixscreen/config is inside the payload root" "$output"
}

@test "check_user_config_outside_payload fails a platform that names no config dir" {
    make_tree
    run python3 "$GATE" --quiet --root "$TREE"
    [ "$status" -eq 0 ] || fail "the shipped manifest fails the gate: $output"

    set_storage ad5x user_config_dir null
    run python3 "$GATE" --quiet --root "$TREE"
    [ "$status" -ne 0 ] || fail "a config dir left inside the payload passed without --strict"
    contains "ad5x: no user_config_dir, so user config stays in /srv/helixscreen/config" "$output"
}

@test "check_user_config_outside_payload checks each firmware's root" {
    make_tree
    set_storage ad5m user_config_dir_by_firmware \
        '{"klipper_mod": "/root/printer_data/config/helixscreen", "zmod": "/srv/helixscreen/config", "forge_x": "/root/printer_data/config/helixscreen"}'
    run python3 "$GATE" --quiet --root "$TREE"
    contains "ad5m (zmod): user_config_dir /srv/helixscreen/config is inside the payload root /srv/helixscreen" "$output"
}

@test "check_user_config_outside_payload reports a config dir the device never resolves" {
    make_tree
    set_storage k1 user_config_dir '"/brand-new-mount/printer_data/config/helixscreen"'
    run python3 "$GATE" --quiet --root "$TREE"
    contains "k1: config/restore-user-config.sh never resolves user_config_dir /brand-new-mount" "$output"
}

# prune-assets: what actually bounds the shipped payload

# A staged release tree with both printer sizes, every splash class, and source
# PNGs - the shape a release has before pruning.
make_stage() {
    STAGE="$WORK/stage"
    rm -rf "$STAGE"
    mkdir -p "$STAGE/assets/images/prerendered" "$STAGE/assets/images/printers/prerendered"
    for cls in micro tiny small medium large xlarge ultrawide; do
        for mode in light dark; do
            echo x > "$STAGE/assets/images/prerendered/splash-3d-$mode-$cls.bin"
        done
    done
    for cls in tiny medium large xlarge; do
        echo x > "$STAGE/assets/images/prerendered/splash-logo-$cls.bin"
    done
    for printer in creality-k2 generic-corexy voron-v2; do
        echo x > "$STAGE/assets/images/printers/$printer.png"
        for size in 150 300; do
            echo x > "$STAGE/assets/images/printers/prerendered/$printer-$size.bin"
        done
    done
}

@test "prune: keeps what the panel selects, everything for a runtime panel, and is idempotent" {
    local row platform splash gone res other before p="assets/images"
    for row in "k2|medium|micro|300|150" "cc1|micro|medium|150|300"; do
        IFS='|' read -r platform splash gone res other <<< "$row"
        make_stage
        run python3 "$DERIVE" prune-assets "$platform" "$STAGE"
        [ "$status" -eq 0 ] && [[ "$output" == *"dropped 3 source PNG"* ]] \
            && [ -f "$STAGE/$p/prerendered/splash-3d-dark-$splash.bin" ] \
            && [ ! -e "$STAGE/$p/prerendered/splash-3d-dark-$gone.bin" ] \
            && [ ! -e "$STAGE/$p/prerendered/splash-3d-dark-xlarge.bin" ] \
            && [ ! -e "$STAGE/$p/prerendered/splash-3d-dark-ultrawide.bin" ] \
            && [ -f "$STAGE/$p/printers/prerendered/creality-k2-$res.bin" ] \
            && [ ! -e "$STAGE/$p/printers/prerendered/creality-k2-$other.bin" ] \
            && [ -f "$STAGE/$p/printers/prerendered/generic-corexy-$res.bin" ] \
            && [ ! -e "$STAGE/$p/printers/voron-v2.png" ] \
            || { echo "row $row: $output"; return 1; }
        run python3 "$DERIVE" prune-assets "$platform" "$STAGE"
        [ "$status" -eq 0 ] && [[ "$output" == *"removed 0 file(s)"* ]] || { echo "row $row, second run: $output"; return 1; }
    done

    make_stage
    before="$(find "$STAGE" -type f | wc -l)"
    run python3 "$DERIVE" prune-assets pi "$STAGE"
    [ "$status" -eq 0 ] || fail "prune failed: $output"
    contains "not known until runtime" "$output"
    [ "$(find "$STAGE" -type f | wc -l)" -eq "$before" ] || fail "pruned a variable-panel package"
}

@test "prune: KEEPS source PNGs when a printer has no render at that size" {
    # The PNG is the fallback for a printer with no prerendered art. Dropping it
    # would silently degrade that printer to the generic image.
    make_stage
    echo x > "$STAGE/assets/images/printers/exotic-printer.png"
    run python3 "$DERIVE" prune-assets k2 "$STAGE"
    [ "$status" -eq 0 ] || fail "prune failed: $output"
    contains "kept source PNGs" "$output"
    [ -f "$STAGE/assets/images/printers/exotic-printer.png" ] || fail "uncovered PNG was pruned"
    [ -f "$STAGE/assets/images/printers/voron-v2.png" ] || fail "covered PNG pruned despite the hold"
}

@test "prune: candidate boards bound a variable panel's package" {
    # mips is one binary for the K1 and the AD5X, both 800x480 effective.
    make_stage
    run python3 "$DERIVE" prune-assets mips "$STAGE"
    [ "$status" -eq 0 ] || fail "prune failed: $output"
    run ls "$STAGE/assets/images/prerendered"
    contains "splash-3d-dark-medium.bin" "$output"
    contains "splash-3d-dark-small.bin" "$output"
    lacks "splash-3d-dark-micro.bin" "$output"
    lacks "splash-3d-dark-xlarge.bin" "$output"
    [ -f "$STAGE/assets/images/printers/prerendered/voron-v2-300.bin" ] || fail "pruned the tier both boards select"
    [ -f "$STAGE/assets/images/printers/prerendered/voron-v2-150.bin" ] || fail "pruned the K1 hedge tier"
    run ls "$STAGE/assets/images/printers"
    lacks ".png" "$output"
}

@test "prune: a missing staged root is an error, not a silent success" {
    run python3 "$DERIVE" prune-assets k2 "$WORK/no-such-release"
    [ "$status" -ne 0 ] || fail "prune reported success for a root that does not exist"
}

# Tracker music: a platform fact, asked of the platform

@test "prune: drops tracker music on a platform with no tracker player" {
    make_stage
    mkdir -p "$STAGE/assets/sounds"
    echo x > "$STAGE/assets/sounds/theme.mod"
    run python3 "$DERIVE" prune-assets k2 "$STAGE"
    [ "$status" -eq 0 ] || fail "prune failed: $output"
    contains "dropped assets/sounds" "$output"
    [ ! -f "$STAGE/assets/sounds/theme.mod" ] || fail "tracker music shipped to a platform that cannot play it"
}

@test "prune: keeps tracker music where the player is compiled in" {
    # ad5x drives the tracker's synth fallback through jz_pwm, so its music is
    # playable and must survive.
    make_stage
    mkdir -p "$STAGE/assets/sounds"
    echo x > "$STAGE/assets/sounds/theme.mod"
    run python3 "$DERIVE" prune-assets ad5x "$STAGE"
    [ "$status" -eq 0 ] || fail "prune failed: $output"
    lacks "dropped assets/sounds" "$output"
    [ -f "$STAGE/assets/sounds/theme.mod" ] || fail "pruned music a platform can play"
}

# Assets that reach no screen
#
# Whether the tree still references an image the release strips, or loses the
# one the app registers, is lint_stripped_assets_unreferenced in
# scripts/code_lint.sh, run by qc_code_lint; its fixture test is in
# test_code_lint.bats.

# Generator and gate wiring

@test "the splash generator's canvas list matches the manifest" {
    # prerender_size_class.cpp says "Must match SCREEN_SIZES in gen_splash_3d.py",
    # which is an instruction to a human rather than a check. This is the check:
    # every class the generator builds must be one the manifest knows, at the
    # same composited width and height, or the app asks for a file the generator
    # never made, or measures one it did make wrongly.
    run python3 - <<'EOF'
import json, re, sys
src = open("scripts/gen_splash_3d.py").read()
block = re.search(r"SCREEN_SIZES = \[(.*?)\]", src, re.S).group(1)
gen = {m[0]: (int(m[1]), int(m[2])) for m in re.findall(r'\("([a-z_-]+)",\s*(\d+),\s*(\d+),', block)}
classes = json.load(open("assets/config/platforms.json"))["size_classes"]
widths = classes["splash_composite_width"]
heights = classes["splash_composite_height"]
bad = [f"{k}: generator {w}x{h}, manifest {widths.get(k)}x{heights.get(k)}"
       for k, (w, h) in gen.items() if (widths.get(k), heights.get(k)) != (w, h)]
missing = [k for k in set(heights) | set(widths) if k not in gen]
if bad or missing:
    print("MISMATCH " + "; ".join(bad + [f"manifest class {k} has no canvas" for k in missing]))
    sys.exit(1)
print("OK %d classes" % len(gen))
EOF
    [ "$status" -eq 0 ] || fail "$output"
    contains "OK" "$output"
}

@test "the splash generator accepts every class a platform can select" {
    # A platform selecting a class the generator refuses would fail the package
    # build rather than ship wrong, but it fails late and opaquely.
    run python3 "$DERIVE" list
    [ "$status" -eq 0 ] || fail "list failed"
    local names
    names="$(python3 -c "
import re
src = open('scripts/gen_splash_3d.py').read()
block = re.search(r'SCREEN_SIZES = \[(.*?)\]', src, re.S).group(1)
print(' '.join(re.findall(r'\(\"([a-z_-]+)\",', block)))")"
    for p in $output; do
        run python3 "$DERIVE" splash-3d-sizes "$p"
        for cls in $output; do
            case " $names " in
                *" $cls "*) ;;
                *) fail "$p selects '$cls' but gen_splash_3d.py cannot generate it" ;;
            esac
        done
    done
}

# The shell sweep list, which cannot read the manifest at install time
#
# The installer runs on devices where python is probed for, never assumed, so
# HELIX_INSTALL_DIRS stays a literal. This is what holds that literal to the
# manifest instead of to somebody's memory.

@test "gate: reports a manifest root the uninstall sweep would miss" {
    make_tree
    python3 -c 'import json,sys; p=sys.argv[1]; d=json.load(open(p)); \
d["platforms"]["k2"]["storage"]["root"]="/brand-new-mount/helixscreen"; \
json.dump(d,open(p,"w"),indent=2)' "$TREE/assets/config/platforms.json"
    run python3 "$GATE" --quiet --root "$TREE"
    contains "HELIX_INSTALL_DIRS does not sweep /brand-new-mount/helixscreen" "$output"
}

@test "gate: names a root the app reads but the uninstaller never removes" {
    # Built in the sandbox rather than pointed at a real drift: the finding this
    # pins is one the tree is supposed to have none of, so borrowing a live
    # example makes the case disappear the moment someone fixes it.
    make_tree
    python3 - "$TREE/include/helix_install_roots.h" <<'EOF'
import io, sys
p = sys.argv[1]
s = io.open(p, encoding="utf-8").read()
s = s.replace('inline constexpr const char* kInstallRoots[] = {',
              'inline constexpr const char* kInstallRoots[] = {\n    "/unswept/helixscreen",',
              1)
io.open(p, "w", encoding="utf-8").write(s)
EOF
    run python3 "$GATE" --quiet --root "$TREE"
    contains "/unswept/helixscreen is searched by the app as a payload root" "$output"
}

# prune-assets: CJK filename glyphs (sizes from scripts/translations/cjk_filename_fonts.py)

make_font_stage() {
    make_stage
    mkdir -p "$STAGE/assets/fonts/cjk/filename"
    for px in 10 11 12 14 16 18 20 24 26 28 32 36 40 48 64; do
        echo x > "$STAGE/assets/fonts/cjk/filename/noto_sans_cjk_filename_$px.bin"
    done
}

@test "prune: refuses a package missing a filename glyph size its panel draws" {
    make_font_stage
    rm "$STAGE/assets/fonts/cjk/filename/noto_sans_cjk_filename_16.bin"
    run python3 "$DERIVE" prune-assets ad5m "$STAGE"
    [ "$status" -ne 0 ] || fail "pruned a package that cannot draw 16px filenames: $output"
    contains "noto_sans_cjk_filename_16.bin" "$output"
}

# prune-assets: translation CJK bins by the build's HELIX_MAX_FONT_TIER,
# evaluated from include/cjk_font_faces.inc's own guards

make_ui_font_stage() {
    make_font_stage
    git ls-files 'assets/fonts/cjk/*.bin' | grep -v '/filename/' | while read -r f; do
        echo x > "$STAGE/assets/fonts/cjk/$(basename "$f")"
    done
}

@test "prune: a font tier 4 build keeps exactly the CJK bins its face table maps" {
    make_ui_font_stage
    run python3 "$DERIVE" prune-assets ad5m "$STAGE" 4
    [ "$status" -eq 0 ] || fail "prune failed: $output"
    run ls "$STAGE/assets/fonts/cjk"
    contains "noto_sans_cjk_28.bin" "$output"
    contains "noto_sans_cjk_light_18.bin" "$output"
    contains "noto_sans_cjk_bold_28.bin" "$output"
    lacks "noto_sans_cjk_32.bin" "$output"
    lacks "noto_sans_cjk_bold_48.bin" "$output"
    lacks "noto_sans_cjk_light_20.bin" "$output"
    [ "$(ls "$STAGE"/assets/fonts/cjk/*.bin | wc -l)" -eq 23 ] || fail "tier 4 kept: $output"
}

@test "prune: refuses a package missing a CJK bin its build loads" {
    make_ui_font_stage
    rm "$STAGE/assets/fonts/cjk/noto_sans_cjk_28.bin"
    run python3 "$DERIVE" prune-assets ad5m "$STAGE" 4
    [ "$status" -ne 0 ] || fail "pruned a package its build cannot draw 28px CJK from: $output"
    contains "noto_sans_cjk_28.bin" "$output"
}

@test "prune: every filename size a label reaches at any UI scale ships in every package" {
    for platform in pi pi32 ad5m cc1 mips k2 snapmaker-u1 x86 x86-desktop; do
        tier=$(scratch_make -s PLATFORM_TARGET="$platform" print-var-HELIX_MAX_FONT_TIER | tail -n1)
        make_ui_font_stage
        run python3 "$DERIVE" prune-assets "$platform" "$STAGE" "$tier"
        [ "$status" -eq 0 ] || fail "$platform prune failed: $output"
        run python3 - "$platform" "$tier" "$STAGE" <<'PY'
import os, re, sys
sys.path.insert(0, "scripts"); sys.path.insert(0, "scripts/translations")
import platform_manifest as pm, cjk_filename_fonts as cf
platform, tier, stage = sys.argv[1], int(sys.argv[2]), sys.argv[3]
m = pm.load()
panels = pm.candidate_panels(m, platform)
tiers = {pm.font_breakpoint(m, *pm.effective_resolution(e)) for e in panels} or set(cf.TIERS)
text = open("ui_xml/globals.xml", encoding="utf-8").read()
reach = {l.split(":")[0]: l.split(":")[1].split()
         for l in open("scripts/translations/font_scale_reach.txt") if ":" in l}
linked = {f: px for f, _b, px in cf.face_rows(tier)}
registered = {cf.TIERS[int(l.split(":")[0])]: set(l.split(":")[1].split())
              for l in open("scripts/translations/registered_text_fonts.txt") if ":" in l}
missing = []
for t in tiers:
    for token in cf.FILENAME_FONT_TOKENS:
        face = re.search(f'name="{token}_{t}" value="([a-z0-9_]+)"', text).group(1)
        for f in reach[face]:
            usable = f in linked and (f == face or f in registered[t])
            path = f"{stage}/assets/fonts/cjk/filename/noto_sans_cjk_filename_{linked[f]}.bin" if usable else None
            if path and not os.path.isfile(path):
                missing.append(f"{t}:{token}->{f}")
print(" ".join(missing))
PY
        [ -z "$output" ] || fail "$platform (tier $tier) lacks bins for: $output"
    done
}
