#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

# Pattern: echo with any of the color variables we define in common.sh
# Matches: echo "${CYAN}...", echo "$RED...", echo "${BOLD}${GREEN}..."
# Allows:  echo "" (no color), echo "plain text", printf '%b\n' "${CYAN}..."
ANSI_ECHO_PATTERN='echo[[:space:]].*\$\{?(RED|GREEN|YELLOW|CYAN|BOLD|NC)[}\"]'

@test "installer scripts print color variables with printf, never echo" {
    local hits
    hits=$(grep -nE "$ANSI_ECHO_PATTERN" "$WORKTREE_ROOT"/scripts/lib/installer/*.sh \
        "$WORKTREE_ROOT/scripts/install-dev.sh" || true)
    [ -z "$hits" ] || { printf "Use printf '%%b\\\\n' for ANSI escapes:\n%s\n" "$hits"; return 1; }
}
