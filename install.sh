#!/usr/bin/env sh
set -eu

REPO_URL="${REPO_URL:-https://github.com/AHCorn/Antigravity-Wakeup-Guard.git}"
PLUGIN_DIR="${INSTALL_DIR:-$HOME/.gemini/config/plugins/restart-wakeup-guard}"

usage() {
    cat <<'EOF'
Usage: install.sh [OPTIONS]

Options:
  --link        Build in current repository and symlink into Antigravity plugins dir
  --uninstall   Remove plugin from Antigravity plugins dir
  -h, --help    Show this help message
EOF
}

LINK_MODE=0
UNINSTALL_MODE=0

for arg in "$@"; do
    case "$arg" in
        --link) LINK_MODE=1 ;;
        --uninstall) UNINSTALL_MODE=1 ;;
        -h|--help) usage; exit 0 ;;
        *)
            echo "Unknown option: $arg" >&2
            usage >&2
            exit 1
            ;;
    esac
done

if [ "${UNINSTALL:-0}" = "1" ]; then
    UNINSTALL_MODE=1
fi

if [ "$UNINSTALL_MODE" -eq 1 ]; then
    if [ -L "$PLUGIN_DIR" ] || [ -e "$PLUGIN_DIR" ]; then
        rm -rf "$PLUGIN_DIR"
        echo "Removed: $PLUGIN_DIR"
    else
        echo "Not installed at: $PLUGIN_DIR"
    fi
    exit 0
fi

if ! command -v clang >/dev/null 2>&1; then
    echo "Error: clang not found. On macOS, install Xcode Command Line Tools first:" >&2
    echo "  xcode-select --install" >&2
    exit 1
fi

if ! command -v make >/dev/null 2>&1; then
    echo "Error: make not found. On macOS, install Xcode Command Line Tools first:" >&2
    echo "  xcode-select --install" >&2
    exit 1
fi

mkdir -p "$(dirname "$PLUGIN_DIR")"

if [ "$LINK_MODE" -eq 1 ]; then
    SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
    if [ ! -f "$SCRIPT_DIR/scripts/guard.c" ] || [ ! -f "$SCRIPT_DIR/Makefile" ]; then
        echo "Error: --link must be run from inside the repository root." >&2
        exit 1
    fi
    make -C "$SCRIPT_DIR"
    if [ -L "$PLUGIN_DIR" ] || [ -e "$PLUGIN_DIR" ]; then
        rm -rf "$PLUGIN_DIR"
    fi
    ln -s "$SCRIPT_DIR" "$PLUGIN_DIR"
    echo "Linked $PLUGIN_DIR -> $SCRIPT_DIR"
else
    if ! command -v git >/dev/null 2>&1; then
        echo "Error: git not found." >&2
        exit 1
    fi
    if [ -L "$PLUGIN_DIR" ]; then
        TARGET_DIR="$(readlink "$PLUGIN_DIR")"
        echo "Updating linked plugin at $TARGET_DIR..."
        git -C "$TARGET_DIR" pull --ff-only
        make -C "$TARGET_DIR"
    elif [ -d "$PLUGIN_DIR/.git" ]; then
        echo "Updating existing installation at $PLUGIN_DIR..."
        git -C "$PLUGIN_DIR" pull --ff-only
        make -C "$PLUGIN_DIR"
    else
        if [ -e "$PLUGIN_DIR" ]; then
            BACKUP="${PLUGIN_DIR}.bak.$(date +%s)"
            echo "Backing up existing directory to $BACKUP"
            mv "$PLUGIN_DIR" "$BACKUP"
        fi
        git clone --depth 1 "$REPO_URL" "$PLUGIN_DIR"
        make -C "$PLUGIN_DIR"
    fi
fi

echo ""
echo "Antigravity Wakeup Guard installed successfully!"
echo "  Plugin path : $PLUGIN_DIR"
echo "  Binary path : $PLUGIN_DIR/scripts/guard"
echo "  Log path    : $HOME/.gemini/antigravity/plugin_data/restart-wakeup-guard/guard.log"
