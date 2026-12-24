#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# Tests for release packaging — deploy asset excludes, clean-assets function
# Split from test_release_packaging.bats for parallel execution.

load helpers

@test "DEPLOY_TAR_EXCLUDES matches DEPLOY_ASSET_EXCLUDES patterns" {
    local db rsync_excludes tar_excludes
    db=$(make_db)
    rsync_excludes=$(grep -m1 '^DEPLOY_ASSET_EXCLUDES' <<<"$db")
    tar_excludes=$(grep -m1 '^DEPLOY_TAR_EXCLUDES' <<<"$db")

    # Both should exclude .c font files
    contains "assets/fonts/*.c" "$rsync_excludes"
    contains "assets/fonts/*.c" "$tar_excludes"

    # Both should exclude .icns
    contains "*.icns" "$rsync_excludes"
    [[ "$tar_excludes" == *"*.icns"* ]]
}
