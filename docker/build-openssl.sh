#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# build-openssl - build the static OpenSSL every toolchain image links into HelixScreen.
#
#   Usage: build-openssl <openssl-target> <cross-prefix> <prefix> [configure args...]
#
#     <openssl-target>  a name from OpenSSL's Configurations/10-main.conf
#     <cross-prefix>    compiler prefix with its trailing dash, "" for a native build
#     <prefix>          where include/ and lib/ go: a path the image's compiler searches
#
# The compiler must be on PATH, as must `fetch` (fetch.sh). This is the only place the
# version, its checksum and the feature set are written: a security update is the two
# lines below, and every image rebuilds from them.
#
# The series is a long-term one, supported until April 2030
# (https://openssl-library.org/policies/releasestrat/).
#
# What HelixScreen needs is a TLS 1.0 to 1.3 client over TCP, PEM certificates read from
# one file, and nothing loaded from the printer's own disk:
#
#   - no-shared no-module no-dso no-engine, no-autoload-config: providers are compiled in
#     and no openssl.cnf is read, so the printer's own OpenSSL setup cannot change ours.
#   - no-legacy and the ciphers and digests after it: none is in a cipher suite a default
#     client offers. TLS keeps AES, ChaCha20-Poly1305, SHA-1, SHA-2 and MD5 (TLS 1.0/1.1).
#   - no-dsa no-ec2m no-gost no-sm2 no-ml-dsa no-slh-dsa: certificate key types no server we reach
#     uses. RSA, ECDSA and EdDSA stay, and so does the hybrid ML-KEM key exchange.
#   - no-dtls no-quic no-srtp no-ktls no-tfo: transports libhv does not speak.
#   - no-ocsp no-ct no-http no-cmp no-cms no-ts no-rfc3779 no-srp no-psk no-comp
#     no-nextprotoneg: protocols and certificate services nothing calls. ALPN is separate.
#   - no-async no-thread-pool no-multiblock no-ui-console no-ssl-trace: coroutine and worker
#     thread support, a bulk-send path for servers, password prompts and a debug printer.
#   - no-apps no-tests no-docs no-deprecated: only the current library API is built.
#
# Sections per function let the app's --gc-sections link drop what it never calls.

set -eu

version=3.5.10
sha256=809c73022dfbda5dc7c6c6908cb838d59cbbace61c02f4e6b5cbf0b3c456ca03

if [ $# -lt 3 ]; then
    echo "usage: build-openssl <openssl-target> <cross-prefix> <prefix> [configure args...]" >&2
    exit 2
fi

target=$1
cross=$2
prefix=$3
shift 3

name=openssl-$version
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"

fetch "https://github.com/openssl/openssl/releases/download/$name/$name.tar.gz"
echo "$sha256  $name.tar.gz" | sha256sum -c -
tar xzf "$name.tar.gz"
cd "$name"

[ -z "$cross" ] || set -- "--cross-compile-prefix=$cross" "$@"

# The Dockerfiles' own CC, AR and RANLIB would be prefixed a second time.
env -u CC -u CXX -u AR -u RANLIB ./Configure "$target" \
    "--prefix=$prefix" --libdir=lib --openssldir=/etc/ssl \
    -ffunction-sections -fdata-sections \
    no-shared no-module no-dso no-engine no-autoload-config \
    no-apps no-tests no-docs no-deprecated \
    no-legacy no-aria no-bf no-blake2 no-camellia no-cast no-des no-idea no-md4 no-mdc2 \
    no-ocb no-rc2 no-rc4 no-rmd160 no-scrypt no-seed no-siphash no-siv no-sm3 no-sm4 \
    no-whirlpool \
    no-dsa no-ec2m no-gost no-sm2 no-ml-dsa no-slh-dsa \
    no-dtls no-quic no-srtp no-ktls no-tfo \
    no-ocsp no-ct no-http no-cmp no-cms no-ts no-rfc3779 no-srp no-psk no-comp \
    no-nextprotoneg no-ssl-trace \
    no-async no-multiblock no-thread-pool no-ui-console \
    "$@"
make -j"$(nproc)" build_sw
make install_sw
