#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# ctng-prefetch - download crosstool-NG's source tarballs before `ct-ng build`.
#
#   Usage: ctng-prefetch [config]     (run in the ct-ng build directory, after
#                                       `ct-ng olddefconfig`; config defaults
#                                       to ./.config)
#
# crosstool-NG tries a package's mirrors in order, but a download whose SHA-512
# does not match aborts the whole build instead of moving on to the next
# mirror, so one bad response from the first mirror fails a release. This
# script fetches each tarball itself, checks it against the SHA-512 that
# crosstool-NG ships for that exact version, and tries the next mirror on any
# mismatch or failure. A file that never matches is never kept.
#
# Tarballs land in CT_LOCAL_TARBALLS_DIR, which crosstool-NG reads before it
# downloads anything (and does not re-verify, which is why the check is here).
# Versions come from the resolved .config, so a version bump in
# mips-ct-ng.config needs no change here. A package this script does not list,
# or one whose mirrors all fail, is left for crosstool-NG to fetch itself.

set -eu

config=${1:-.config}
ct_lib_dir=${CT_LIB_DIR:-$(dirname "$(command -v ct-ng)")/../share/crosstool-ng}

# Reads KEY="value" from the resolved config, with ${HOME} expanded.
config_value() {
    sed -n "s/^$1=\"\{0,1\}\([^\"]*\)\"\{0,1\}\$/\1/p" "$config" | sed "s|\${HOME}|$HOME|g"
}

tarballs_dir=$(config_value CT_LOCAL_TARBALLS_DIR)
if [ -z "$tarballs_dir" ]; then
    echo "ctng-prefetch: CT_LOCAL_TARBALLS_DIR is unset in $config; nothing to do" >&2
    exit 0
fi
mkdir -p "$tarballs_dir"

failed=0

# prefetch <package> <version> <extension> <mirror-dir>...
prefetch() {
    pkg=$1 version=$2 ext=$3
    shift 3
    file="$pkg-$version$ext"
    chksum="$ct_lib_dir/packages/$pkg/$version/chksum"
    dest="$tarballs_dir/$file"

    expected=$(awk -v f="$file" '$1 == "sha512" && $2 == f { print $3 }' "$chksum" 2>/dev/null || true)
    if [ -z "$expected" ]; then
        echo "!!! ctng-prefetch: no sha512 for $file in $chksum; leaving it to crosstool-NG" >&2
        failed=1
        return 0
    fi

    if [ -f "$dest" ] && [ "$(sha512sum "$dest" | cut -d' ' -f1)" = "$expected" ]; then
        echo "==> ctng-prefetch: $file already present and verified"
        return 0
    fi

    for dir in "$@"; do
        url="$dir/$file"
        if fetch "$url" "$dest.part"; then
            actual=$(sha512sum "$dest.part" | cut -d' ' -f1)
            if [ "$actual" = "$expected" ]; then
                mv "$dest.part" "$dest"
                echo "==> ctng-prefetch: $file verified (sha512) from $url"
                return 0
            fi
            echo "!!! ctng-prefetch: bad sha512 for $file from $url: got $actual" >&2
        fi
        rm -f "$dest.part"
    done

    echo "!!! ctng-prefetch: no mirror served a verified $file; leaving it to crosstool-NG" >&2
    failed=1
}

# Each package is fetched only when the resolved config selects it. The
# extension is one of crosstool-NG's archive_formats for the package that every
# listed mirror carries; crosstool-NG accepts any of them from the tarballs
# directory.
v=$(config_value CT_GMP_VERSION)
[ -z "$v" ] || prefetch gmp "$v" .tar.xz "https://ftpmirror.gnu.org/gnu/gmp" "https://ftp.gnu.org/gnu/gmp" https://gmplib.org/download/gmp https://sources.buildroot.net/gmp
v=$(config_value CT_MPFR_VERSION)
[ -z "$v" ] || prefetch mpfr "$v" .tar.xz "https://ftpmirror.gnu.org/gnu/mpfr" "https://ftp.gnu.org/gnu/mpfr" "https://www.mpfr.org/mpfr-$v"
v=$(config_value CT_MPC_VERSION)
[ -z "$v" ] || prefetch mpc "$v" .tar.gz "https://ftpmirror.gnu.org/gnu/mpc" "https://ftp.gnu.org/gnu/mpc" https://www.multiprecision.org/downloads https://sources.buildroot.net/mpc
v=$(config_value CT_ISL_VERSION)
[ -z "$v" ] || prefetch isl "$v" .tar.xz https://libisl.sourceforge.io https://sources.buildroot.net/isl
v=$(config_value CT_BINUTILS_VERSION)
[ -z "$v" ] || prefetch binutils "$v" .tar.xz "https://ftpmirror.gnu.org/gnu/binutils" "https://ftp.gnu.org/gnu/binutils" https://sourceware.org/pub/binutils/releases https://sources.buildroot.net/binutils
v=$(config_value CT_GCC_VERSION)
[ -z "$v" ] || prefetch gcc "$v" .tar.xz "https://ftpmirror.gnu.org/gnu/gcc/gcc-$v" "https://ftp.gnu.org/gnu/gcc/gcc-$v" "https://sourceware.org/pub/gcc/releases/gcc-$v" https://sources.buildroot.net/gcc
v=$(config_value CT_LINUX_VERSION)
[ -z "$v" ] || prefetch linux "$v" .tar.xz "https://cdn.kernel.org/pub/linux/kernel/v${v%%.*}.x" "https://www.kernel.org/pub/linux/kernel/v${v%%.*}.x"
v=$(config_value CT_MUSL_VERSION)
[ -z "$v" ] || prefetch musl "$v" .tar.gz https://musl.libc.org/releases https://sources.buildroot.net/musl
v=$(config_value CT_ZLIB_VERSION)
[ -z "$v" ] || prefetch zlib "$v" .tar.gz "https://github.com/madler/zlib/releases/download/v$v" https://www.zlib.net/fossils
v=$(config_value CT_ZSTD_VERSION)
[ -z "$v" ] || prefetch zstd "$v" .tar.gz "https://github.com/facebook/zstd/releases/download/v$v" https://sources.buildroot.net/zstd

if [ "$failed" -ne 0 ]; then
    echo "ctng-prefetch: some tarballs were not prefetched; crosstool-NG will try its own mirrors for them" >&2
fi
exit 0
