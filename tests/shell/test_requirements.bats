#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for check_requirements(), check_disk_space(), detect_init_system(),
# and install_runtime_deps() in scripts/lib/installer/requirements.sh

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

setup() {
    load helpers

    # Override the no-op log stubs so we can assert on output
    log_error()   { echo "ERROR: $*"; }
    log_warn()    { echo "WARN: $*"; }
    log_info()    { echo "INFO: $*"; }
    log_success() { echo "OK: $*"; }
    export -f log_error log_warn log_info log_success

    # common.sh provides _has_python(), which check_requirements() calls.
    # Must be sourced BEFORE requirements.sh or the call hits an undefined fn.
    # host_profile.sh rides along in the bundle's module order (common.sh,
    # then host_profile.sh) and defaults the HOST_* globals the chroot-aware
    # verify_binary_deps branch reads.
    unset _HELIX_COMMON_SOURCED _HELIX_HOST_PROFILE_SOURCED
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/host_profile.sh"

    # requirements.sh references _has_no_new_privs (defined in service.sh).
    _has_no_new_privs() { return 1; }
    export -f _has_no_new_privs

    # Reset source guard so we can re-source per test
    unset _HELIX_REQUIREMENTS_SOURCED _HELIX_RELEASE_SOURCED _REAL_CURL
    . "$WORKTREE_ROOT/scripts/lib/installer/release.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/requirements.sh"

    export INSTALL_DIR="$BATS_TEST_TMPDIR/opt/helixscreen"
    export SUDO=""
    export INIT_SYSTEM=""
}

# Helper: create a restricted PATH with only the named commands available.
# This is the cleanest way to hide real commands from check_requirements(),
# which relies on `command -v`.
make_restricted_path() {
    local bin="$BATS_TEST_TMPDIR/restricted_bin"
    mkdir -p "$bin"
    for cmd in "$@"; do
        local real
        real="$(command -v "$cmd" 2>/dev/null)" || continue
        ln -sf "$real" "$bin/$cmd"
    done
    echo "$bin"
}

# Helper: run check_requirements in a subshell with a restricted PATH.
# log_* functions are redefined to produce visible output since helpers.bash
# stubs them as no-ops.
run_check_requirements_with_path() {
    local restricted_path="$1"
    run bash -c "
        log_error()   { echo \"ERROR: \$*\"; }
        log_info()    { echo \"INFO: \$*\"; }
        log_success() { echo \"OK: \$*\"; }
        export -f log_error log_info log_success
        export PATH='$restricted_path'
        unset _HELIX_COMMON_SOURCED _HELIX_REQUIREMENTS_SOURCED _HELIX_RELEASE_SOURCED _PY_BIN _PY_PROBED _REAL_CURL
        . '$WORKTREE_ROOT/scripts/lib/installer/common.sh'
        . '$WORKTREE_ROOT/scripts/lib/installer/host_profile.sh'
        _has_no_new_privs() { return 1; }
        . '$WORKTREE_ROOT/scripts/lib/installer/release.sh'
        . '$WORKTREE_ROOT/scripts/lib/installer/requirements.sh'
        check_requirements
    "
}

@test "check_requirements passes with a fetcher, tar, gunzip and a way to unzip, and names what is missing" {
    command -v python3 >/dev/null 2>&1 || skip "python3 not available"
    local name tools curl want missing rbin w
    while IFS='|' read -r name tools curl want missing; do
        rm -rf "$BATS_TEST_TMPDIR/restricted_bin"
        rbin=$(make_restricted_path $tools)
        case $curl in
            libhv) printf '#!/bin/sh\necho "curl version 1.0.0"\nexit 0\n' > "$rbin/curl" ;;
            wget) printf '#!/bin/sh\nexit 0\n' > "$rbin/wget" ;;
        esac
        [ -z "$curl" ] || chmod +x "$rbin"/curl "$rbin"/wget 2>/dev/null || true
        run_check_requirements_with_path "$rbin"
        if [ "$want" = pass ]; then
            [ "$status" -eq 0 ] && [[ "$output" == *"All required commands available"* ]] ||
                { echo "row: $name: $output"; return 1; }
        else
            [ "$status" -ne 0 ] || { echo "row: $name: passed"; return 1; }
            for w in $missing; do
                contains "${w//_/ }" "$output" || { echo "row: $name: does not name $w: $output"; return 1; }
            done
        fi
        if [ "$name" = "python stands in for unzip" ]; then
            [[ "$output" != *"unzip"* ]] || { echo "row: $name: $output"; return 1; }
        fi
    done <<'ROWS'
all present|curl tar gunzip unzip||pass|
no curl or wget|tar gunzip unzip||fail|curl,_wget,_or_python3
libhv-style curl|tar gunzip unzip|libhv|fail|curl,_wget,_or_python3
wget only|tar gunzip unzip|wget|pass|
python only|tar gunzip python3||pass|
python stands in for unzip|curl tar gunzip python3||pass|
no tar|curl gunzip||fail|tar
no gunzip|curl tar||fail|gunzip
no unzip, python or apt|curl tar gunzip||fail|unzip
nothing|||fail|curl,_wget,_or_python3 tar gunzip
ROWS
}

# check_requirements

# python3 download/extraction fallback

# check_disk_space

# A 100 MB or 10 MB free filesystem as GNU and BusyBox df print it; BusyBox
# wraps a long device name onto its own line unless asked for -P.
@test "check_disk_space reads df's available column and refuses a full disk" {
    mkdir -p "$BATS_TEST_TMPDIR/opt"
    local name platform dir avail want
    mock_command_script "df" '
free=$(cat "$BATS_TEST_TMPDIR/free")
[ "$free" != fail ] || exit 1
case "$1" in
  -kP|-P) echo "Filesystem 1024-blocks Used Available Capacity Mounted on"
          echo "/dev/disk/by-partlabel/userdata 1048576 945152 $free 90% /" ;;
  *) echo "Filesystem 1K-blocks Used Available Use% Mounted on"
     echo "/dev/disk/by-partlabel/userdata"
     echo "                       1048576    945152    $free  90% /" ;;
esac
'
    export BATS_TEST_TMPDIR
    while IFS='|' read -r name platform dir avail want; do
        echo "$avail" > "$BATS_TEST_TMPDIR/free"
        export INSTALL_DIR="$BATS_TEST_TMPDIR/$dir"
        [ -n "$dir" ] || unset INSTALL_DIR
        run check_disk_space "$platform"
        case $want in
            refuse) [ "$status" -ne 0 ] && [[ "$output" == *"Insufficient disk space"* ]] ;;
            pass) [ "$status" -eq 0 ] ;;
            *) [ "$status" -eq 0 ] && [[ "$output" == *"$want"* ]] ;;
        esac || { echo "row: $name: status $status: $output"; return 1; }
    done <<'ROWS'
enough|pi|opt/helixscreen|102400|100MB available
too little|pi|opt/helixscreen|10240|refuse
BusyBox host enough|k2|opt/helixscreen|102400|100MB available
BusyBox host too little|ad5m|opt/helixscreen|10240|refuse
deep missing path|pi|a/b/c/d/helixscreen|204800|200MB available
INSTALL_DIR unset|pi||204800|pass
df fails|pi|opt/helixscreen|fail|pass
ROWS
}

# The install path does not exist and its ancestors stop at "/"
#
# A stock AD5X installs to /srv/helixscreen and /srv is not on the read-only
# squashfs "/", so the dirname walk pins "/" as the df target. df "/" measures
# that 12.5M squashfs -- effectively full -- while the bytes actually land on
# the writable data partition (4.7G free on the same box). The check must
# measure the data mount, never "/".

@test "check_disk_space: install path under a missing top-level dir measures the data mount, not /" {
    # No ancestor of INSTALL_DIR exists: the walk runs out at "/".
    export INSTALL_DIR="/no-such-mount-point/helixscreen"
    local data="$BATS_TEST_TMPDIR/usr/data"
    mkdir -p "$data"
    export HELIX_DATA_MOUNT_CANDIDATES="$data"
    # The service definition lands somewhere writable, so the service-dest
    # check that follows passes and only the disk-space verdict is under test.
    mkdir -p "$BATS_TEST_TMPDIR/init.d"
    export INIT_SCRIPT_DEST="$BATS_TEST_TMPDIR/init.d/S99helixscreen"

    # df answers "full" for "/" and roomy for everything else: if the check
    # df'd "/", it would refuse; measuring the data mount passes.
    mock_command_script "df" '
case "$*" in
  */) echo "/dev/mmcblk0p5 12800 12800 0 100% /" ;;
  *)  echo "/dev/mmcblk0p7 4831838 0 4831838 0% $*" ;;
esac
'

    run check_disk_space "ad5x"
    [ "$status" -eq 0 ] || fail "$output"
    contains "${data}" "$output"      # measured the data mount
    [[ "$output" != *"Insufficient"* ]]
}

@test "check_disk_space: insufficient space on the data mount still refuses" {
    export INSTALL_DIR="/no-such-mount-point/helixscreen"
    local data="$BATS_TEST_TMPDIR/usr/data"
    mkdir -p "$data"
    export HELIX_DATA_MOUNT_CANDIDATES="$data"

    mock_command_script "df" '
echo "/dev/mmcblk0p7 4831838 4816000 10240 99% $2"
'

    run check_disk_space "ad5x"
    [ "$status" -ne 0 ]
    contains "Insufficient disk space" "$output"
    [[ "$output" == *"${data}"* ]]      # names the partition that is full
}

@test "check_disk_space: with no data mount either, falls back to a real-write probe" {
    export INSTALL_DIR="/no-such-mount-point/helixscreen"
    export HELIX_DATA_MOUNT_CANDIDATES="/no/such/data/mount"

    # Record what the probe targeted instead of writing anything.
    dd() {
        for arg in "$@"; do
            case "$arg" in of=*) echo "${arg#of=}" > "$BATS_TEST_TMPDIR/probe-target" ;; esac
        done
        return 0
    }
    export -f dd

    run check_disk_space "ad5x"
    [ "$status" -eq 0 ]
    # The deepest existing ancestor is "/" -- the probe must go there, not
    # trust a df number for it.
    grep -q "^/\.helixscreen-space-probe\." "$BATS_TEST_TMPDIR/probe-target" \
        || fail "probe targeted $(cat "$BATS_TEST_TMPDIR/probe-target")"
}

@test "check_disk_space: the real-write probe refusal is fatal when / is unwritable" {
    export INSTALL_DIR="/no-such-mount-point/helixscreen"
    export HELIX_DATA_MOUNT_CANDIDATES="/no/such/data/mount"
    dd() { return 1; }
    export -f dd

    run check_disk_space "ad5x"
    [ "$status" -ne 0 ]
    [[ "$output" == *"Cannot write"* ]]
}

# detect_init_system

@test "detect_init_system: detects systemd when both indicators present" {
    mock_command "systemctl" ""
    if [ ! -d /run/systemd/system ]; then
        skip "Requires /run/systemd/system (Linux with systemd)"
    fi

    detect_init_system
    [ "$INIT_SYSTEM" = "systemd" ]
}

# install_runtime_deps

@test "install_runtime_deps does nothing on ad5m and k1" {
    local p
    for p in ad5m k1; do
        run install_runtime_deps "$p"
        [ "$status" -eq 0 ] && [[ "$output" != *"Checking runtime dependencies"* ]] ||
            { echo "row: $p: $output"; return 1; }
    done
}

@test "install_runtime_deps: checks deps for pi platform" {
    # Mock dpkg-query to report all packages as installed
    mock_command_script "dpkg-query" 'echo "install ok installed"'

    detect_then_install() { detect_missing_runtime_deps "$1" && install_runtime_deps "$1"; }
    run detect_then_install "pi"
    [ "$status" -eq 0 ]
    contains "Checking runtime dependencies" "$output"
    [[ "$output" == *"already installed"* ]]
}

@test "detect_missing_runtime_deps: a host without dpkg reports nothing missing and no apt advice" {
    # A PATH holding the basic tools and apt-get, but no dpkg-query (Arch Linux ARM).
    local bin="$BATS_TEST_TMPDIR/nodpkg" t
    mkdir -p "$bin"
    for t in sh grep sed awk cat tr date head; do
        ln -s "$(command -v "$t")" "$bin/$t"
    done
    printf '#!/bin/sh\necho "apt-get $*" >> "%s/apt.log"\n' "$BATS_TEST_TMPDIR" > "$bin/apt-get"
    chmod +x "$bin/apt-get"

    detect_then_install() {
        local saved=$PATH
        PATH=$bin
        detect_missing_runtime_deps "$1" && install_runtime_deps "$1"
        local rc=$?
        PATH=$saved
        return $rc
    }
    run detect_then_install "pi"
    [ "$status" -eq 0 ]
    lacks "apt-get install" "$output"
    lacks "Missing runtime libraries" "$output"
    [ ! -e "$BATS_TEST_TMPDIR/apt.log" ]
}

# verify_binary_deps

# Helper: set up a fake binary and mock ldd for verify_binary_deps tests
setup_verify_binary() {
    mkdir -p "$INSTALL_DIR/bin"
    printf '#!/bin/sh\nexit 0\n' > "$INSTALL_DIR/bin/helix-screen"
    chmod +x "$INSTALL_DIR/bin/helix-screen"
}

@test "verify_binary_deps: succeeds when all libs found" {
    setup_verify_binary
    mock_command_script "ldd" '
echo "	linux-vdso.so.1 (0x7fff12345000)"
echo "	libdrm.so.2 => /usr/lib/aarch64-linux-gnu/libdrm.so.2 (0x7f1234000000)"
echo "	libc.so.6 => /lib/aarch64-linux-gnu/libc.so.6 (0x7f1230000000)"
'

    run verify_binary_deps "pi"
    [ "$status" -eq 0 ]
    [[ "$output" == *"All shared library dependencies satisfied"* ]]
}

@test "verify_binary_deps: detects missing libssl.so.1.1 and installs compat" {
    setup_verify_binary

    # First ldd call: libssl missing. Second call (after install): all good.
    local call_count_file="$BATS_TEST_TMPDIR/ldd_calls"
    echo "0" > "$call_count_file"

    mock_command_script "ldd" "
count=\$(cat '$call_count_file')
count=\$((count + 1))
echo \$count > '$call_count_file'
if [ \$count -eq 1 ]; then
    echo '	libssl.so.1.1 => not found'
    echo '	libc.so.6 => /lib/aarch64-linux-gnu/libc.so.6 (0x7f1230000000)'
else
    echo '	libssl.so.1.1 => /usr/lib/aarch64-linux-gnu/libssl.so.1.1 (0x7f1234000000)'
    echo '	libc.so.6 => /lib/aarch64-linux-gnu/libc.so.6 (0x7f1230000000)'
fi
"

    # apt-cache says libssl1.1 is available
    mock_command_script "apt-cache" 'echo "Package: libssl1.1"'
    # apt-get install succeeds
    mock_command "apt-get" ""

    run verify_binary_deps "pi"
    [ "$status" -eq 0 ]
    contains "libssl.so.1.1 not found" "$output"
    contains "Installing libssl1.1" "$output"
    [[ "$output" == *"resolved"* ]]
}

@test "verify_binary_deps: a missing library stops the install on pi and only warns elsewhere" {
    setup_verify_binary
    mock_command_fail "apt-cache"
    local name platform lib want texts t
    while IFS='|' read -r name platform lib want texts; do
        mock_command_script "ldd" "echo '	$lib => not found'"
        run verify_binary_deps "$platform"
        [ "$([ "$status" -eq 0 ] && echo warn || echo stop)" = "$want" ] || { echo "row: $name: $output"; return 1; }
        while [ -n "$texts" ]; do
            t="${texts%%;*}"
            contains "$t" "$output" || { echo "row: $name: no '$t' in $output"; return 1; }
            [ "$t" != "$texts" ] || break
            texts="${texts#*;}"
        done
    done <<'ROWS'
libssl1.1 unavailable|pi|libssl.so.1.1|stop|libssl1.1 package not available;OpenSSL 3
other library|pi|libfoo.so.42|stop|Missing shared libraries;libfoo.so.42;Could not resolve
other platform|ad5m|libfoo.so.1|warn|Missing shared libraries;may not start correctly
ROWS
}

# verify_binary_deps outside a mod chroot
#
# On a Forge-X AD5X the installer runs on the host rootfs while the binary is
# built for the mod's chroot (a different Buildroot/glibc). Host-side ldd
# resolves against the host's libc and reports the chroot's libraries as
# "not found" -- false errors for a binary that runs fine where the mod runs
# it. Outside such a chroot the check must verify against the chroot and only
# ever WARN, never fail (audit item 8).

# Sandbox a Forge-X host: chroot tree at $CHROOT, install root under a
# usr/data-shaped sandbox path, and the host->chroot bind map pointed at the
# sandbox (production default: /usr/data=/opt).
setup_mod_chroot_host() {
    SANDBOX="$BATS_TEST_TMPDIR/host"
    CHROOT="$SANDBOX/usr/data/.mod/.forge-x"
    INSTALL_DIR="$SANDBOX/usr/data/config/mod/.bin/helixscreen"
    HOST_CHROOT_STATE="outside:$CHROOT"
    export HELIX_CHROOT_BINDS="$SANDBOX/usr/data=/opt"
    # The mod binds its data partition at /opt inside the chroot, so the
    # host's <sandbox>/usr/data/... install root is /opt/... in there.
    mkdir -p "$CHROOT/opt/config/mod/.bin/helixscreen/bin"
    printf '\x7fELF-mips-fake\n' > "$CHROOT/opt/config/mod/.bin/helixscreen/bin/helix-screen"
    setup_verify_binary
}

# chroot(1) stand-in: records the chroot dir and in-chroot path to a file
# (its stdout is swallowed by the $(...) capture in the implementation), then
# answers like a chroot-side ldd would. The answer rides in a global: a local
# of this helper dies when it returns, and the mock's closure over it would
# answer every call with an empty line.
mock_chroot_ldd() {
    _MOCK_CHROOT_LDD_ANSWER="$1"
    export _MOCK_CHROOT_LDD_ANSWER
    : > "$BATS_TEST_TMPDIR/chroot-calls"
    chroot() {
        echo "chroot $1 ldd $3" >> "$BATS_TEST_TMPDIR/chroot-calls"
        printf '%s\n' "$_MOCK_CHROOT_LDD_ANSWER"
    }
    export -f chroot
}

@test "verify_binary_deps: outside a mod chroot, verifies inside the chroot, not host-side" {
    setup_mod_chroot_host
    mock_chroot_ldd '	libc.so.0 => /lib/libc.so.0 (0x40000000)'

    # Host-side ldd reports the chroot's glibc as missing -- the false error
    # this branch exists to ignore.
    mock_command_script "ldd" '
echo "	libc.so.0 => not found"
'

    run verify_binary_deps "ad5x"
    [ "$status" -eq 0 ]
    # The chroot-side ldd ran, against the chroot's /opt spelling of the
    # host's /usr/data install root.
    grep -q "chroot $CHROOT ldd /opt/config/mod/.bin/helixscreen/bin/helix-screen" \
        "$BATS_TEST_TMPDIR/chroot-calls" \
        || fail "chroot-side ldd not invoked: $(cat "$BATS_TEST_TMPDIR/chroot-calls")"
    contains "verified inside the mod chroot" "$output"
    [[ "$output" != *"not found"* ]]
}

@test "verify_binary_deps: missing libs INSIDE the chroot warn but never fail" {
    setup_mod_chroot_host
    mock_chroot_ldd '	libc.so.0 => not found'

    run verify_binary_deps "ad5x"
    [ "$status" -eq 0 ]
    grep -q "chroot $CHROOT ldd" "$BATS_TEST_TMPDIR/chroot-calls" \
        || fail "chroot-side ldd not invoked"
    [[ "$output" == *"libc.so.0"* ]]
}

@test "verify_binary_deps: no in-chroot spelling of the binary leaves a WARN with the hint" {
    setup_mod_chroot_host
    # The chroot does not expose the install tree at either spelling.
    rm -rf "$CHROOT/opt"
    mock_chroot_ldd 'unreachable'

    # Host ldd's false "not found" must not surface; the WARN names the chroot.
    mock_command_script "ldd" 'echo "libstdc++.so.6 => not found"'

    run verify_binary_deps "ad5x"
    [ "$status" -eq 0 ]
    [ ! -s "$BATS_TEST_TMPDIR/chroot-calls" ]  # nothing to verify against
    lacks "libstdc++.so.6" "$output"     # host-side false error suppressed
    [[ "$output" == *"chroot"* ]]             # the hint names the chroot
}
