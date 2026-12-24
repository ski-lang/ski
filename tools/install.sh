#!/bin/sh
# User-local installer for Ski on Linux and macOS.
#
# Installs a release archive under ~/.ski/versions/<version>, exposes
# ~/.ski/bin/ski on PATH, and writes ~/.ski/uninstall.sh for removal.
# No root privileges are required.

set -eu

REPO="${SKI_RELEASE_REPO:-ski-lang/ski}"
BASE_URL="${SKI_RELEASE_BASE_URL:-https://github.com/${REPO}/releases/download}"
API_URL="${SKI_RELEASE_API_URL:-https://api.github.com/repos/${REPO}/releases/latest}"

VERSION="${SKI_VERSION:-}"
PREFIX="${SKI_INSTALL_PREFIX:-$HOME/.ski}"
BIN_DIR=""
ARCHIVE=""
SHELL_RC=""
NO_MODIFY_PATH=0
FORCE=0
UNINSTALL=0

START_MARKER="# >>> ski >>>"
END_MARKER="# <<< ski <<<"

usage() {
    cat <<'EOF'
Usage: install.sh [options]

Options:
  --version VERSION    Release version to install (default: latest)
  --prefix DIR         Installation prefix (default: $HOME/.ski)
  --bin-dir DIR        Directory for the ski symlink (default: PREFIX/bin)
  --archive FILE       Install from a local .tar.gz archive
  --shell-rc FILE      Shell startup file to update
  --no-modify-path     Do not edit any shell startup file
  --force              Replace a non-symlink at BIN_DIR/ski
  --uninstall          Run PREFIX/uninstall.sh to uninstall Ski
  -h, --help           Show this help

Environment:
  SKI_VERSION          Initial value for --version
  SKI_INSTALL_PREFIX   Initial value for --prefix
  SKI_RELEASE_REPO     GitHub repository for releases
  SKI_RELEASE_BASE_URL Override release download URL prefix
EOF
}

log() {
    printf 'install.sh: %s\n' "$*"
}

die() {
    printf 'install.sh: %s\n' "$*" >&2
    exit 1
}

need_arg() {
    if [ "$#" -lt 2 ] || [ -z "$2" ]; then
        die "missing value for $1"
    fi
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --version)
            need_arg "$1" "${2:-}"
            VERSION="$2"
            shift 2
            ;;
        --version=*)
            VERSION="${1#--version=}"
            shift
            ;;
        --prefix)
            need_arg "$1" "${2:-}"
            PREFIX="$2"
            shift 2
            ;;
        --prefix=*)
            PREFIX="${1#--prefix=}"
            shift
            ;;
        --bin-dir)
            need_arg "$1" "${2:-}"
            BIN_DIR="$2"
            shift 2
            ;;
        --bin-dir=*)
            BIN_DIR="${1#--bin-dir=}"
            shift
            ;;
        --archive)
            need_arg "$1" "${2:-}"
            ARCHIVE="$2"
            shift 2
            ;;
        --archive=*)
            ARCHIVE="${1#--archive=}"
            shift
            ;;
        --shell-rc)
            need_arg "$1" "${2:-}"
            SHELL_RC="$2"
            shift 2
            ;;
        --shell-rc=*)
            SHELL_RC="${1#--shell-rc=}"
            shift
            ;;
        --no-modify-path)
            NO_MODIFY_PATH=1
            shift
            ;;
        --force)
            FORCE=1
            shift
            ;;
        --uninstall)
            UNINSTALL=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            die "unknown option: $1 (use --help)"
            ;;
    esac
done

if [ -z "$BIN_DIR" ]; then
    BIN_DIR="$PREFIX/bin"
fi

abs_path() {
    case "$1" in
        /*) printf '%s\n' "$1" ;;
        *) printf '%s/%s\n' "$(pwd)" "$1" ;;
    esac
}

PREFIX=$(abs_path "$PREFIX")
BIN_DIR=$(abs_path "$BIN_DIR")

if [ "$UNINSTALL" = "1" ]; then
    uninstall_script="$PREFIX/uninstall.sh"
    if [ ! -f "$uninstall_script" ]; then
        die "uninstall script not found: $uninstall_script"
    fi
    exec sh "$uninstall_script"
fi

validate_version() {
    case "$1" in
        ''|'.'|'..'|*/*|*' '*) die "invalid version: $1" ;;
    esac
    case "$1" in
        *[!A-Za-z0-9._+-]*) die "invalid version: $1" ;;
    esac
}

detect_os_arch() {
    os_raw=$(uname -s 2>/dev/null || echo unknown)
    case "$os_raw" in
        Linux) OS="linux" ;;
        Darwin) OS="macos" ;;
        MINGW*|MSYS*|CYGWIN*|Windows_NT)
            die "Windows is not supported by install.sh; use the setup.exe or zip release"
            ;;
        *) die "unsupported operating system: $os_raw" ;;
    esac
    arch_raw=$(uname -m 2>/dev/null || echo unknown)
    case "$arch_raw" in
        x86_64|amd64) ARCH="x86_64" ;;
        arm64|aarch64) ARCH="arm64" ;;
        *) die "unsupported CPU architecture: $arch_raw" ;;
    esac
}

detect_rc() {
    if [ -n "$SHELL_RC" ]; then
        printf '%s\n' "$SHELL_RC"
        return 0
    fi
    shell_name=$(basename "${SHELL:-sh}")
    case "$shell_name" in
        zsh)
            printf '%s\n' "${ZDOTDIR:-$HOME}/.zshrc"
            return 0
            ;;
        bash)
            if [ "${OS:-}" = "macos" ]; then
                if [ -f "$HOME/.bash_profile" ]; then
                    printf '%s\n' "$HOME/.bash_profile"
                else
                    printf '%s\n' "$HOME/.bashrc"
                fi
            else
                printf '%s\n' "$HOME/.bashrc"
            fi
            return 0
            ;;
        sh|ksh)
            printf '%s\n' "$HOME/.profile"
            return 0
            ;;
        *)
            return 1
            ;;
    esac
}

strip_path_block() {
    rc_file="$1"
    [ -f "$rc_file" ] || return 0
    tmp_file="${rc_file}.ski.tmp.$$"
    awk -v start="$START_MARKER" -v end="$END_MARKER" '
        $0 == start { skip = 1; next }
        skip && $0 == end { skip = 0; next }
        !skip { print }
    ' "$rc_file" > "$tmp_file"
    cat "$tmp_file" > "$rc_file"
    rm -f "$tmp_file"
}

escape_double() {
    printf '%s' "$1" | sed 's/[\\"`$]/\\&/g'
}

add_path_block() {
    rc_file="$1"
    mkdir -p "$(dirname "$rc_file")"
    [ -f "$rc_file" ] || : > "$rc_file"
    strip_path_block "$rc_file"
    escaped=$(escape_double "$BIN_DIR")
    tmp_file="${rc_file}.ski.tmp.$$"
    cat "$rc_file" > "$tmp_file"
    {
        printf '%s\n' "$START_MARKER"
        printf 'case ":$PATH:" in\n'
        printf '  *":%s:"*) ;;\n' "$escaped"
        printf '  *) export PATH="%s:$PATH" ;;\n' "$escaped"
        printf 'esac\n'
        printf '%s\n' "$END_MARKER"
    } >> "$tmp_file"
    cat "$tmp_file" > "$rc_file"
    rm -f "$tmp_file"
}

write_uninstall_script() {
    rc_file="$1"
    script_path="$PREFIX/uninstall.sh"
    tmp="${script_path}.tmp.$$"
    bin_escaped=$(escape_double "$BIN_DIR")
    prefix_escaped=$(escape_double "$PREFIX")
    rc_escaped=$(escape_double "$rc_file")
    {
        printf '%s\n' '#!/bin/sh' 'set -eu' ''
        printf 'PREFIX="%s"\n' "$prefix_escaped"
        printf 'BIN_DIR="%s"\n' "$bin_escaped"
        printf 'RC_FILE="%s"\n' "$rc_escaped"
        cat <<'EOF'
START_MARKER="# >>> ski >>>"
END_MARKER="# <<< ski <<<"

strip_path_block() {
    rc_file="$1"
    [ -f "$rc_file" ] || return 0
    tmp_file="${rc_file}.ski.tmp.$$"
    awk -v start="$START_MARKER" -v end="$END_MARKER" '
        $0 == start { skip = 1; next }
        skip && $0 == end { skip = 0; next }
        !skip { print }
    ' "$rc_file" > "$tmp_file"
    cat "$tmp_file" > "$rc_file"
    rm -f "$tmp_file"
}

if [ -n "$RC_FILE" ]; then
    strip_path_block "$RC_FILE"
fi

if [ -L "$BIN_DIR/ski" ] || [ -f "$BIN_DIR/ski" ]; then
    rm -f "$BIN_DIR/ski"
fi
if [ -d "$PREFIX/versions" ]; then
    rm -rf "$PREFIX/versions"
fi
rm -f "$PREFIX/uninstall.sh"
rmdir "$BIN_DIR" 2>/dev/null || true
rmdir "$PREFIX" 2>/dev/null || true
printf 'uninstall.sh: uninstalled ski from %s\n' "$PREFIX"
EOF
    } > "$tmp"
    chmod 755 "$tmp"
    mv -f "$tmp" "$script_path"
}

detect_os_arch

download_file() {
    url="$1"
    dest="$2"
    if command -v curl >/dev/null 2>&1; then
        curl -fsSL "$url" -o "$dest"
    elif command -v wget >/dev/null 2>&1; then
        wget -qO "$dest" "$url"
    else
        die "curl or wget is required to download releases"
    fi
}

sha256_file() {
    file="$1"
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$file" | awk '{print $1}'
    elif command -v shasum >/dev/null 2>&1; then
        shasum -a 256 "$file" | awk '{print $1}'
    elif command -v openssl >/dev/null 2>&1; then
        openssl dgst -sha256 "$file" | awk '{print $NF}'
    else
        die "sha256sum, shasum or openssl is required for checksum verification"
    fi
}

TMP_ROOT="${TMPDIR:-/tmp}"
TMP_DIR=$(mktemp -d "${TMP_ROOT%/}/ski-install.XXXXXX")
STAGE_DIR=""
TMP_LINK=""
cleanup() {
    rm -rf "$TMP_DIR"
    if [ -n "$STAGE_DIR" ]; then
        rm -rf "$STAGE_DIR"
    fi
    if [ -n "$TMP_LINK" ]; then
        rm -f "$TMP_LINK"
    fi
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM

ARCHIVE_NAME=""
if [ -n "$ARCHIVE" ]; then
    [ -f "$ARCHIVE" ] || die "archive not found: $ARCHIVE"
    if [ -z "$VERSION" ]; then
        base=$(basename "$ARCHIVE")
        VERSION=$(printf '%s\n' "$base" | sed -n \
            's/^ski-\(.*\)-\(linux\|macos\)-\(x86_64\|arm64\)\.tar\.gz$/\1/p')
        [ -n "$VERSION" ] || die "cannot derive version from archive name; use --version"
    fi
    ARCHIVE_NAME=$(basename "$ARCHIVE")
    cp "$ARCHIVE" "$TMP_DIR/$ARCHIVE_NAME"
else
    if [ -z "$VERSION" ]; then
        latest_json="$TMP_DIR/latest.json"
        download_file "$API_URL" "$latest_json"
        VERSION=$(sed -n \
            's/.*"tag_name"[[:space:]]*:[[:space:]]*"v\{0,1\}\([^"]*\)".*/\1/p' \
            "$latest_json" | head -n 1)
        [ -n "$VERSION" ] || die "cannot determine latest release version; pass --version"
    fi
    VERSION="${VERSION#v}"
    validate_version "$VERSION"
    case "$OS/$ARCH" in
        linux/x86_64|macos/arm64)
            ;;
        macos/x86_64)
            die "prebuilt macOS packages support Apple Silicon arm64 only; build from source for Intel Macs"
            ;;
        linux/arm64)
            die "prebuilt Linux packages are x86_64 only for now; build from source on Linux arm64"
            ;;
        *)
            die "no prebuilt package for $OS/$ARCH; build from source"
            ;;
    esac
    ARCHIVE_NAME="ski-${VERSION}-${OS}-${ARCH}.tar.gz"
    release_url="${BASE_URL%/}/v${VERSION}"
    download_file "$release_url/$ARCHIVE_NAME" "$TMP_DIR/$ARCHIVE_NAME"
    sums_file="$TMP_DIR/SHA256SUMS"
    download_file "$release_url/SHA256SUMS" "$sums_file"
    expected=$(awk -v f="$ARCHIVE_NAME" '$2 == f {print $1; exit}' "$sums_file")
    [ -n "$expected" ] || die "checksum entry not found for $ARCHIVE_NAME"
    actual=$(sha256_file "$TMP_DIR/$ARCHIVE_NAME")
    if [ "$actual" != "$expected" ]; then
        die "checksum mismatch for $ARCHIVE_NAME"
    fi
    log "verified $ARCHIVE_NAME"
fi

VERSION="${VERSION#v}"
validate_version "$VERSION"

mkdir -p "$TMP_DIR/extract"
tar -xzf "$TMP_DIR/$ARCHIVE_NAME" -C "$TMP_DIR/extract" || \
    die "cannot extract $ARCHIVE_NAME"

EXTRACT_ROOT=""
for candidate in "$TMP_DIR/extract"/*; do
    if [ -x "$candidate/bin/ski" ]; then
        EXTRACT_ROOT="$candidate"
        break
    fi
done
if [ -z "$EXTRACT_ROOT" ] && [ -x "$TMP_DIR/extract/bin/ski" ]; then
    EXTRACT_ROOT="$TMP_DIR/extract"
fi
[ -n "$EXTRACT_ROOT" ] || die "archive does not contain bin/ski"

if ! "$EXTRACT_ROOT/bin/ski" --version >/dev/null 2>&1; then
    die "the packaged ski binary cannot run on this system (missing libraries or blocked by macOS quarantine/signing?)"
fi

VERSION_DIR="$PREFIX/versions/$VERSION"
mkdir -p "$PREFIX/versions" "$BIN_DIR"

if [ -e "$BIN_DIR/ski" ] && [ ! -L "$BIN_DIR/ski" ] && [ "$FORCE" != "1" ]; then
    die "$BIN_DIR/ski exists and is not a symlink; refuse to overwrite without --force"
fi

# Stage the extracted tree next to the target version before swapping it in,
# so a failed copy does not destroy an existing installation.
STAGE_DIR="$PREFIX/versions/.ski-stage.$$"
rm -rf "$STAGE_DIR"
cp -R "$EXTRACT_ROOT" "$STAGE_DIR"
chmod 755 "$STAGE_DIR/bin/ski"
rm -rf "$VERSION_DIR"
mv "$STAGE_DIR" "$VERSION_DIR"
STAGE_DIR=""

# Replace the launcher symlink atomically.
TMP_LINK="$BIN_DIR/.ski-link.$$"
rm -f "$TMP_LINK"
ln -s "$VERSION_DIR/bin/ski" "$TMP_LINK"
mv -f "$TMP_LINK" "$BIN_DIR/ski"
TMP_LINK=""

log "installed ski $VERSION to $VERSION_DIR"
log "linked $BIN_DIR/ski"

updated_rc=""
if [ "$NO_MODIFY_PATH" = "1" ]; then
    log "PATH not modified; add this to your shell profile:"
    printf '  export PATH="%s:$PATH"\n' "$BIN_DIR"
else
    if rc_file=$(detect_rc); then
        add_path_block "$rc_file"
        updated_rc="$rc_file"
        log "updated PATH block in $rc_file"
        log "restart your shell or run: . \"$rc_file\""
    else
        log "unsupported shell ${SHELL:-unknown}; add this to your shell profile:"
        printf '  export PATH="%s:$PATH"\n' "$BIN_DIR"
    fi
fi

write_uninstall_script "$updated_rc"
log "created $PREFIX/uninstall.sh"
