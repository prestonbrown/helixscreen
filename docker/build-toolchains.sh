#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# HelixScreen - Build Cross-Compilation Toolchain Docker Images
#
# Usage: ./docker/build-toolchains.sh [pi|armv7|all]   (ad5m and cc1 spell armv7)

set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
cd "$SCRIPT_DIR"

# Colors for output
RED='\033[0;31m'
GREEN='\033[0;32m'
CYAN='\033[0;36m'
YELLOW='\033[1;33m'
BOLD='\033[1m'
RESET='\033[0m'

build_pi() {
    echo -e "${CYAN}${BOLD}Building Raspberry Pi (aarch64) toolchain...${RESET}"
    docker build -t helixscreen/toolchain-pi -f Dockerfile.pi .
    echo -e "${GREEN}✓ helixscreen/toolchain-pi built successfully${RESET}"
}

build_armv7() {
    echo -e "${CYAN}${BOLD}Building armv7-a (AD5M + Centauri Carbon 1) toolchain...${RESET}"
    docker build -t helixscreen/toolchain-armv7 -f Dockerfile.armv7 .
    echo -e "${GREEN}✓ helixscreen/toolchain-armv7 built successfully${RESET}"
}

usage() {
    echo -e "${BOLD}HelixScreen Cross-Compilation Toolchain Builder${RESET}"
    echo ""
    echo "Usage: $0 [target]"
    echo ""
    echo "Targets:"
    echo "  pi      Build Raspberry Pi toolchain only"
    echo "  armv7   Build the AD5M + Centauri Carbon 1 toolchain only (also: ad5m, cc1)"
    echo "  all     Build all toolchains (default)"
    echo ""
    echo "After building, use:"
    echo "  make pi-docker      Cross-compile for Raspberry Pi"
    echo "  make armv7-docker   Cross-compile for the AD5M and Centauri Carbon 1"
}

case "${1:-all}" in
    pi)
        build_pi
        ;;
    armv7|ad5m|cc1)
        build_armv7
        ;;
    all)
        echo -e "${BOLD}========================================${RESET}"
        echo -e "${BOLD}Building HelixScreen Cross-Compilation Toolchains${RESET}"
        echo -e "${BOLD}========================================${RESET}"
        echo ""
        build_pi
        echo ""
        build_armv7
        echo ""
        echo -e "${BOLD}========================================${RESET}"
        echo -e "${GREEN}${BOLD}All toolchains built successfully!${RESET}"
        echo -e "${BOLD}========================================${RESET}"
        echo ""
        echo -e "Available images:"
        docker images helixscreen/toolchain-*
        echo ""
        echo -e "Usage:"
        echo -e "  ${YELLOW}make pi-docker${RESET}      Cross-compile for Raspberry Pi"
        echo -e "  ${YELLOW}make armv7-docker${RESET}   Cross-compile for the AD5M and Centauri Carbon 1"
        ;;
    -h|--help|help)
        usage
        ;;
    *)
        echo -e "${RED}Unknown target: $1${RESET}"
        usage
        exit 1
        ;;
esac
