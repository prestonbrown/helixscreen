#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# The files the app writes into config/ at runtime are named in five hand-kept
# lists, each enforcing a different rule:

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

# Written by the installer on the device; no build tree ever holds them.
INSTALLER_WRITTEN=" .disabled_services .webcams_backup.json .camera_migrated .install_source .klipper_includes \
.k2cam_webcam_disabled .seeded_settings .platform_hook .nginx_webcam_accesslog .nginx_remote_screen .remote_screen_route "

list_user() {
    grep -m1 '^HELIX_USER_CONFIG_FILES=' "$WORKTREE_ROOT/scripts/lib/installer/platform.sh" |
        sed 's/^[^"]*"//; s/".*$//' | tr ' ' '\n'
}

list_cpp() {
    local body
    body=$(sed -n '/^bool is_non_shippable_config_file/,/^}/p' \
        "$WORKTREE_ROOT/src/application/android_asset_extractor.cpp")
    printf '%s\n' "$body" | grep -o 'filename == "[^"]*"' | sed 's/.*"\(.*\)"/\1/'
    printf '%s\n' "$body" | grep -o 'rfind("[^"]*", 0)' | sed 's/rfind("\(.*\)", 0)/\1*/'
}

list_gradle() {
    sed -n '/^def nonShippableConfig = \[/,/^\]/p' "$WORKTREE_ROOT/android/app/build.gradle" |
        grep -o "'[^']*'" | tr -d "'"
}

list_strip() {
    sed -n '/^define release-strip-pii/,/^endef/p' "$WORKTREE_ROOT/mk/cross.mk" |
        grep -o '/config/[^ ]*' | sed 's|/config/||'
}

# Names come only from DEPLOY_RUNTIME_EXCLUDES: the asset list is mostly source
# tree junk (test_gcodes, *.pyc) that is nobody's runtime state.
list_deploy() {
    grep -E '^DEPLOY_(RUNTIME|ASSET)_EXCLUDES :=' "$WORKTREE_ROOT/mk/cross.mk" |
        grep -o "\-\-exclude='[^']*'" | sed "s/--exclude='//; s/'$//"
}

names_deploy() {
    grep -E '^DEPLOY_RUNTIME_EXCLUDES :=' "$WORKTREE_ROOT/mk/cross.mk" |
        grep -o "\-\-exclude='[^']*'" | sed "s/--exclude='//; s/'$//"
}

# Every non-glob entry of every list.
all_names() {
    { list_user; list_cpp; list_gradle; list_strip; names_deploy; } | grep -v '[*?]' | sort -u
}

# 0 when some entry of list $1 matches file name $2 as a shell glob.
covers() {
    local pattern
    while IFS= read -r pattern; do
        [ -n "$pattern" ] || continue
        # shellcheck disable=SC2053 # the entry IS the glob
        [[ "$2" == $pattern ]] && return 0
    done < <("list_$1")
    return 1
}

# Why a list may leave a name out: the installer needs the shipped env default,
# and settings files are stripped per target (some ship a curated one).
excepted() {
    [[ "$INSTALLER_WRITTEN" == *" $2 "* ]] && return 0
    case "$1:$2" in
        cpp:helixscreen.env|gradle:helixscreen.env|strip:helixscreen.env) return 0 ;;
        strip:settings.json|strip:settings-test.json) return 0 ;;
    esac
    return 1
}

@test "every parser finds its list" {
    # A parser that silently reads nothing would make every check below vacuous.
    for list in user cpp gradle strip deploy; do
        run "list_$list"
        [ "$status" -eq 0 ]
        [ "$(printf '%s\n' "$output" | grep -c .)" -ge 4 ] || {
            echo "list_$list found fewer than 4 entries: $output"
            return 1
        }
    done
}

@test "every runtime file is in every exclusion list" {
    local missing="" name list
    while IFS= read -r name; do
        for list in cpp gradle strip deploy; do
            covers "$list" "$name" || excepted "$list" "$name" || missing+="$list: $name"$'\n'
        done
    done < <(all_names)
    [ -z "$missing" ] || {
        printf 'missing (add the name, or an exception saying why):\n%s' "$missing"
        return 1
    }
}
