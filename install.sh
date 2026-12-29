#!/bin/sh
# One-line Unix installer for ahk-mcp-monitor (Linux X11/CLI & macOS headless CLI).
# Usage: curl -fsSL https://raw.githubusercontent.com/danalec/ahk-mcp/main/install.sh | sh
set -eu

REPO="danalec/ahk-mcp"
INSTALL_DIR="${INSTALL_DIR:-$HOME/.local/bin}"
VERSION="${VERSION:-latest}"

need_cmd() {
    command -v "$1" >/dev/null 2>&1 || {
        echo "error: required command '$1' not found" >&2
        exit 1
    }
}

need_cmd curl
need_cmd tar

OS="$(uname -s)"
ARCH="$(uname -m)"

case "$OS" in
    Linux)
        case "$ARCH" in
            x86_64|amd64) ASSET_ARCH="x86_64-linux" ;;
            aarch64|arm64) ASSET_ARCH="aarch64-linux" ;;
            *) echo "error: unsupported Linux architecture: $ARCH" >&2; exit 1 ;;
        esac
        ;;
    Darwin)
        ASSET_ARCH="universal-macos"
        ;;
    *)
        echo "error: unsupported OS '$OS'. On Windows use install.ps1 instead." >&2
        exit 1
        ;;
esac

if [ "$VERSION" = "latest" ]; then
    TAG="$(curl -fsSL "https://api.github.com/repos/$REPO/releases/latest" \
        | sed -n 's/.*"tag_name":[[:space:]]*"\([^"]*\)".*/\1/p' | head -n 1)"
    if [ -z "$TAG" ]; then
        echo "error: failed to determine latest release tag from github.com/$REPO" >&2
        exit 1
    fi
else
    case "$VERSION" in
        v*) TAG="$VERSION" ;;
        *) TAG="v$VERSION" ;;
    esac
fi

ARCHIVE="ahk-mcp-monitor-${TAG}-${ASSET_ARCH}.tar.gz"
BASE_URL="https://github.com/$REPO/releases/download/${TAG}"

TMPDIR="$(mktemp -d "${TMPDIR:-/tmp}/ahk-mcp-install.XXXXXX")"
trap 'rm -rf "$TMPDIR"' EXIT INT TERM

echo ">> Downloading $ARCHIVE..."
curl -fsSL "$BASE_URL/$ARCHIVE" -o "$TMPDIR/$ARCHIVE"
curl -fsSL "$BASE_URL/SHA256SUMS" -o "$TMPDIR/SHA256SUMS"

EXPECTED="$(grep -E "[[:space:]]\*?${ARCHIVE}$" "$TMPDIR/SHA256SUMS" | awk '{print $1}' | head -n 1 | tr '[:upper:]' '[:lower:]')"
if [ -z "$EXPECTED" ]; then
    echo "error: SHA256SUMS entry not found for $ARCHIVE" >&2
    exit 1
fi

if command -v sha256sum >/dev/null 2>&1; then
    ACTUAL="$(sha256sum "$TMPDIR/$ARCHIVE" | awk '{print $1}' | tr '[:upper:]' '[:lower:]')"
elif command -v shasum >/dev/null 2>&1; then
    ACTUAL="$(shasum -a 256 "$TMPDIR/$ARCHIVE" | awk '{print $1}' | tr '[:upper:]' '[:lower:]')"
else
    echo "error: sha256sum or shasum is required to verify download" >&2
    exit 1
fi

if [ "$ACTUAL" != "$EXPECTED" ]; then
    echo "error: SHA-256 mismatch for $ARCHIVE (expected $EXPECTED, got $ACTUAL)" >&2
    exit 1
fi
echo ">> Verified SHA-256 ($ACTUAL)"

tar -xzf "$TMPDIR/$ARCHIVE" -C "$TMPDIR"
mkdir -p "$INSTALL_DIR"
install -m 755 "$TMPDIR/ahk-mcp-monitor" "$INSTALL_DIR/ahk-mcp-monitor"

echo ""
echo "ahk-mcp-monitor $TAG installed to: $INSTALL_DIR/ahk-mcp-monitor"
case ":${PATH:-}:" in
    *":$INSTALL_DIR:"*) ;;
    *) echo "Add to PATH: export PATH=\"$INSTALL_DIR:\$PATH\"" ;;
esac
echo "Run: ahk-mcp-monitor --theme eva --check --smoke"
