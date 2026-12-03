# shellcheck shell=sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Helpers for scripts whose second half runs on a printer under whatever /bin/sh it has.
# Plain POSIX sh that BusyBox runs. A host script sources this file for shquote, and
# prints the file into the script it sends to the printer for the rest.
# scripts/plugin-state-snapshot.sh and scripts/lab-farm.sh both use it.
#
# The /proc readers look under HELIX_PROC_ROOT (default /proc), which a test points at a
# fixture tree.

# Single-quote a word for a remote shell.
shquote() {
    printf "'%s'" "$(printf '%s' "$1" | sed "s/'/'\\\\''/g")"
}

# The HelixScreen process: the /proc directory of the first process whose argv[0] is
# named helix-screen.
app_proc() {
    for f in "${HELIX_PROC_ROOT:-/proc}"/[0-9]*/cmdline; do
        [ -r "$f" ] || continue
        a0=$(tr '\000' '\n' < "$f" 2>/dev/null | awk 'NR == 1 { print; exit }')
        case "$a0" in */helix-screen|helix-screen) dirname "$f"; return 0 ;; esac
    done
    return 1
}

# The executable of the process at /proc directory $1: its exe link, else its argv[0].
app_exe() {
    readlink "$1/exe" 2>/dev/null ||
        tr '\000' '\n' < "$1/cmdline" 2>/dev/null | awk 'NR == 1 { print; exit }'
}

# The install dir an executable path $1 runs from: the parent of its bin/, or nothing.
install_dir_of() {
    case "$1" in /*/bin/helix-screen*) printf '%s\n' "${1%/bin/helix-screen*}" ;; esac
}

# The checksum command this box has: sha256sum, else md5sum (BusyBox may lack sha256).
pick_sum() {
    if command -v sha256sum >/dev/null 2>&1; then echo sha256sum; else echo md5sum; fi
}
