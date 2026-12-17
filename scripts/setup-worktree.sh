#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# HelixScreen Worktree Setup Script
# Creates or configures a git worktree for fast isolated builds

set -euo pipefail

# Colors
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[0;33m'
CYAN='\033[0;36m'
BOLD='\033[1m'
RESET='\033[0m'

usage() {
    echo "Usage: $0 [OPTIONS] <branch-name> [worktree-path]"
    echo ""
    echo "Creates or sets up a git worktree for fast isolated builds."
    echo ""
    echo "Arguments:"
    echo "  branch-name     Branch to checkout (will be created if it doesn't exist)"
    echo "  worktree-path   Path for worktree (default: .worktrees/<branch-name>)"
    echo "                  NOTE: this is a PATH, not a base branch. To branch from"
    echo "                  something other than the upstream, use --base."
    echo ""
    echo "Options:"
    echo "  --base <ref>    Commit/branch to create the new branch from"
    echo "                  (default: the current branch's upstream, e.g. origin/main,"
    echo "                  refreshed first. Use --base HEAD for the local tip.)"
    echo "  --no-fetch      Skip refreshing the upstream before branching from it"
    echo "  --setup-only    Only set up an existing worktree, don't create it"
    echo "  --unlink        Replace the remaining lib/ symlinks with what git expects,"
    echo "                  so git status/merge/rebase/stash work in this worktree."
    echo "                  Private checkouts (lvgl, libhv, lua, helix-xml) are untouched."
    echo "  --relink        Restore the lib/ symlinks after --unlink"
    echo "  --build         Run an initial build after setup. Off by default: a branch"
    echo "                  that differs from the main tree's objects recompiles, and"
    echo "                  the first make in the worktree builds anyway."
    echo "  --no-build      Accepted for older callers; already the default"
    echo "  -h, --help      Show this help message"
    echo ""
    echo "Examples:"
    echo "  $0 feature/new-panel           # Create worktree in .worktrees/new-panel"
    echo "  $0 feature/foo /tmp/foo        # Create worktree in /tmp/foo"
    echo "  $0 --base feature/a feature/b  # Branch feature/b off feature/a"
    echo "  $0 --base HEAD feature/c       # Branch off the local tip, not the upstream"
    echo "  $0 --setup-only feature/i18n   # Just set up existing worktree"
    echo ""
    echo "  # Merging or rebasing inside a worktree (git cannot scan symlinked submodules):"
    echo "  $0 --unlink                    # from inside the worktree"
    echo "  git merge origin/main           # resolve any conflicts now"
    echo "  $0 --relink                    # REQUIRED before you build"
    echo "  git commit                      # the hook compiles nothing: build before you push"
    echo ""
    echo "  Commits do NOT need --unlink; only whole-tree ops (status/merge/rebase/stash) do."
    echo "  Never run --unlink/--relink while a build is in flight."
    echo ""
    echo "Strategy:"
    echo "  - Adopts the main tree's mtimes for byte-identical files (so the cloned"
    echo "    objects are not all invalidated by the fresh checkout timestamp)"
    echo "  - Configures ccache for cross-worktree reuse (no cold rebuild per worktree)"
    echo "  - Clones build/obj/ from main tree (APFS copy-on-write — instant, zero disk),"
    echo "    unless this branch adds or removes a .c/.cpp relative to the main tree"
    echo "  - Symlinks the unpatched lib/ submodules from the main tree (sources +"
    echo "    generated headers), and gives lvgl/libhv/lua/helix-xml a PRIVATE checkout"
    echo "    copied from it, so this branch's patches/ stay inside this worktree"
    echo "  - Clones compiled libraries (libhv.a) — copies, not symlinks,"
    echo "    so a rebuild here can never write back into the main tree"
    echo "  - Copies compile_commands.json with rewritten paths for clangd"
    echo "  - Symlinks node_modules, .venv and the telemetry worker's node_modules"
    echo "  - Uses .git/info/exclude for clean git status"
}

# --- lib/ link management ---------------------------------------------------
# A worktree shares the main tree's checkout of every submodule NOT listed in
# LIB_PRIVATE_SUBMODULES, and their IN-TREE build artifacts, by symlinking each
# lib/ entry. That sharing is the whole point: it is why a fresh worktree builds
# in seconds instead of recompiling every submodule from cold. It is safe for
# exactly the submodules no tree rewrites — nothing patches or edits these.
#
# The cost is that git refuses to scan a tree where a gitlink path is a symlink:
#   error: expected submodule path 'lib/cpp-terminal' not to be a symbolic link
# which aborts `git status`, `merge`, `rebase` and `stash` outright.
#
# So: --unlink before a merge/rebase, --relink after. Relinking is NOT optional;
# the empty submodule dirs left by --unlink have no headers, so the build fails
# with a missing-header error until the symlinks are back. Private checkouts are
# untouched by both — they are what git expects and never blocked a scan.
#
# Do NOT unlink to commit. `git add <paths>` and `git commit` both work fine with
# the symlinks in place, and a commit compiles nothing, so nothing needs lib/ until
# you build (HELIX_QC_FULL_BUILD=1 builds in the hook, and fails unlinked with
# "Build failed"). That includes concluding a merge: resolve conflicts unlinked,
# then --relink, THEN commit, and build the result before it leaves the tree.
#
# Nothing here may run while a build is in flight: pulling lib/ out from under a
# compile fails it with missing headers, and re-linking mid-compile is no better.
LIB_NON_SUBMODULE_ITEMS=("mdns")

# Submodules that get a PRIVATE checkout per worktree instead of a symlink.
#
# lib/helix-xml is ours (prestonbrown/helix-xml) and CLAUDE.md says to edit it
# directly rather than carry a patch — which makes a symlink actively wrong:
# every worktree would be editing the MAIN tree's submodule working tree, so two
# branches could not hold different engine versions, and an edit made here would
# surface as dirt in main's `git status` for another session to sweep up.
#
# lib/lvgl, lib/libhv and lib/lua are here for a second reason: they are the
# submodules patches/ rewrites, and patches/ is per-branch. One shared checkout
# cannot satisfy two branches carrying different patch sets — each tree's
# `make reapply-patches` redefines what every other tree compiles, and each
# correct action invalidates the other. A private checkout per worktree is what
# makes the patch set a property of the branch again
# (prestonbrown/helixscreen#1471).
#
# A real checkout is also what git expects, so these need no --unlink/--relink
# dance; the submodules still symlinked below do.
LIB_PRIVATE_SUBMODULES=("lib/helix-xml" "lib/lvgl" "lib/libhv" "lib/lua")

is_private_submodule() {
    local candidate="$1" p
    for p in "${LIB_PRIVATE_SUBMODULES[@]}"; do
        [[ "$p" == "$candidate" ]] && return 0
    done
    return 1
}

# Copy a build artifact into the worktree as cheaply as the filesystem allows,
# preserving mtime — make's up-to-date decisions depend on it.
#   macOS/APFS:  cp -c            -> clonefile(2), instant, zero disk until diverged
#   Linux/btrfs+xfs: --reflink=auto -> same idea, silently falls back to a full copy
#   anything else: a plain copy
clone_file() {
    local src="$1" dst="$2"
    cp -c "$src" "$dst" 2>/dev/null \
        || cp --reflink=auto "$src" "$dst" 2>/dev/null \
        || cp "$src" "$dst"
    touch -r "$src" "$dst"
}

# clone_file for a whole directory. Every fallback preserves mtimes: GNU cp -R
# does not on its own, so the reflink form has to carry -a as well.
clone_tree() {
    local src="$1" dst="$2"
    cp -Rc "$src" "$dst" 2>/dev/null \
        || cp -a --reflink=auto "$src" "$dst" 2>/dev/null \
        || cp -a "$src" "$dst"
}

# Symlinked submodules only. A private checkout is a normal submodule as far as
# git is concerned, so including it here would have --unlink replace a real
# checkout (possibly holding uncommitted engine work) with an empty directory.
lib_submodule_paths() {
    local path
    git -C "$MAIN_TREE" config --file .gitmodules --get-regexp path \
        | grep "^submodule\." | awk '{print $2}' | grep "^lib/" \
    | while read -r path; do
        is_private_submodule "$path" || echo "$path"
    done
}

# Replace symlinks with what git expects: an empty directory for a submodule
# (i.e. "not initialized", which git tolerates), and real content for the
# tracked non-submodule entries, which would otherwise read as deleted.
unlink_lib_for_git() {
    echo -e "${CYAN}Unlinking lib/ so git can scan this worktree...${RESET}"
    local submod name
    for submod in $(lib_submodule_paths); do
        if [[ -L "$WORKTREE_PATH/$submod" ]]; then
            rm "$WORKTREE_PATH/$submod"
            mkdir -p "$WORKTREE_PATH/$submod"
            echo -e "  $submod: ${YELLOW}symlink -> empty dir${RESET}"
        fi
    done
    for name in "${LIB_NON_SUBMODULE_ITEMS[@]}"; do
        if [[ -L "$WORKTREE_PATH/lib/$name" ]]; then
            rm "$WORKTREE_PATH/lib/$name"
            cp -R "$MAIN_TREE/lib/$name" "$WORKTREE_PATH/lib/$name"
            echo -e "  lib/$name: ${YELLOW}symlink -> real copy (tracked content)${RESET}"
        fi
    done
    echo -e "${GREEN}✓ git operations enabled — run --relink when done${RESET}"
}

# Parse arguments
SETUP_ONLY=false
NO_BUILD=true
LINK_MODE=""
BRANCH=""
WORKTREE_PATH=""
BASE_REF=""
NO_FETCH=false
# What the branch was actually cut from, carried to the closing summary.
CREATED_BASE=""
CREATED_BASE_SHA=""
EXCLUDED_COMMITS=0
EXPLICIT_PATH=""

while [[ $# -gt 0 ]]; do
    case $1 in
        --setup-only)
            SETUP_ONLY=true
            shift
            ;;
        --no-build)
            NO_BUILD=true
            shift
            ;;
        --build)
            NO_BUILD=false
            shift
            ;;
        --base)
            if [[ -z "${2:-}" ]]; then
                echo -e "${RED}Error: --base needs a commit or branch${RESET}"
                exit 1
            fi
            BASE_REF="$2"
            shift 2
            ;;
        --no-fetch)
            NO_FETCH=true
            shift
            ;;
        --unlink|--relink)
            LINK_MODE="${1#--}"
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        -*)
            echo -e "${RED}Unknown option: $1${RESET}"
            usage
            exit 1
            ;;
        *)
            if [[ -z "$BRANCH" ]]; then
                BRANCH="$1"
            elif [[ -z "$WORKTREE_PATH" ]]; then
                WORKTREE_PATH="$1"
                EXPLICIT_PATH="$1"
            else
                echo -e "${RED}Too many arguments${RESET}"
                usage
                exit 1
            fi
            shift
            ;;
    esac
done

# Get the main tree root (where this script lives)
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/lib/worktree_lib.sh"
MAIN_TREE="$(cd "$SCRIPT_DIR/.." && pwd)"

# SCRIPT_DIR/.. is only the main tree when this copy of the script is the main
# tree's copy. Every worktree has its own scripts/, so running a worktree's copy
# leaves MAIN_TREE pointing at that worktree — and the lib/ step below then
# rm -rf's each real submodule and symlinks it to the path it just deleted.
# git-common-dir names the real main tree from anywhere in the repo. It can come
# back relative (plain ".git" from a main-tree root), so resolve it against
# MAIN_TREE before use.
GIT_COMMON_DIR="$(git -C "$MAIN_TREE" rev-parse --git-common-dir 2>/dev/null || true)"
if [[ -n "$GIT_COMMON_DIR" ]]; then
    [[ "$GIT_COMMON_DIR" != /* ]] && GIT_COMMON_DIR="$MAIN_TREE/$GIT_COMMON_DIR"
    RESOLVED_MAIN=""
    if cd "$GIT_COMMON_DIR/.." 2>/dev/null; then
        RESOLVED_MAIN="$(pwd -P)"
        cd "$SCRIPT_DIR" || exit 1
    fi
    if [[ -n "$RESOLVED_MAIN" && "$RESOLVED_MAIN" != "$MAIN_TREE" ]]; then
        echo -e "${YELLOW}Running a worktree's copy of this script.${RESET}"
        echo -e "${YELLOW}Main tree is $RESOLVED_MAIN, not $MAIN_TREE.${RESET}"
        MAIN_TREE="$RESOLVED_MAIN"
    fi
fi

# Auto-detect: if run from inside an existing worktree with no args, set up in-place
if [[ -z "$BRANCH" ]]; then
    # Check if we're inside a git worktree (not the main tree)
    CURRENT_ROOT="$(git rev-parse --show-toplevel 2>/dev/null || true)"
    GIT_COMMON="$(git rev-parse --git-common-dir 2>/dev/null || true)"
    if [[ -n "$CURRENT_ROOT" && -n "$GIT_COMMON" ]] && \
       [[ "$(cd "$CURRENT_ROOT" && pwd)" != "$(cd "$GIT_COMMON/.." && pwd)" ]]; then
        # We're in a worktree — infer branch and path
        BRANCH="$(git rev-parse --abbrev-ref HEAD)"
        WORKTREE_PATH="$CURRENT_ROOT"
        # Override MAIN_TREE: SCRIPT_DIR/.. would resolve to the worktree root,
        # not the actual main tree. Use git-common-dir to find the real main tree.
        MAIN_TREE="$(cd "$GIT_COMMON/.." && pwd)"
        SETUP_ONLY=true
        echo -e "${YELLOW}Auto-detected worktree: $WORKTREE_PATH (branch: $BRANCH)${RESET}"
        echo -e "${YELLOW}Main tree: $MAIN_TREE${RESET}"
    else
        echo -e "${RED}Error: branch-name is required (or run from inside a worktree)${RESET}"
        usage
        exit 1
    fi
fi

# Default worktree path: .worktrees/<branch-basename>
if [[ -z "$WORKTREE_PATH" ]]; then
    # Extract just the last part of the branch name (e.g., feature/foo -> foo)
    BRANCH_BASENAME="${BRANCH##*/}"
    WORKTREE_PATH="$MAIN_TREE/.worktrees/$BRANCH_BASENAME"
fi

# Make worktree path absolute
if [[ ! "$WORKTREE_PATH" = /* ]]; then
    WORKTREE_PATH="$MAIN_TREE/$WORKTREE_PATH"
fi

# Guard: arg 2 is a PATH. Passing a base branch there is an easy slip, and
# without this guard it succeeds silently — mkdir -p creates a real directory
# of that name in the repo root and the branch is cut from HEAD instead of the
# intended base.
if [[ -n "$EXPLICIT_PATH" && ! -e "$WORKTREE_PATH" ]] \
   && git -C "$MAIN_TREE" rev-parse --verify --quiet "$EXPLICIT_PATH" >/dev/null; then
    echo -e "${RED}Error: '$EXPLICIT_PATH' is a git ref, but argument 2 is the worktree PATH.${RESET}"
    echo -e "To branch from it instead:"
    echo -e "  ${CYAN}$0 --base $EXPLICIT_PATH $BRANCH${RESET}"
    echo -e "To really use it as a path, create the directory first."
    exit 1
fi

# Guard: keep worktrees out of the tracked tree. Anywhere outside the main tree
# (/tmp/foo and friends) is fine; inside it, only .worktrees/ is — otherwise the
# new tree shows up as a mountain of untracked files in the main tree's status.
if [[ "$WORKTREE_PATH" == "$MAIN_TREE"/* && "$WORKTREE_PATH" != "$MAIN_TREE"/.worktrees/* ]] \
   && [[ ! -e "$WORKTREE_PATH" ]]; then
    echo -e "${RED}Error: refusing to create a worktree inside the main tree at${RESET}"
    echo -e "  $WORKTREE_PATH"
    echo -e "Use ${CYAN}.worktrees/<name>${RESET} (the default), or a path outside $MAIN_TREE."
    exit 1
fi

# Guard: the worktree must never be the main tree. The lib/ step rm -rf's each
# real submodule and replaces it with a symlink into MAIN_TREE, so if the two
# resolve to one path it deletes the content and links each entry to itself.
# Both are resolved with -P so a symlinked path cannot slip past the compare.
if [[ -e "$WORKTREE_PATH" ]] \
   && [[ "$(cd "$MAIN_TREE" && pwd -P)" == "$(cd "$WORKTREE_PATH" && pwd -P)" ]]; then
    echo -e "${RED}Error: the worktree path and the main tree are the same directory:${RESET}"
    echo -e "  $(cd "$MAIN_TREE" && pwd -P)"
    echo -e "Setting up a worktree on top of itself would delete lib/ and replace"
    echo -e "each entry with a symlink to the path it just removed."
    echo -e "Run this from the main tree naming a branch, or from inside a real"
    echo -e "worktree with ${CYAN}--setup-only${RESET} and no branch argument."
    exit 1
fi

# Guard: an existing directory is a worktree someone may be working in. The
# default path is derived from the branch's LAST segment, so a new branch can
# name a peer's tree, and every step below rewrites what it finds: it resets the
# private submodules' patches, syncs mtimes and prunes build outputs. Only a
# deliberate re-setup (--setup-only) of the same branch, by the session that
# holds the tree, may proceed.
if [[ -e "$WORKTREE_PATH" ]]; then
    EXISTING_BRANCH="$(git -C "$WORKTREE_PATH" rev-parse --abbrev-ref HEAD 2>/dev/null || true)"
    if [[ "$EXISTING_BRANCH" != "$BRANCH" ]]; then
        echo -e "${RED}Error: $WORKTREE_PATH already holds branch '${EXISTING_BRANCH:-<not a git worktree>}', not '$BRANCH'.${RESET}"
        echo -e "The directory is named after the branch's last segment ('${BRANCH##*/}')."
        echo -e "Pick a branch whose last segment is free, or name a path as the second argument."
        exit 1
    fi
    if [[ "$SETUP_ONLY" == "false" ]]; then
        echo -e "${RED}Error: a worktree for '$BRANCH' already exists at $WORKTREE_PATH.${RESET}"
        echo -e "To re-run setup on it: ${CYAN}$0 --setup-only $BRANCH${RESET}"
        exit 1
    fi
    if [[ -x "$SCRIPT_DIR/helix-claim" ]] \
       && CLAIM_HOLDER="$(cd "$MAIN_TREE" && "$SCRIPT_DIR/helix-claim" held-by-other "worktree:$(basename "$WORKTREE_PATH")")"; then
        echo -e "${RED}Error: another session holds $WORKTREE_PATH:${RESET}"
        echo -e "$CLAIM_HOLDER"
        echo -e "Ask it (the message= address above) before setting up its tree."
        exit 1
    fi
fi

echo -e "${BOLD}${CYAN}HelixScreen Worktree Setup${RESET}"
echo -e "Main tree:    $MAIN_TREE"
echo -e "Worktree:     $WORKTREE_PATH"
echo -e "Branch:       $BRANCH"
echo ""

# Step 1: Create or verify the worktree
if [[ "$SETUP_ONLY" == "false" ]]; then
    # Validate BEFORE creating anything, so a rejected invocation leaves no
    # half-made directory behind.
    BRANCH_EXISTS=false
    if git -C "$MAIN_TREE" rev-parse --verify --quiet "$BRANCH" >/dev/null; then
        BRANCH_EXISTS=true
        if [[ -n "$BASE_REF" ]]; then
            echo -e "${RED}Error: branch '$BRANCH' already exists, so --base would be ignored.${RESET}"
            echo -e "Drop --base to check it out, or pick a new branch name."
            exit 1
        fi
    elif [[ -n "$BASE_REF" ]] \
         && ! git -C "$MAIN_TREE" rev-parse --verify --quiet "$BASE_REF" >/dev/null; then
        echo -e "${RED}Error: base '$BASE_REF' is not a valid commit or branch${RESET}"
        exit 1
    fi

    echo -e "${CYAN}Creating worktree...${RESET}"
    mkdir -p "$(dirname "$WORKTREE_PATH")"

    if [[ "$BRANCH_EXISTS" == "true" ]]; then
        git -C "$MAIN_TREE" worktree add "$WORKTREE_PATH" "$BRANCH"
    else
        # Branch from the tracked upstream rather than local HEAD. A main
        # that has not been fetched today omits commits the new branch is
        # meant to build on, and nothing surfaces that gap until the work is
        # already under review. "--base HEAD" asks for the local tip.
        BASE="$BASE_REF"
        if [[ -z "$BASE" ]]; then
            UPSTREAM="$(git -C "$MAIN_TREE" rev-parse --abbrev-ref --symbolic-full-name '@{u}' 2>/dev/null || true)"
            if [[ -n "$UPSTREAM" ]]; then
                if [[ "$NO_FETCH" != "true" ]]; then
                    echo -e "${CYAN}Refreshing $UPSTREAM...${RESET}"
                    git -C "$MAIN_TREE" fetch --quiet "${UPSTREAM%%/*}" "${UPSTREAM#*/}" 2>/dev/null \
                        || echo -e "${YELLOW}  fetch failed; using the $UPSTREAM already on disk${RESET}"
                fi
                BASE="$UPSTREAM"
            else
                echo -e "${YELLOW}Current branch tracks no upstream; falling back to HEAD${RESET}"
                BASE="HEAD"
            fi
        fi
        BASE_DESC="$(git -C "$MAIN_TREE" log --oneline -1 "$BASE")"
        echo -e "${YELLOW}Branch '$BRANCH' doesn't exist, creating from ${BOLD}$BASE${RESET}${YELLOW}:${RESET}"
        echo -e "  ${CYAN}$BASE_DESC${RESET}"
        LOCAL_ONLY="$(git -C "$MAIN_TREE" rev-list --count "$BASE..HEAD" 2>/dev/null || echo 0)"
        # Only worth saying when the base was picked FOR you. An explicit
        # --base onto another line (a backport, say) leaves hundreds of
        # commits behind by design, and counting them there is noise.
        if [[ -z "$BASE_REF" && "$LOCAL_ONLY" != "0" ]]; then
            echo -e "${YELLOW}  local HEAD has $LOCAL_ONLY commit(s) not in $BASE, excluded from this branch${RESET}"
            echo -e "${YELLOW}  re-run with --base HEAD if you meant to build on them${RESET}"
        fi
        # Repeated in the closing summary. A build can run for minutes after
        # this point, so a reader who sees only the tail of the log would
        # otherwise never learn which base the branch was cut from.
        CREATED_BASE="$BASE"
        CREATED_BASE_SHA="$(git -C "$MAIN_TREE" rev-parse --short "$BASE")"
        if [[ -z "$BASE_REF" ]]; then
            EXCLUDED_COMMITS="$LOCAL_ONLY"
        fi
        git -C "$MAIN_TREE" worktree add -b "$BRANCH" "$WORKTREE_PATH" "$BASE"
    fi
    echo -e "${GREEN}✓ Worktree created${RESET}"
else
    if [[ ! -d "$WORKTREE_PATH" ]]; then
        echo -e "${RED}Error: Worktree doesn't exist at $WORKTREE_PATH${RESET}"
        echo -e "Use without --setup-only to create it"
        exit 1
    fi
fi

cd "$WORKTREE_PATH"

# Step 2: Symlink lib/ submodules from main tree (instead of cloning fresh)
link_lib_from_main() {
    # Step 2: Symlink lib/ submodules from main tree (instead of cloning fresh)
    # This includes source headers AND generated files (like libhv/include/hv/)
    # We symlink each submodule directory individually to preserve lib/ structure
    echo -e "${CYAN}Symlinking lib/ submodules from main tree...${RESET}"

    # Get list of submodules in lib/
    SUBMODULES=$(git -C "$MAIN_TREE" config --file .gitmodules --get-regexp path | grep "^submodule\." | awk '{print $2}' | grep "^lib/")
    # Also include non-submodule files in lib/ (LIB_NON_SUBMODULE_ITEMS, above)

    # Ensure lib/ directory exists
    mkdir -p "$WORKTREE_PATH/lib"

    # Symlink each submodule directory
    for submod in $SUBMODULES; do
        MAIN_SUBMOD="$MAIN_TREE/$submod"
        WORKTREE_SUBMOD="$WORKTREE_PATH/$submod"

        if is_private_submodule "$submod"; then
            continue
        fi

        if [[ -L "$WORKTREE_SUBMOD" ]]; then
            echo -e "  $submod: ${GREEN}already symlinked${RESET}"
        elif [[ -d "$WORKTREE_SUBMOD" ]]; then
            echo -e "  $submod: ${YELLOW}replacing with symlink${RESET}"
            rm -rf "$WORKTREE_SUBMOD"
            ln -s "$MAIN_SUBMOD" "$WORKTREE_SUBMOD"
        else
            ln -s "$MAIN_SUBMOD" "$WORKTREE_SUBMOD"
            echo -e "  $submod: ${GREEN}symlinked${RESET}"
        fi
    done

    # Symlink non-submodule items
    for item in "${LIB_NON_SUBMODULE_ITEMS[@]}"; do
        MAIN_ITEM="$MAIN_TREE/lib/$item"
        WORKTREE_ITEM="$WORKTREE_PATH/lib/$item"

        if [[ -e "$MAIN_ITEM" ]]; then
            if [[ -L "$WORKTREE_ITEM" ]]; then
                echo -e "  lib/$item: ${GREEN}already symlinked${RESET}"
            elif [[ -e "$WORKTREE_ITEM" ]]; then
                rm -rf "$WORKTREE_ITEM"
                ln -s "$MAIN_ITEM" "$WORKTREE_ITEM"
                echo -e "  lib/$item: ${GREEN}symlinked${RESET}"
            else
                ln -s "$MAIN_ITEM" "$WORKTREE_ITEM"
                echo -e "  lib/$item: ${GREEN}symlinked${RESET}"
            fi
        fi
    done

    checkout_private_submodules
    warn_if_docker_mount_probes_lvgl

    echo -e "${CYAN}Restoring shared submodule pointers...${RESET}"
    restore_shared_module_pointers "$MAIN_TREE" "$WORKTREE_PATH"
}

# mk/cross.mk bind-mounts the directory the symlinked lib/ entries point into, so
# a Docker cross-build resolves them the same way inside the container. A tree
# that works out whether it is a worktree by asking where lib/lvgl really lives
# gets the wrong answer once lvgl is a private checkout under this worktree: it
# concludes there is nothing to mount, and the entries that ARE still symlinks
# dangle. Native builds are unaffected.
warn_if_docker_mount_probes_lvgl() {
    local cross="$WORKTREE_PATH/mk/cross.mk"
    [[ -f "$cross" ]] || return 0
    grep -q 'realpath lib/lvgl' "$cross" || return 0
    echo -e "  ${YELLOW}mk/cross.mk on this branch detects a worktree by probing lib/lvgl,${RESET}"
    echo -e "  ${YELLOW}which is now a private checkout here — Docker cross-builds from this${RESET}"
    echo -e "  ${YELLOW}worktree will not mount the main tree's lib/. Merge the branch that${RESET}"
    echo -e "  ${YELLOW}generalizes that detection, or cross-build from the main tree.${RESET}"
}

# The patch-drift stamp check_patch_drift.py keeps in a submodule's git dir. It
# records which revision of each patch went in, so it belongs to the checkout it
# describes and has to travel with a copied one.
PATCH_DRIFT_STAMP="helix-patches-applied.json"

# Set when a private submodule ends up somewhere the main tree's patches do not
# describe, so the patch reconcile below knows it has real work to do.
PRIVATE_SUBMODULES_NEED_PATCHES=false

# Git names a submodule's git dir after its .gitmodules SECTION, which is not
# always its path: lib/lvgl is section "lvgl", so its git dir is modules/lvgl
# while lib/helix-xml's is modules/lib/helix-xml.
submodule_section_name() {
    local want="$1"
    git -C "$MAIN_TREE" config --file .gitmodules --get-regexp '^submodule\..*\.path$' 2>/dev/null \
        | awk -v p="$want" '$2 == p { n = $1; sub(/^submodule\./, "", n); sub(/\.path$/, "", n); print n; exit }'
}

submodule_origin_url() {
    git -C "$MAIN_TREE" config --file .gitmodules --get "submodule.$1.url" 2>/dev/null || true
}

# True when a directory holds anything besides its own .git.
has_worktree_content() {
    local dir="$1" entry
    for entry in "$dir"/* "$dir"/.[!.]*; do
        [[ -e "$entry" || -L "$entry" ]] || continue
        [[ "$(basename "$entry")" == ".git" ]] && continue
        return 0
    done
    return 1
}

# Materialize one private submodule by COPYING the main tree's checkout rather
# than checking it out fresh. A fresh checkout writes fresh mtimes, and every
# object in the cloned build/obj/ that was compiled against those headers is
# then out of date — a new worktree would pay a full cold rebuild for a
# submodule whose content it already has. The copy-on-write primitive keeps the
# mtimes, so those objects stay valid.
#
# Three pieces have to be separated for this to be a private checkout rather
# than a second view of a shared one:
#   - the FILES are copied, so this tree's patches only ever rewrite its own;
#   - the GIT DIR is a local clone, which hardlinks the object store: no network,
#     no second copy of 500 MB of packs, and independent refs, HEAD and index;
#   - the `.git` file is written fresh. Copying the source's would name the
#     source's git dir, which is precisely the sharing being removed here.
# Returns non-zero when there is nothing to copy from, leaving the caller to
# fall back to a fresh clone.
materialize_private_submodule() {
    local submod="$1"
    local src="$MAIN_TREE/$submod" dst="$WORKTREE_PATH/$submod"
    local name url src_gitdir wt_gitdir pinned src_head entry base

    # A checked-out submodule always carries its own `.git`. A deinitialized one
    # is a bare empty directory, and rev-parse inside it answers the
    # SUPERPROJECT's git dir and HEAD — copying from that would fill lib/<sub>
    # with a clone of helixscreen itself and report success.
    [[ -e "$src/.git" ]] || return 1
    src_gitdir="$(git -C "$src" rev-parse --absolute-git-dir 2>/dev/null || true)"
    src_head="$(git -C "$src" rev-parse --verify --quiet HEAD 2>/dev/null || true)"
    [[ -n "$src_gitdir" && -n "$src_head" && -d "$src_gitdir" ]] || return 1

    name="$(submodule_section_name "$submod")"
    [[ -n "$name" ]] || name="$submod"
    wt_gitdir="$WORKTREE_GIT_DIR/modules/$name"
    pinned="$(git -C "$WORKTREE_PATH" rev-parse --verify --quiet "HEAD:$submod" 2>/dev/null || true)"

    rm -rf "$wt_gitdir"
    mkdir -p "$(dirname "$wt_gitdir")" "$(dirname "$dst")"
    git clone --quiet --local --no-checkout --separate-git-dir "$wt_gitdir" \
        "$src_gitdir" "$dst" 2>/dev/null || return 1
    git -C "$wt_gitdir" config core.worktree "$dst"
    url="$(submodule_origin_url "$submod")"
    # origin is the public remote, not the neighbouring checkout it was cloned
    # from, so committing and pushing from in here works as it does in main.
    [[ -n "$url" ]] && git -C "$dst" remote set-url origin "$url"

    for entry in "$src"/* "$src"/.[!.]*; do
        [[ -e "$entry" ]] || continue
        base="$(basename "$entry")"
        [[ "$base" == ".git" ]] && continue
        clone_tree "$entry" "$dst/"
    done

    # HEAD and the index describe the commit the files were copied FROM, so the
    # checkout reads exactly as the main tree's does: clean apart from the patch
    # hunks in its working tree.
    git -C "$dst" update-ref --no-deref HEAD "$src_head"
    git -C "$dst" read-tree HEAD
    # The HEAD file is a prerequisite of build/.patches-applied, which every
    # object lists directly and reaches through libhv.a, so a fresh mtime here rebuilds
    # the whole tree. It now names the commit the main tree's HEAD names, so
    # adopt that file's mtime, as the source mtime sync does for identical bytes.
    # A pin that differs is checked out below and rewrites HEAD fresh again.
    touch -r "$src_gitdir/HEAD" "$wt_gitdir/HEAD"
    if [[ -f "$src_gitdir/$PATCH_DRIFT_STAMP" ]]; then
        clone_file "$src_gitdir/$PATCH_DRIFT_STAMP" "$wt_gitdir/$PATCH_DRIFT_STAMP"
    fi

    # Reconcile the pin. The main tree sits at ITS branch's commit, which this
    # branch need not share. Checking out the pinned commit rewrites only the
    # files that actually differ between the two, so everything else keeps the
    # mtime that keeps its object valid — which is what makes copy-then-fix
    # cheaper than a fresh checkout rather than merely different. --force
    # discards the copied patch hunks, and can discard nothing else: this
    # working tree was created from a copy seconds ago and no one has seen it.
    if [[ -n "$pinned" && "$pinned" != "$src_head" ]]; then
        echo -e "  $submod: ${YELLOW}pin differs from the main tree ($(echo "$src_head" | cut -c1-8) -> $(echo "$pinned" | cut -c1-8))${RESET}"
        # The function runs as an `if` condition, where `set -e` is suppressed,
        # so a failure here has to be returned rather than left to abort.
        git -C "$dst" checkout --detach --force --quiet "$pinned" || return 1
        PRIVATE_SUBMODULES_NEED_PATCHES=true
    fi
    return 0
}

# Undo the main tree's patch set in this worktree's private checkouts. They are
# copied from the main tree with its patches applied, and reapply-patches resets
# only the files THIS branch's patch list names, so a hunk or a created file from
# a patch only the main tree carries would otherwise ship in this branch's build.
# Every file those patches touch goes back to the pinned commit; a file they
# create, which the pin does not track, is removed.
unapply_main_tree_patches() {
    local submod dst f patches
    for submod in "${LIB_PRIVATE_SUBMODULES[@]}"; do
        dst="$WORKTREE_PATH/$submod"
        [[ -e "$dst/.git" ]] || continue
        patches=("$MAIN_TREE/patches/${submod#lib/}"*.patch)
        [[ -e "${patches[0]}" ]] || continue
        while IFS= read -r f; do
            if git -C "$dst" ls-files --error-unmatch -- "$f" >/dev/null 2>&1; then
                git -C "$dst" checkout --quiet HEAD -- "$f"
            else
                rm -f "$dst/$f"
            fi
        # -E, because `\|` in a basic regex is a GNU extension: BSD sed reads it
        # literally, matches nothing, and the main tree's patches all survive.
        done < <(sed -nE 's#^(---|\+\+\+) [ab]/##p' "${patches[@]}" | sort -u)
    done
}

# Give each private submodule its own working tree at the commit this branch
# points at. The git dir lands under .git/worktrees/<name>/modules/, so the
# checkout is independent of the main tree's and of every other worktree's.
checkout_private_submodules() {
    local submod dst wt_gitdir name clone_err line
    WORKTREE_GIT_DIR="$(git -C "$WORKTREE_PATH" rev-parse --absolute-git-dir)"

    for submod in "${LIB_PRIVATE_SUBMODULES[@]}"; do
        dst="$WORKTREE_PATH/$submod"
        name="$(submodule_section_name "$submod")"
        [[ -n "$name" ]] || name="$submod"
        wt_gitdir="$WORKTREE_GIT_DIR/modules/$name"

        if [[ -L "$dst" ]]; then
            rm "$dst"
        fi

        # An interrupted run leaves a git dir with no checkout beside it, or a
        # checkout gutted down to its .git — a state that does not self-heal and
        # surfaces as a build error naming a missing object file rather than a
        # submodule. Both are ours and both are safe to redo, because the only
        # thing in either is what this script put there.
        if [[ -d "$wt_gitdir" ]] && { [[ ! -e "$dst/.git" ]] || ! has_worktree_content "$dst"; }; then
            echo -e "  $submod: ${YELLOW}interrupted materialization — redoing it${RESET}"
            rm -rf "$dst" "$wt_gitdir"
        fi

        if [[ -e "$dst/.git" ]]; then
            echo -e "  $submod: ${GREEN}already a private checkout${RESET}"
            continue
        fi

        # Files with no .git and no git dir of ours beside them are something a
        # person put there, not ours to delete. Everything past this point may
        # clear the path, so the check has to come first.
        if [[ -d "$dst" ]] && has_worktree_content "$dst"; then
            echo -e "  ${RED}$submod has content but is not a checkout — leaving it alone.${RESET}"
            echo -e "  ${YELLOW}Resolve by hand, then re-run with --setup-only.${RESET}"
            continue
        fi

        rm -rf "$dst"
        if materialize_private_submodule "$submod"; then
            echo -e "  $submod: ${GREEN}private checkout (copied from the main tree, mtimes kept)${RESET}"
            continue
        fi

        # No usable checkout to copy from: fall back to a fresh clone, which
        # needs the network and arrives unpatched.
        echo -e "  $submod: ${CYAN}private checkout (fresh clone — nothing to copy from)${RESET}"
        rm -rf "$dst" "$wt_gitdir"
        mkdir -p "$dst"
        # git refuses the file transport for submodules unless
        # protocol.file.allow says otherwise, and only the command-line form is
        # consulted for the inner clone. The URLs come from this tree's own
        # .gitmodules, which is already the code about to be compiled.
        if clone_err="$(git -C "$WORKTREE_PATH" -c protocol.file.allow=always \
                            submodule update --init "$submod" 2>&1)"; then
            PRIVATE_SUBMODULES_NEED_PATCHES=true
            continue
        fi

        # A fallback that hides why it fell back leaves the symlink looking like
        # a choice rather than a defeat, so say what git said.
        echo -e "  $submod: ${YELLOW}checkout failed${RESET}"
        while IFS= read -r line; do
            if [[ -n "$line" ]]; then echo -e "    ${YELLOW}git: $line${RESET}"; fi
        done <<< "$clone_err"
        echo -e "  ${YELLOW}falling back to a symlink — patches applied here will land in the MAIN tree's submodule${RESET}"
        rmdir "$dst" 2>/dev/null || true
        ln -s "$MAIN_TREE/$submod" "$dst"
    done
}

# Assert every lib/ submodule sits at the commit this branch pins. `git
# submodule status` cannot answer this in a worktree — it refuses to scan a tree
# where a gitlink path is a symlink — so ask each checkout directly.
#
# A private submodule at the wrong revision is fatal: it compiles, it links, and
# it is not the code this branch describes. A symlinked one can only ever be at
# the main tree's revision, so a mismatch there is a warning about a difference
# nothing in this worktree can fix.
check_submodule_pins() {
    local submod pinned actual fatal=false
    echo -e "${CYAN}Verifying submodule revisions...${RESET}"
    for submod in $(git -C "$MAIN_TREE" config --file .gitmodules --get-regexp path \
                        | grep "^submodule\." | awk '{print $2}' | grep "^lib/"); do
        pinned="$(git -C "$WORKTREE_PATH" rev-parse --verify --quiet "HEAD:$submod" 2>/dev/null || true)"
        actual="$(git -C "$WORKTREE_PATH/$submod" rev-parse --verify --quiet HEAD 2>/dev/null || true)"
        [[ -n "$pinned" && -n "$actual" ]] || continue
        [[ "$pinned" == "$actual" ]] && continue
        if is_private_submodule "$submod"; then
            echo -e "  ${RED}${BOLD}$submod is at $actual, this branch pins $pinned${RESET}"
            fatal=true
        else
            echo -e "  ${YELLOW}$submod is at $actual, this branch pins $pinned${RESET}"
            echo -e "  ${YELLOW}  (shared with the main tree — it holds whichever revision that tree checked out)${RESET}"
        fi
    done
    if [[ "$fatal" == "true" ]]; then
        echo ""
        echo -e "${RED}${BOLD}================================================================${RESET}"
        echo -e "${RED}${BOLD}  A private submodule is not at the revision this branch pins.${RESET}"
        echo -e "${RED}${BOLD}================================================================${RESET}"
        echo -e "${YELLOW}Building now would compile a different version of that library than"
        echo -e "the branch describes, and nothing downstream would say so.${RESET}"
        echo -e "Fix with: ${CYAN}git -C <submodule> checkout <pinned-sha>${RESET}"
        exit 1
    fi
    echo -e "${GREEN}✓ Submodules match this branch's pins${RESET}"
}

# --unlink / --relink operate on lib/ only and then stop. They must NOT fall
# through to the rest of setup: that re-clones build/obj from the main tree,
# which would discard this worktree's build state mid-merge.
if [[ -n "$LINK_MODE" ]]; then
    if [[ "$LINK_MODE" == "unlink" ]]; then
        unlink_lib_for_git
    else
        link_lib_from_main
        echo -e "${GREEN}✓ lib/ relinked — builds will reuse the main tree again${RESET}"
    fi
    exit 0
fi

link_lib_from_main

# Step 2b: Adopt the main tree's mtimes for byte-identical files
#
# Without this, everything below is nearly worthless. `git worktree add` writes
# every file fresh, so the whole checkout is newer than the artifacts we are
# about to clone, and make rebuilds essentially all of them — twice over:
#
#   - the .d files list include/*.h per object, lvgl_pch.h and lv_conf.h among
#     them, and EVERY C++ object force-includes lvgl_pch.h, so one fresh header
#     invalidates the entire tree.
#
# Measured on a fresh worktree of an up-to-date main tree: 1945 of 1967 cloned
# objects recompiled (~6.5 min) purely because of checkout timestamps.
#
# This is NOT blanket back-dating. A file's mtime is changed only when its
# content is byte-identical to the main tree's file at the same path, and the
# value adopted is that same file's mtime. The invariant is that for matching
# content the (source, object) mtime ordering in the worktree equals the
# ordering in the main tree — so make reaches the same up-to-date decision here
# that it reached there, against objects cloned from there. Anything that
# differs (a branch with real changes, a later edit) keeps its fresh mtime and
# rebuilds normally. See scripts/sync-worktree-mtimes.py.
echo -e "${CYAN}Aligning file timestamps with main tree...${RESET}"
if ! python3 "$MAIN_TREE/scripts/sync-worktree-mtimes.py" \
        --main "$MAIN_TREE" --worktree "$WORKTREE_PATH"; then
    echo -e "  ${YELLOW}mtime sync failed — build will be correct but slow${RESET}"
fi

# Step 3: Create build directory structure and clone object files
echo -e "${CYAN}Setting up build directory...${RESET}"

# HELIX_BUILD_ROOT puts this worktree's build output on another drive: build/ becomes
# a symlink to $HELIX_BUILD_ROOT/<worktree dir name>. A target left by an earlier
# worktree of the same name holds another branch's build, so a fresh link empties it.
# A build/ that already exists (a re-run) is kept as it is.
if [[ -n "${HELIX_BUILD_ROOT:-}" ]]; then
    if [[ "$HELIX_BUILD_ROOT" != /* || ! -d "$HELIX_BUILD_ROOT" ]]; then
        echo -e "${RED}Error: HELIX_BUILD_ROOT must be an existing absolute directory (got '$HELIX_BUILD_ROOT')${RESET}" >&2
        exit 1
    fi
    BUILD_ROOT_ABS="$(cd "$HELIX_BUILD_ROOT" && pwd -P)"
    WT_DIR_NAME="$(basename "$WORKTREE_PATH")"
    BUILD_TARGET="$BUILD_ROOT_ABS/$WT_DIR_NAME"
    if [[ -z "$WT_DIR_NAME" || "$WT_DIR_NAME" == "." || "$WT_DIR_NAME" == "/" ]]; then
        echo -e "${RED}Error: cannot derive a build directory name from '$WORKTREE_PATH'${RESET}" >&2
        exit 1
    fi
    if [[ -L "$WORKTREE_PATH/build" ]]; then
        mkdir -p "$BUILD_TARGET"
        echo -e "  build/: ${GREEN}already linked to $(readlink "$WORKTREE_PATH/build")${RESET}"
    elif [[ -e "$WORKTREE_PATH/build" ]]; then
        echo -e "  build/: ${YELLOW}already a real directory; HELIX_BUILD_ROOT not applied${RESET}"
    else
        # The marker names the worktree that owns the target. Only a target marked
        # for THIS worktree is emptied; an unmarked non-empty one holds someone
        # else's data, and one marked for another path is a live sibling's build.
        WT_REAL="$(realpath "$WORKTREE_PATH")"
        MARKER="$BUILD_TARGET/.helix-build-owner"
        if [[ -e "$BUILD_TARGET" ]]; then
            if [[ -f "$MARKER" ]]; then
                if [[ "$(cat "$MARKER")" != "$WT_REAL" ]]; then
                    echo -e "${RED}Error: $BUILD_TARGET belongs to another worktree ($(cat "$MARKER")); not touching it${RESET}" >&2
                    exit 1
                fi
            elif [[ -n "$(find "$BUILD_TARGET" -mindepth 1 -maxdepth 1 -print -quit)" ]]; then
                echo -e "${RED}Error: $BUILD_TARGET exists without a .helix-build-owner marker; not touching it${RESET}" >&2
                echo -e "  Move it away or pick another HELIX_BUILD_ROOT." >&2
                exit 1
            fi
        fi
        mkdir -p "$BUILD_TARGET"
        find "$BUILD_TARGET" -mindepth 1 -maxdepth 1 -exec rm -rf {} +
        printf '%s\n' "$WT_REAL" | tr -d '\n' > "$MARKER"
        ln -s "$BUILD_TARGET" "$WORKTREE_PATH/build"
        echo -e "  build/: ${GREEN}linked to $BUILD_TARGET${RESET}"
    fi
fi

mkdir -p build/lib build/obj build/bin

# Step 3b: Hardlink object files from main tree
# This is the big win — avoids recompiling 900+ .o files from scratch.
# Hardlinks are instant, zero disk cost (same filesystem), and make will
# only recompile files whose sources diverge in the worktree.
MAIN_OBJ="$MAIN_TREE/build/obj"
WORKTREE_OBJ="$WORKTREE_PATH/build/obj"
if [[ -d "$MAIN_OBJ" ]]; then
    # Check if obj/ already has content (re-run of setup)
    OBJ_COUNT=$(find "$WORKTREE_OBJ" -name "*.o" 2>/dev/null | wc -l | tr -d ' ')
    if [[ "$OBJ_COUNT" -gt 10 ]]; then
        echo -e "  build/obj: ${GREEN}already populated ($OBJ_COUNT objects)${RESET}"
    elif [[ -n "$(git -C "$WORKTREE_PATH" diff --no-renames --diff-filter=AD --name-only \
            HEAD "$(git -C "$MAIN_TREE" rev-parse HEAD)" -- '*.cpp' '*.c' 2>/dev/null | head -n1)" ||
            -n "$(git -C "$WORKTREE_PATH" diff --raw HEAD "$(git -C "$MAIN_TREE" rev-parse HEAD)" -- lib 2>/dev/null | head -n1)" ]]; then
        # A source added or removed between this branch and the main tree leaves an
        # object with no matching source here (or none for a new one), and a lib/
        # submodule pinned elsewhere makes its objects describe other code under a
        # fresh-looking mtime. make links every object it finds, so a stale one lands
        # in the binary. Changed sources are fine: the mtime sync leaves them fresh
        # and they rebuild.
        echo -e "  build/obj: ${YELLOW}not cloned: this branch's source set differs from the main tree's (ccache covers the rebuild)${RESET}"
    else
        echo -e "${CYAN}Cloning build objects from main tree...${RESET}"
        # Clone all build artifacts (.o, .d, .ccj) from main tree.
        # On macOS/APFS: cp -Rc uses clonefile() — instant, zero disk until modified,
        #   and each side is independent (no risk of worktree clobbering main tree).
        # On Linux: falls back to regular copy (still faster than recompiling).
        # Either way, make only recompiles files whose sources diverge in the worktree.
        CLONE_START=$(date +%s)
        rm -rf "$WORKTREE_OBJ"
        # A build running in the main tree renames its *.tmp files away mid-copy, which
        # fails cp; the objects are only a cache, so finish the setup and drop the strays.
        cp -Rc "$MAIN_OBJ" "$WORKTREE_OBJ" 2>/dev/null || cp -a "$MAIN_OBJ" "$WORKTREE_OBJ" ||
            echo -e "  build/obj: ${YELLOW}some files changed during the copy (a build is running in the main tree); continuing${RESET}"
        find "$WORKTREE_OBJ" -name '*.tmp' -delete 2>/dev/null || true
        CLONE_END=$(date +%s)
        NEW_COUNT=$(find "$WORKTREE_OBJ" -name "*.o" 2>/dev/null | wc -l | tr -d ' ')
        echo -e "  build/obj: ${GREEN}cloned $NEW_COUNT objects in $((CLONE_END - CLONE_START))s${RESET}"

        # Drop objects whose source is uncommitted in the main tree.
        #
        # A cloned object was built from the main tree's WORKING copy. The
        # worktree checks out the COMMITTED version, so for any path the main
        # tree reports dirty the two disagree and the object describes code that
        # is not in this worktree. The mtime sync leaves such a file fresh, which
        # is usually enough to force a rebuild, but it is not enough on its own:
        # the compiler cache can still answer the fresh compile with an object
        # built elsewhere (base_dir collapses the worktree path, and
        # `sloppiness = pch_defines` relaxes what it hashes). The failure is
        # silent and lands at link time as an undefined reference, pointing at
        # whichever worktree compiled first.
        #
        # Deleting the object removes the choice: that TU compiles here, now.
        DIRTY_OBJS=0
        while read -r src_rel; do
            [[ -n "$src_rel" ]] || continue
            case "$src_rel" in src/*.cpp | src/*.c) ;; *) continue ;; esac
            obj_rel="${src_rel#src/}"
            obj_rel="${obj_rel%.*}.o"
            if [[ -f "$WORKTREE_OBJ/$obj_rel" ]]; then
                rm -f "$WORKTREE_OBJ/$obj_rel"
                DIRTY_OBJS=$((DIRTY_OBJS + 1))
            fi
        done < <(git -C "$MAIN_TREE" status --porcelain -- 'src/*.cpp' 'src/*.c' 2>/dev/null | sed 's/^...//')
        if [[ "$DIRTY_OBJS" -gt 0 ]]; then
            echo -e "  build/obj: ${YELLOW}dropped $DIRTY_OBJS object(s) whose source is uncommitted in the main tree${RESET}"
        fi

        # Validate object file architecture — cross-compilation leaves wrong-arch .o files
        SAMPLE_OBJ=$(find "$WORKTREE_OBJ" -name "*.o" -print -quit 2>/dev/null)
        if [[ -n "$SAMPLE_OBJ" ]]; then
            # Probe with `file`, not `objdump -f`. Apple's objdump cannot emit the
            # GNU "architecture:" line for Mach-O at all, so under `set -euo
            # pipefail` the grep found nothing, the pipeline exited 1, and the
            # whole setup aborted HERE — leaving the worktree with cloned objects
            # but no build markers, no git excludes and no initial build.
            # (Re-running the script "fixed" it only because the second run skips
            # this branch entirely.) `file -b` answers on both toolchains:
            #   macOS: "Mach-O 64-bit object arm64"
            #   Linux: "ELF 64-bit LSB relocatable, x86-64, ..."
            SAMPLE_ARCH=$(file -b "$SAMPLE_OBJ" 2>/dev/null || true)
            HOST_ARCH_CHECK=$(uname -m)
            # macOS reports Apple Silicon as arm64, Linux as aarch64. Without this
            # the aarch64 branch below never matched on a Mac and the check was dead.
            [[ "$HOST_ARCH_CHECK" == "arm64" ]] && HOST_ARCH_CHECK=aarch64
            ARCH_MISMATCH=false
            # Only a POSITIVE identification of the wrong architecture may set this.
            # An empty or unrecognized probe must fall through untouched: this flag
            # gates an `rm -rf` of the object cache, so failing open costs one slow
            # build while failing closed silently deletes a good cache on every
            # setup. That is exactly what a bare `|| true` on the old objdump
            # pipeline would have done on an Intel Mac — empty SAMPLE_ARCH matched
            # neither "x86-64" nor "i386", so both negated tests passed.
            case "$HOST_ARCH_CHECK" in
                x86_64)
                    if [[ "$SAMPLE_ARCH" == *arm64* || "$SAMPLE_ARCH" == *aarch64* ]]; then
                        ARCH_MISMATCH=true
                    fi
                    ;;
                aarch64)
                    if [[ "$SAMPLE_ARCH" == *x86-64* || "$SAMPLE_ARCH" == *x86_64* ||
                          "$SAMPLE_ARCH" == *i386* ]]; then
                        ARCH_MISMATCH=true
                    fi
                    ;;
            esac
            if [[ "$ARCH_MISMATCH" == "true" ]]; then
                echo -e "  build/obj: ${YELLOW}wrong architecture ($SAMPLE_ARCH for $HOST_ARCH_CHECK), clearing — will rebuild from scratch${RESET}"
                rm -rf "$WORKTREE_OBJ"
                mkdir -p "$WORKTREE_OBJ"
            fi
        fi
    fi
else
    echo -e "  build/obj: ${YELLOW}main tree not built yet (will build from scratch)${RESET}"
fi

# Step 3b2: Clone generated headers (build/generated/contributors.h)
# Small, but a missing one puts the objects that include it — and therefore the
# link — back on the critical path of an otherwise no-op build.
MAIN_GEN="$MAIN_TREE/build/generated"
if [[ -d "$MAIN_GEN" && ! -d "$WORKTREE_PATH/build/generated" ]]; then
    mkdir -p "$WORKTREE_PATH/build"
    cp -Rc "$MAIN_GEN" "$WORKTREE_PATH/build/generated" 2>/dev/null \
        || cp -a "$MAIN_GEN" "$WORKTREE_PATH/build/generated"
    echo -e "  build/generated: ${GREEN}cloned${RESET}"
    # The clone describes the main tree's branch. When this branch's generator
    # or its input differs, the copied header can still read newer than both and
    # make keeps it, compiling another branch's contributor table here.
    for input in CONTRIBUTORS.txt scripts/gen-contributors.sh; do
        if [[ -e "$MAIN_TREE/$input" || -e "$WORKTREE_PATH/$input" ]] \
           && ! cmp -s "$MAIN_TREE/$input" "$WORKTREE_PATH/$input"; then
            rm -f "$WORKTREE_PATH/build/generated/contributors.h"
            echo -e "  build/generated/contributors.h: ${YELLOW}dropped ($input differs from the main tree's)${RESET}"
            break
        fi
    done
fi

# Step 3c: Copy compile_commands.json for clangd support
#
# Both halves of the compile database are inherited from the main tree, and both
# describe ITS branch. Any source that exists there and not here — main runs
# hundreds of commits ahead of a release branch — arrives as an entry naming a
# file this worktree does not have. Nothing notices until a gate walks the
# database: quality-checks.sh's clang-divergence pass hands every entry to
# clang++, which reports `no such file or directory` and fails the run, so the
# pre-push hook rejects a push over files the branch never contained.
#
# Drop those on both sides. The .ccj fragments matter as much as the assembled
# JSON: the build reassembles the JSON from whatever fragments are present, so
# fixing only the JSON lets the next build put the phantoms straight back.
if [[ -d "$WORKTREE_OBJ" ]]; then
    PRUNED=$(python3 - "$WORKTREE_PATH" "$MAIN_TREE" <<'PRUNE_CCJ'
import json, os, pathlib, sys
worktree, main_tree = sys.argv[1], sys.argv[2]
# Both spellings of each root: on macOS /var and /private/var name the same
# directory, and a fragment can carry either, so a single string replace misses.
def spellings(path):
    """Every way this directory can be written. On macOS /var is a symlink to
    /private/var, so a fragment and $MAIN_TREE can name one directory two ways
    and a single string replace silently matches neither."""
    out = [path, os.path.realpath(path)]
    for p in list(out):
        out.append(p[len("/private"):] if p.startswith("/private/") else "/private" + p)
    seen = []
    for p in out:
        if p and p not in seen:
            seen.append(p)
    # Longest first, so /private/var/x is consumed before /var/x.
    return sorted(seen, key=len, reverse=True)

roots = spellings(main_tree)
removed = 0
for frag in (pathlib.Path(worktree) / "build").rglob("*.ccj"):
    text = frag.read_text()
    # A cloned fragment describes the MAIN tree. Repoint it here first — the
    # objects it goes with were just cloned and are perfectly good — and only
    # then decide whether its source exists on this branch.
    fixed = text
    for r in roots:
        fixed = fixed.replace(r, worktree)
    try:
        entry = json.loads(fixed.strip().splitlines()[0])
    except Exception:
        frag.unlink()
        removed += 1
        continue
    if not os.path.exists(entry.get("file", "")):
        frag.unlink()
        removed += 1
    elif fixed != text:
        frag.write_text(fixed)
print(removed)
PRUNE_CCJ
    ) || PRUNED=0
    [[ "${PRUNED:-0}" -gt 0 ]] \
        && echo -e "  build/obj: ${YELLOW}pruned $PRUNED .ccj fragment(s) for sources absent on this branch${RESET}"
fi

if [[ -f "$MAIN_TREE/compile_commands.json" ]]; then
    # Rewrite main-tree paths to this worktree, then drop entries whose file is
    # not actually here. Counts come back on one line; `read` rather than
    # `set --`, which would clobber the script's own positional parameters.
    CCJSON_COUNTS=$(
        sed "s|${MAIN_TREE}|${WORKTREE_PATH}|g" "$MAIN_TREE/compile_commands.json" \
        | python3 -c '
import json, os, sys
out = sys.argv[1]
raw = sys.stdin.read().strip()
try:
    entries = json.loads(raw) if raw else []
except json.JSONDecodeError:
    entries = []          # unusable database: emit an empty one, never a broken one
kept = [e for e in entries if os.path.exists(e.get("file", ""))]
json.dump(kept, open(out, "w"), indent=2)
print(len(kept), len(entries) - len(kept))
' "$WORKTREE_PATH/compile_commands.json"
    ) || CCJSON_COUNTS=""

    if [[ -n "$CCJSON_COUNTS" ]]; then
        read -r CC_KEPT CC_DROPPED <<< "$CCJSON_COUNTS"
        if [[ "${CC_DROPPED:-0}" -gt 0 ]]; then
            echo -e "  compile_commands.json: ${GREEN}$CC_KEPT entries${RESET} (${YELLOW}dropped $CC_DROPPED for sources absent on this branch${RESET})"
        else
            echo -e "  compile_commands.json: ${GREEN}copied and paths rewritten${RESET}"
        fi
    else
        echo -e "  compile_commands.json: ${YELLOW}could not be filtered — skipped${RESET}"
    fi
fi

# Step 3d: Carry the main tree's local Claude settings into the worktree
#
# settings.local.json is globally gitignored, so a new worktree starts without
# the permissions granted in the main tree. Main-tree paths inside it are
# rewritten the same way compile_commands.json is above.
if command -v python3 >/dev/null 2>&1 && [[ -f "$MAIN_TREE/.claude/settings.local.json" ]]; then
    mkdir -p "$WORKTREE_PATH/.claude"
    if MAIN_TREE="$MAIN_TREE" WORKTREE_PATH="$WORKTREE_PATH" python3 - 2>/dev/null <<'PYEOF'
import json, os, pathlib

main = os.environ["MAIN_TREE"]
wt = os.environ["WORKTREE_PATH"]
src = pathlib.Path(main, ".claude", "settings.local.json")
dst = pathlib.Path(wt, ".claude", "settings.local.json")

# A malformed local file is left behind rather than sinking worktree setup.
cfg = json.loads(src.read_text().replace(main, wt))
dst.write_text(json.dumps(cfg, indent=2) + "\n")
PYEOF
    then
        echo -e "  .claude/settings.local.json: ${GREEN}copied and paths rewritten${RESET}"
    else
        echo -e "  .claude/settings.local.json: ${YELLOW}skipped (could not copy)${RESET}"
    fi
fi

# Step 4: Clone compiled libraries from the main tree
#
# Copies, not symlinks: these are build OUTPUTS. `make libhv-build` ends by copying the freshly-ar'd archive to
# build/lib/libhv.a, and cp follows a symlink — so a worktree that rebuilds
# libhv writes into the MAIN TREE's build/lib. Observed: a single fresh-worktree
# build moved the main tree's libhv.a mtime forward by five days, which left the
# main tree's own objects older than it and put them all back on the main
# tree's next build. One worktree setup, and the main tree rebuilds the world.
#
# The old `touch -h` here was also load-bearing in the wrong direction: it
# stamped the archive `now` to look "newer than source files", which is exactly
# the kind of invented timestamp that hides real work.
echo -e "${CYAN}Cloning compiled libraries from main tree...${RESET}"

MAIN_LIBS=("libhv.a" "libwpa_client.a")
for lib in "${MAIN_LIBS[@]}"; do
    MAIN_LIB="$MAIN_TREE/build/lib/$lib"
    WORKTREE_LIB="$WORKTREE_PATH/build/lib/$lib"

    if [[ -f "$MAIN_LIB" ]]; then
        if [[ -L "$WORKTREE_LIB" ]]; then
            rm -f "$WORKTREE_LIB"
            clone_file "$MAIN_LIB" "$WORKTREE_LIB"
            echo -e "  $lib: ${YELLOW}was a symlink into the main tree, replaced with a private clone${RESET}"
        elif [[ -f "$WORKTREE_LIB" ]]; then
            echo -e "  $lib: ${GREEN}already present (worktree-local)${RESET}"
        else
            clone_file "$MAIN_LIB" "$WORKTREE_LIB"
            echo -e "  $lib: ${GREEN}cloned${RESET}"
        fi
    else
        echo -e "  $lib: ${YELLOW}not found in main tree (will build from scratch)${RESET}"
    fi
done

# Step 5b: Validate library architectures
# Cross-compilation (make pi-test) can leave ARM .a files in build/lib/.
# Detect and remove them so make rebuilds for the correct architecture.
echo -e "${CYAN}Validating library architectures...${RESET}"
HOST_ARCH=$(uname -m)
for lib_file in "$WORKTREE_PATH/build/lib/"*.a; do
    [[ -f "$lib_file" ]] || continue
    [[ -L "$lib_file" ]] && continue  # Skip symlinks — they point to main tree
    LIB_NAME=$(basename "$lib_file")
    # Check first object file's architecture
    # `|| true`: see the objdump note in step 3b — a probe that cannot read the
    # file must yield "unknown", not abort the script under `set -e`.
    LIB_ARCH=$(objdump -f "$lib_file" 2>/dev/null | grep -m1 "architecture:" | awk -F',' '{print $1}' | awk '{print $NF}' || true)
    if [[ -n "$LIB_ARCH" ]]; then
        case "$HOST_ARCH" in
            x86_64)
                if [[ "$LIB_ARCH" != *"x86-64"* && "$LIB_ARCH" != *"i386"* ]]; then
                    echo -e "  $LIB_NAME: ${YELLOW}wrong architecture ($LIB_ARCH), removing — will rebuild${RESET}"
                    rm -f "$lib_file"
                fi
                ;;
            aarch64)
                if [[ "$LIB_ARCH" != *"aarch64"* ]]; then
                    echo -e "  $LIB_NAME: ${YELLOW}wrong architecture ($LIB_ARCH), removing — will rebuild${RESET}"
                    rm -f "$lib_file"
                fi
                ;;
        esac
    fi
done

echo -e "${GREEN}✓ Libraries configured${RESET}"

# Steps 6-7: Symlink the main tree's installed tool dependencies. node_modules
# serves the font converters, .venv the python tools, and the telemetry worker's
# node_modules pins the vite-node that scripts/release-health.sh runs; without
# it npx fetches whatever vite-node is newest, which need not run on this node.
link_from_main_tree() { # $1 = path relative to the tree root
    local rel=$1
    if [[ ! -d "$MAIN_TREE/$rel" ]]; then
        echo -e "  $rel: ${YELLOW}not found in main tree${RESET}"
    elif [[ -L "$WORKTREE_PATH/$rel" ]]; then
        echo -e "  $rel: ${GREEN}already symlinked${RESET}"
    else
        if [[ -d "$WORKTREE_PATH/$rel" ]]; then
            echo -e "  $rel: ${YELLOW}exists as real directory, replacing with symlink${RESET}"
            rm -rf "${WORKTREE_PATH:?}/$rel"
        fi
        ln -s "$MAIN_TREE/$rel" "$WORKTREE_PATH/$rel"
        echo -e "  $rel: ${GREEN}symlinked${RESET}"
    fi
}
echo -e "${CYAN}Symlinking tool dependencies...${RESET}"
for rel in node_modules .venv server/telemetry-worker/node_modules; do
    link_from_main_tree "$rel"
done
echo -e "${GREEN}✓ Development tools configured${RESET}"

# Step 8: Configure git excludes for symlinks (keeps git status clean)
echo -e "${CYAN}Configuring git excludes...${RESET}"

# Get the common git dir (shared by all worktrees)
# Note: info/exclude is read from GIT_COMMON_DIR, not the worktree's gitdir
GIT_COMMON_DIR=$(git -C "$WORKTREE_PATH" rev-parse --git-common-dir)
# Make it absolute if it's relative
if [[ ! "$GIT_COMMON_DIR" = /* ]]; then
    GIT_COMMON_DIR="$WORKTREE_PATH/$GIT_COMMON_DIR"
fi

EXCLUDE_FILE="$GIT_COMMON_DIR/info/exclude"
mkdir -p "$(dirname "$EXCLUDE_FILE")"

# Items to exclude (symlinks we created + build artifacts)
# Note: We exclude lib/* specifically because lib/ itself is a real directory
#
# lib/* hides the symlinks, but it would also hide the entries under lib/ that
# carry tracked content, so each of those is negated back in. Git cannot
# re-include a path whose parent directory is excluded, so the negation has to
# name the directory itself, not the files inside it.
#
# lib/mdns is negated with a TRAILING SLASH, which matches directories only.
# In the main tree it is a real directory and the negation applies, so tracked
# content there stays visible. In a worktree the path is a symlink, the
# negation does not apply, and lib/* keeps it hidden — otherwise every worktree
# reports a permanent `?? lib/mdns` for a symlink this script created. That
# stray entry is exactly what `git add -A` sweeps onto main as a blob
# replacing the tracked directory.
EXCLUDES=(
    "# HelixScreen worktree setup - auto-generated excludes"
    "lib/*"
    "!lib/helix-xml"
    "!lib/mdns/"
    "!lib/minilzo"
    "!lib/quirc"
    "!lib/libvterm"
    "node_modules"
    ".venv"
    "build/"
    "compile_commands.json"
    ".fonts.stamp"
)

# Drop a legacy slashless "!lib/mdns", which would re-expose the worktree
# symlink and defeat the "!lib/mdns/" line below.
if [[ -f "$EXCLUDE_FILE" ]] && grep -qxF '!lib/mdns' "$EXCLUDE_FILE"; then
    EXCLUDE_TMP=$(mktemp)
    grep -vxF '!lib/mdns' "$EXCLUDE_FILE" > "$EXCLUDE_TMP" && mv "$EXCLUDE_TMP" "$EXCLUDE_FILE"
    echo -e "  ${YELLOW}replaced legacy !lib/mdns with !lib/mdns/${RESET}"
fi

# Add excludes if not already present. Match whole lines: a substring test
# reports "!lib/mdns/" as already present when only "lib/mdns" is there.
for exclude in "${EXCLUDES[@]}"; do
    if ! grep -qxF "$exclude" "$EXCLUDE_FILE" 2>/dev/null; then
        echo "$exclude" >> "$EXCLUDE_FILE"
    fi
done

# Mark symlinked paths as skip-worktree so git ignores typechanges
echo -e "${CYAN}Marking symlinks as skip-worktree...${RESET}"
cd "$WORKTREE_PATH"

# Symlinked submodules only. The mark exists to hide the symlink's typechange,
# and a private checkout has none — marking one would instead hide a real change
# of its pinned revision from `git status`, `git add` and the revision check
# below, which is the one thing that must stay visible.
for submod in $SUBMODULES; do
    if is_private_submodule "$submod"; then
        git update-index --no-skip-worktree "$submod" 2>/dev/null || true
        continue
    fi
    git update-index --skip-worktree "$submod" 2>/dev/null || true
done

# Mark other lib items
# lib/mdns is a directory, not a submodule - mark its contents
git update-index --skip-worktree lib/mdns/mdns.h 2>/dev/null || true

echo -e "${GREEN}✓ Git excludes configured${RESET}"

# Step 9: Create build marker files to skip redundant checks
#
# .patches-applied and .fonts.stamp are prerequisites, not just markers, so a
# fresh `now` timestamp on them is not free:
#   - $(PATCHES_STAMP) is a prerequisite of every C++, LVGL, helix-xml and font
#     object and of libhv.a — stamping it `now` invalidates all of them;
#   - .fonts.stamp is a prerequisite of assets/fonts/*.c, which have no recipe,
#     so make marks them updated and recompiles all 46 font objects.
# Adopt the main tree's timestamps when it has them, for the same reason the
# source mtimes are synced above: reproduce the main tree's state rather than
# invent a newer one. .deps-checked is only ever compared against
# scripts/check-deps.sh, so `now` is both correct and what we want there.
echo -e "${CYAN}Creating build markers...${RESET}"
touch "$WORKTREE_PATH/build/.deps-checked"
copy_marker_mtime() {
    # $1 = path relative to tree root
    local main_marker="$MAIN_TREE/$1" wt_marker="$WORKTREE_PATH/$1"
    touch "$wt_marker"
    if [[ -f "$main_marker" ]]; then
        touch -r "$main_marker" "$wt_marker"
    fi
}
copy_marker_mtime "build/.patches-applied"
copy_marker_mtime ".fonts.stamp"
# These two hold a hash that make compares at parse time, and a missing or
# differing one is rewritten `now`. .thirdparty-abi is a prerequisite of every
# object and .patches-applied-id of .patches-applied, so either one written fresh
# rebuilds the whole tree. Copy content and mtime together: when this tree's
# headers and patch records match the main tree's, make finds the same hash and
# leaves them alone; when they differ, make rewrites them and rebuilds, as it must.
for stamp in build/.thirdparty-abi build/.patches-applied-id; do
    if [[ -f "$MAIN_TREE/$stamp" ]]; then
        clone_file "$MAIN_TREE/$stamp" "$WORKTREE_PATH/$stamp"
    fi
done
# .build-target names the target and compiler the objects in build/ came from,
# and make runs `make clean` when it does not match the toolchain it is about to
# use. That clean deletes every cloned object, and runs the clean
# recipe of lib/wpa_supplicant, a checkout this tree shares with the main tree.
# The objects came from the main tree, so its marker is the true one. With no
# marker there, write none: make records the current toolchain without cleaning.
if [[ -f "$MAIN_TREE/build/.build-target" ]]; then
    cp "$MAIN_TREE/build/.build-target" "$WORKTREE_PATH/build/.build-target"
fi
echo -e "${GREEN}✓ Build markers created${RESET}"

# Step 9c: Seed runtime config from the main tree
#
# config/settings.json is gitignored, so a fresh worktree has none and the app
# boots straight into the first-run wizard — every ctl navigate/click then lands
# on a screen that isn't there. Copy (never symlink) the main tree's settings so
# the worktree starts on the home panel: a symlink would let a worktree run
# mutate the main tree's config, and worktrees exist to be disposable.
echo -e "${CYAN}Seeding runtime config...${RESET}"
for cfg in settings.json printer_database.json; do
    MAIN_CFG="$MAIN_TREE/config/$cfg"
    WORKTREE_CFG="$WORKTREE_PATH/config/$cfg"
    if [[ ! -f "$MAIN_CFG" ]]; then
        echo -e "  $cfg: ${YELLOW}not in main tree (skipping)${RESET}"
    elif [[ -e "$WORKTREE_CFG" ]]; then
        echo -e "  $cfg: ${GREEN}already present${RESET}"
    else
        mkdir -p "$WORKTREE_PATH/config"
        cp "$MAIN_CFG" "$WORKTREE_CFG"
        echo -e "  $cfg: ${GREEN}copied from main tree${RESET}"
    fi
done

# Step 9b: Configure ccache for cross-worktree reuse
#
# Worktrees sit at different absolute paths, so ccache shares nothing between
# them without base_dir and hash_dir=false; scripts/ccache-shared-config.sh
# says why and writes both. With them, the "rebuild everything" make does after
# a fresh checkout becomes cache hits instead of real compiles.
CCACHE_BIN="$(command -v ccache 2>/dev/null || true)"
if [[ -n "$CCACHE_BIN" ]]; then
    echo -e "${CYAN}Configuring ccache for cross-worktree reuse...${RESET}"

    # Longest common ancestor of the main tree and this worktree — covers both
    # the default .worktrees/<name> layout and out-of-tree paths like /tmp/foo.
    common_ancestor() {
        local p1="$1" p2="$2"
        while [[ "$p1" != "$p2" ]]; do
            if [[ ${#p1} -gt ${#p2} ]]; then p1="$(dirname "$p1")"; else p2="$(dirname "$p2")"; fi
        done
        echo "$p1"
    }
    BUILD_BASEDIR="$(common_ancestor "$MAIN_TREE" "$WORKTREE_PATH")"

    # Persist the shared-cache settings so later manual `make` runs in the
    # worktree hit the shared cache too, not just this script's initial build.
    # $HOME is the broad prefix covering every in-home worktree; a main tree
    # outside it gets the common ancestor instead.
    SHARED_PREFIX="$HOME"
    case "$MAIN_TREE/" in "$HOME"/*) ;; *) SHARED_PREFIX="$BUILD_BASEDIR" ;; esac
    "$SCRIPT_DIR/ccache-shared-config.sh" apply "$SHARED_PREFIX" 25G \
        || echo -e "  ${YELLOW}could not apply the shared ccache settings${RESET}"

    # WITHOUT THIS, ccache CACHES NOTHING. Every native build compiles with
    # -include include/lvgl_pch.h, and ccache refuses to cache any compilation using a
    # precompiled header unless sloppiness allows it. Measured before/after on
    # a single -include compile: "Uncacheable calls: 1/1 (100%)" -> "Cacheable
    # calls: 1/1 (100%)", with the repeat compile hitting. base_dir and hash_dir
    # were set here for a long time while the cache stayed empty for this reason.
    #
    # BOTH flags are required — pch_defines alone still measured 0% cacheable.
    #
    # The cost of time_macros is that ccache stops hashing __DATE__/__TIME__.
    # Exactly one site uses them: ui_settings_about.cpp reads __DATE__ + 7 for
    # the About screen's copyright year, so across a New Year that screen can
    # show the previous year until the file is next recompiled. Cosmetic, and
    # the only such site in src/, include/, lib/helix-xml/ or the build flags.
    CUR_SLOPPY="$(ccache --get-config sloppiness 2>/dev/null || true)"
    if [[ "$CUR_SLOPPY" != *pch_defines* || "$CUR_SLOPPY" != *time_macros* ]]; then
        ccache --set-config sloppiness=pch_defines,time_macros 2>/dev/null \
            && echo -e "  sloppiness: ${GREEN}pch_defines,time_macros (forced-include builds are now cacheable)${RESET}"
    else
        echo -e "  sloppiness: ${GREEN}already allows forced-include caching ($CUR_SLOPPY)${RESET}"
    fi

    # Export for this script's own build below. base_dir must be a prefix of the
    # worktree path; use the precise common ancestor in case the worktree lives
    # outside $HOME (e.g. /tmp/foo), which the global $HOME base_dir wouldn't cover.
    export CCACHE_BASEDIR="$BUILD_BASEDIR"
    export CCACHE_NOHASHDIR=1
    export CCACHE_SLOPPINESS=pch_defines,time_macros
    echo -e "  this build: ${GREEN}CCACHE_BASEDIR=$BUILD_BASEDIR CCACHE_NOHASHDIR=1${RESET}"
    echo -e "              ${GREEN}CCACHE_SLOPPINESS=pch_defines,time_macros${RESET}"
else
    # Loud on purpose. The mtime sync keeps an UNCHANGED worktree fast on its
    # own, which makes a missing ccache easy to not notice — right up until the
    # first build that genuinely has to recompile, which then costs minutes
    # instead of seconds. The old one-line yellow note got lost in the setup
    # output and the build-system doc even credited ccache for a speedup it was
    # not delivering, because it was never installed here.
    echo ""
    echo -e "${RED}${BOLD}================================================================${RESET}"
    echo -e "${RED}${BOLD}  ccache is NOT installed — recompiles will be SLOW${RESET}"
    echo -e "${RED}${BOLD}================================================================${RESET}"
    echo -e "${YELLOW}A clean worktree still builds fast (timestamps are aligned above)."
    echo -e "But any build that has to recompile — you edit lv_conf.h, or another"
    echo -e "tree rebuilds libhv and re-invalidates every object — pays full"
    echo -e "price with no cache to fall back on: ~400s instead of ~10s.${RESET}"
    echo ""
    case "$(uname -s)" in
        Darwin) echo -e "  Install:  ${CYAN}${BOLD}brew install ccache${RESET}" ;;
        Linux)
            echo -e "  Install:  ${CYAN}${BOLD}sudo apt install ccache${RESET}"
            echo -e "            ${CYAN}sudo dnf install ccache${RESET}  /  ${CYAN}sudo pacman -S ccache${RESET}"
            ;;
        *) echo -e "  Install ccache with your platform's package manager." ;;
    esac
    echo -e "  Then re-run: ${CYAN}${BOLD}$0 --setup-only ${BRANCH:-<branch>}${RESET}"
    echo -e "  (ccache is optional — the worktree works fine without it.)"
    echo ""
fi

# Step 9d: Make the private submodules carry THIS branch's patches
#
# patches/ is per-branch, and a private checkout is what lets two branches hold
# different patch sets at once. The copy above arrives carrying the main tree's
# patches, so it is already correct whenever the two trees agree on patches/ —
# and reapplying anyway is not free: build/.patches-applied is a prerequisite of
# every object, so re-stamping it turns a warm worktree
# cold. Reapply exactly when the copy cannot be trusted to describe this branch.
cd "$WORKTREE_PATH"
if [[ "$PRIVATE_SUBMODULES_NEED_PATCHES" != "true" ]] \
   && ! diff -rq "$MAIN_TREE/patches" "$WORKTREE_PATH/patches" >/dev/null 2>&1; then
    PRIVATE_SUBMODULES_NEED_PATCHES=true
    echo -e "${YELLOW}patches/ differs from the main tree's${RESET}"
fi
# Matching patches/ proves only that the main tree SHOULD carry them. Its own
# checkout can be pristine (never built, or reset since), and a copy of it then
# compiles as an unpatched submodule. The marker table greps for each patch's
# effect, so it answers what the copy actually holds, without a build.
if [[ "$PRIVATE_SUBMODULES_NEED_PATCHES" != "true" && -f scripts/check_patch_markers.py ]] \
   && ! python3 scripts/check_patch_markers.py --mk mk/patches.mk --tsv mk/patch-markers.tsv \
        --patch-dir patches --lvgl lib/lvgl --libhv lib/libhv --lua lib/lua >/dev/null 2>&1; then
    PRIVATE_SUBMODULES_NEED_PATCHES=true
    echo -e "${YELLOW}the private submodules copied from the main tree are missing patches${RESET}"
fi
# Homebrew installs GNU make as gmake; Apple's /usr/bin/make is 3.81 and
# the Makefile hard-errors below 4.2. On Linux plain `make` stays: there it
# may be the jobpool shim, which `gmake` would bypass.
if [[ "$(uname -s)" == Darwin ]] && command -v gmake >/dev/null 2>&1; then
    MAKE_BIN="gmake"
else
    MAKE_BIN="make"
fi
if [[ "$PRIVATE_SUBMODULES_NEED_PATCHES" == "true" ]]; then
    echo -e "${CYAN}Applying this branch's patches to the private submodules...${RESET}"
    unapply_main_tree_patches
    if "$MAKE_BIN" reapply-patches; then
        echo -e "${GREEN}✓ Patches match this branch${RESET}"
    else
        echo -e "${RED}✗ make reapply-patches failed — this worktree's submodules do not match patches/${RESET}"
        exit 1
    fi
else
    echo -e "${GREEN}✓ Patches match the main tree's — private checkouts already carry them${RESET}"
fi

check_submodule_pins

# Step 10: Build (optional)
if [[ "$NO_BUILD" == "false" ]]; then
    echo ""
    echo -e "${BOLD}${CYAN}Running initial build...${RESET}"
    cd "$WORKTREE_PATH"
    if "$MAKE_BIN" -j; then
        echo ""
        echo -e "${GREEN}${BOLD}✓ Build successful!${RESET}"
    else
        echo ""
        echo -e "${RED}${BOLD}✗ Build failed${RESET}"
        exit 1
    fi
fi

echo ""
echo -e "${GREEN}${BOLD}✓ Worktree setup complete!${RESET}"
echo ""
if [[ -n "$CREATED_BASE" ]]; then
    echo -e "Branched from ${BOLD}$CREATED_BASE${RESET} (${CYAN}$CREATED_BASE_SHA${RESET})"
    if [[ "$EXCLUDED_COMMITS" != "0" ]]; then
        echo -e "${YELLOW}${BOLD}  $EXCLUDED_COMMITS commit(s) on local HEAD are NOT in this branch.${RESET}"
        echo -e "${YELLOW}  To build on them instead: remove this worktree and re-run with --base HEAD${RESET}"
    fi
    echo ""
fi
echo -e "To work in this worktree:"
echo -e "  ${CYAN}cd $WORKTREE_PATH${RESET}"
echo ""
echo -e "Git status should be clean. To verify:"
echo -e "  ${CYAN}cd $WORKTREE_PATH && git status${RESET}"
echo ""
# Running the app from a worktree collides with the main tree on two fixed
# per-user paths: the ctl socket and the config-dir flock. Hand over both
# overrides so parallel sessions don't drive each other's instance.
WT_NAME="$(basename "$WORKTREE_PATH")"
echo -e "${BOLD}To run and drive the app from this worktree${RESET} (both are required —"
echo -e "a bare ${CYAN}helix-screen ctl${RESET} drives whichever instance started first):"
echo -e "  ${CYAN}export HELIX_SOCK=/tmp/helix-${WT_NAME}.sock${RESET}"
echo -e "  ${CYAN}export HELIX_CONFIG_DIR=/tmp/helix-config-${WT_NAME}${RESET}"
echo -e "  ${CYAN}mkdir -p \"\$HELIX_CONFIG_DIR\"${RESET}  # required — the app aborts if it is missing"
echo -e "  ${CYAN}make${RESET}  # builds the app; setup builds nothing unless given --build"
echo -e "  ${CYAN}./build/bin/helix-screen --test -vv --remote-socket \"\$HELIX_SOCK\" &${RESET}"
echo -e "  ${CYAN}./build/bin/helix-screen ctl -s \"\$HELIX_SOCK\" navigate settings${RESET}"
echo -e "See ${CYAN}docs/devel/HELIXCTL.md${RESET} § \"Running a fully isolated second instance\"."
echo ""
echo -e "${YELLOW}Note: lib/lvgl, lib/libhv, lib/lua and lib/helix-xml are private to this worktree —"
echo -e "patches applied here reach no other tree. The remaining lib/ submodules are"
echo -e "symlinked from the main tree; un-symlink one before modifying it.${RESET}"
