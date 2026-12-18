#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later

set -euo pipefail

# Colors for output
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
RED='\033[0;31m'
NC='\033[0m' # No Color

# Platforms --platform accepts besides "all". Usage, validation and the error
# message all read this one list.
VALID_PLATFORMS=(pi pi32 ad5m cc1 k1)

# Join the arguments after the separator: join_by ", " a b c -> "a, b, c".
join_by() {
    local sep="$1"
    shift
    local out="${1:-}"
    shift || true
    local item
    for item in "$@"; do
        out+="${sep}${item}"
    done
    printf '%s' "$out"
}

# Default values
VERSION=""
PLATFORM="all"
DRY_RUN=false
R2_BUCKET_NAME="${R2_BUCKET_NAME:-helixscreen-releases}"
CHANNEL="dev"

# Show usage
usage() {
    cat <<EOF
Usage: dev-release.sh [--version VERSION] [--platform PLATFORM] [--channel CHANNEL] [--dry-run] [--help]

Options:
  --version VERSION   Version string (default: VERSION.txt + -dev.TIMESTAMP)
  --platform PLATFORM $(join_by ", " "${VALID_PLATFORMS[@]}"), or "all" (default: all)
  --channel CHANNEL   Channel prefix in bucket (default: dev)
  --dry-run           Show what would be uploaded without actually uploading
  --help              Show this help message

Environment:
  R2_ACCOUNT_ID       Cloudflare account ID (required)
  R2_ACCESS_KEY_ID    R2 API token key (required)
  R2_SECRET_ACCESS_KEY R2 API token secret (required)
  R2_PUBLIC_URL       Public base URL, e.g. https://releases.helixscreen.org (required)
  R2_BUCKET_NAME      Bucket name (default: helixscreen-releases)
EOF
    exit 0
}

# Parse arguments
while [[ $# -gt 0 ]]; do
    case $1 in
        --version)
            VERSION="$2"
            shift 2
            ;;
        --platform)
            PLATFORM="$2"
            shift 2
            ;;
        --channel)
            CHANNEL="$2"
            shift 2
            ;;
        --dry-run)
            DRY_RUN=true
            shift
            ;;
        --help)
            usage
            ;;
        *)
            echo -e "${RED}Error: Unknown option $1${NC}" >&2
            usage
            ;;
    esac
done

if [[ "$PLATFORM" != "all" ]]; then
    platform_ok=false
    for candidate in "${VALID_PLATFORMS[@]}"; do
        [[ "$PLATFORM" == "$candidate" ]] && platform_ok=true
    done
    if [[ "$platform_ok" != true ]]; then
        echo -e "${RED}Error: Invalid platform '${PLATFORM}'. Must be $(join_by ", " "${VALID_PLATFORMS[@]}"), or all${NC}" >&2
        exit 1
    fi
fi

# A local dev build must never overwrite a user-facing channel manifest. Both
# stable and beta are served to real fleets, and the in-app updater only ever
# moves forward -- a hand-built manifest landing there strands every client on
# whatever version it declares.
case "$CHANNEL" in
    stable|beta)
        echo -e "${RED}Error: refusing to publish a dev build to the '${CHANNEL}' channel.${NC}" >&2
        echo "       stable and beta are published by .github/workflows/release.yml from a" >&2
        echo "       tagged commit, so the version and artifacts are reproducible." >&2
        echo "       Use --channel dev, or a scratch prefix." >&2
        exit 1
        ;;
esac

# Check required tools
if ! command -v aws &> /dev/null; then
    echo -e "${RED}Error: aws CLI not found. Please install it first.${NC}" >&2
    exit 1
fi

if ! command -v jq &> /dev/null; then
    echo -e "${RED}Error: jq not found. Please install it first.${NC}" >&2
    exit 1
fi

# Check required environment variables
if [[ -z "${R2_ACCOUNT_ID:-}" ]]; then
    echo -e "${RED}Error: R2_ACCOUNT_ID environment variable not set${NC}" >&2
    exit 1
fi

if [[ -z "${R2_ACCESS_KEY_ID:-}" ]]; then
    echo -e "${RED}Error: R2_ACCESS_KEY_ID environment variable not set${NC}" >&2
    exit 1
fi

if [[ -z "${R2_SECRET_ACCESS_KEY:-}" ]]; then
    echo -e "${RED}Error: R2_SECRET_ACCESS_KEY environment variable not set${NC}" >&2
    exit 1
fi

if [[ -z "${R2_PUBLIC_URL:-}" ]]; then
    echo -e "${RED}Error: R2_PUBLIC_URL environment variable not set${NC}" >&2
    exit 1
fi

# Find git repo root
REPO_ROOT=$(git rev-parse --show-toplevel)
if [[ ! -f "$REPO_ROOT/VERSION.txt" ]]; then
    echo -e "${RED}Error: VERSION.txt not found in repo root${NC}" >&2
    exit 1
fi

# Determine version
if [[ -z "$VERSION" ]]; then
    BASE_VERSION=$(cat "$REPO_ROOT/VERSION.txt" | tr -d '\n')
    TIMESTAMP=$(date +%Y%m%d%H%M%S)
    # The dev marker is appended as extra prerelease identifiers, and only the
    # first one introduces the suffix. VERSION.txt already carries a prerelease on
    # the trunk (1.1.0-beta.1), so a second "-" would put the two markers in one
    # identifier and order the dev build against its own base by string rules.
    # Extra identifiers rank above a shared prefix, which is what a dev build off
    # that base should do.
    case "$BASE_VERSION" in
        *-*) VERSION="${BASE_VERSION}.dev.${TIMESTAMP}" ;;
        *)   VERSION="${BASE_VERSION}-dev.${TIMESTAMP}" ;;
    esac
fi

echo -e "${GREEN}Version: $VERSION${NC}"

# Find build artifacts
BUILD_DIR="$REPO_ROOT/build/release"
if [[ ! -d "$BUILD_DIR" ]]; then
    echo -e "${RED}Error: Build directory not found: $BUILD_DIR${NC}" >&2
    exit 1
fi

# install.sh is generated, never committed; the bucket-root copy comes from here.
make -C "$REPO_ROOT" --no-print-directory installer

# Determine which platforms to process
declare -a PLATFORMS=()
if [[ "$PLATFORM" == "all" ]]; then
    for zip in "$BUILD_DIR"/helixscreen-*.zip; do
        if [[ -f "$zip" ]]; then
            filename=$(basename "$zip")
            # The zip carries no version, so everything between the prefix and
            # .zip is the platform key, hyphens included. ESP32 firmware zips
            # are flashed, not installed, and name no platform.
            [[ "$filename" == helixscreen-esp32-* ]] && continue
            plat=$(echo "$filename" | sed -n -E 's/^helixscreen-(.+)\.zip$/\1/p')
            PLATFORMS+=("$plat")
        fi
    done

    if [[ ${#PLATFORMS[@]} -eq 0 ]]; then
        echo -e "${RED}Error: No release zips found in $BUILD_DIR${NC}" >&2
        exit 1
    fi

    echo -e "${GREEN}Found platforms: ${PLATFORMS[*]}${NC}"
else
    PLATFORMS=("$PLATFORM")
fi

for plat in "${PLATFORMS[@]}"; do
    if [[ ! -f "$BUILD_DIR/helixscreen-${plat}.zip" ]]; then
        echo -e "${RED}Error: $BUILD_DIR/helixscreen-${plat}.zip not found${NC}" >&2
        exit 1
    fi
done

# Generate manifest using shared script
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
MANIFEST_FILE=$(mktemp)

"$SCRIPT_DIR/generate-manifest.sh" \
    --version "$VERSION" \
    --tag "v${VERSION}" \
    --notes "Dev build from $(git rev-parse --short HEAD)" \
    --dir "$BUILD_DIR" \
    --base-url "${R2_PUBLIC_URL}/releases/v${VERSION}" \
    --output "$MANIFEST_FILE"

MANIFEST=$(cat "$MANIFEST_FILE")
rm -f "$MANIFEST_FILE"

echo ""
echo -e "${GREEN}Generated manifest:${NC}"
echo "$MANIFEST" | jq .

# Set up AWS credentials for R2
export AWS_ACCESS_KEY_ID="$R2_ACCESS_KEY_ID"
export AWS_SECRET_ACCESS_KEY="$R2_SECRET_ACCESS_KEY"
R2_ENDPOINT="https://${R2_ACCOUNT_ID}.r2.cloudflarestorage.com"

if [[ "$DRY_RUN" == "true" ]]; then
    echo ""
    echo -e "${YELLOW}DRY RUN - Would execute the following commands:${NC}"
    echo ""

    for zip in "$BUILD_DIR"/helixscreen-*.zip; do
        if [[ -f "$zip" ]]; then
            filename=$(basename "$zip")
            echo "aws s3 cp \"$zip\" \"s3://${R2_BUCKET_NAME}/releases/v${VERSION}/${filename}\" --endpoint-url \"$R2_ENDPOINT\""
        fi
    done

    echo ""
    echo "# Upload manifest.json"
    echo "echo '<manifest>' | aws s3 cp - \"s3://${R2_BUCKET_NAME}/${CHANNEL}/manifest.json\" --endpoint-url \"$R2_ENDPOINT\" --content-type \"application/json\""

    if [[ "$CHANNEL" == "stable" ]]; then
        echo ""
        echo "# Upload install.sh to bucket root"
        echo "aws s3 cp \"$REPO_ROOT/build/installer/install.sh\" \"s3://${R2_BUCKET_NAME}/install.sh\" --endpoint-url \"$R2_ENDPOINT\" --content-type \"text/x-shellscript\""
    fi

    echo ""
    echo -e "${GREEN}Manifest would be available at: ${R2_PUBLIC_URL}/${CHANNEL}/manifest.json${NC}"
else
    echo ""
    echo -e "${GREEN}Uploading zips to releases/v${VERSION}/...${NC}"

    for zip in "$BUILD_DIR"/helixscreen-*.zip; do
        if [[ -f "$zip" ]]; then
            filename=$(basename "$zip")
            echo -e "${YELLOW}Uploading releases/v${VERSION}/${filename}...${NC}"
            aws s3 cp "$zip" "s3://${R2_BUCKET_NAME}/releases/v${VERSION}/${filename}" \
                --endpoint-url "$R2_ENDPOINT"
            echo -e "${GREEN}  Uploaded successfully${NC}"
        fi
    done

    echo ""
    echo -e "${GREEN}Uploading ${CHANNEL}/manifest.json...${NC}"
    echo "$MANIFEST" | aws s3 cp - "s3://${R2_BUCKET_NAME}/${CHANNEL}/manifest.json" \
        --endpoint-url "$R2_ENDPOINT" \
        --content-type "application/json"

    # The bucket-root install.sh is what the one-line install fetches on every channel,
    # so only a stable upload replaces it (#2312).
    if [[ "$CHANNEL" == "stable" ]]; then
        echo ""
        echo -e "${GREEN}Uploading install.sh to bucket root...${NC}"
        aws s3 cp "$REPO_ROOT/build/installer/install.sh" "s3://${R2_BUCKET_NAME}/install.sh" \
            --endpoint-url "$R2_ENDPOINT" \
            --content-type "text/x-shellscript"
    fi

    echo ""
    echo -e "${GREEN}✓ Upload complete!${NC}"
    echo -e "${GREEN}Manifest available at: ${R2_PUBLIC_URL}/${CHANNEL}/manifest.json${NC}"
fi
