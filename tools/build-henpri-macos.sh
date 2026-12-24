#!/usr/bin/env bash
# Backward-compatible wrapper around tools/build-macos.sh that preserves the
# historical default build directory (<repository>/build-henpri).
# Compatible with the Bash 3.2 shipped by macOS.
set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ROOT=$(cd "$SCRIPT_DIR/.." && pwd)

usage() {
    cat <<'USAGE'
Usage: bash tools/build-henpri-macos.sh [--build-dir DIR] [--jobs N] [--deployment-target VER] [--ffmpeg-prefix DIR] [--with-cli]

Backward-compatible wrapper around tools/build-macos.sh.
The default output is <repository>/build-henpri/artemis-mac.
Relative --build-dir paths are resolved against the current directory.
This script does not install dependencies, read game data, or launch the game.

Prerequisites: Xcode Command Line Tools, CMake, and FFmpeg development libraries
(pkg-config is optional). If using Homebrew: brew install cmake ffmpeg
USAGE
}

if [ "$#" -gt 0 ]; then
    for arg in "$@"; do
        case "$arg" in
            -h|--help)
                usage
                exit 0
                ;;
        esac
    done
fi

exec bash "$SCRIPT_DIR/build-macos.sh" --build-dir "$ROOT/build-henpri" ${1+"$@"}
