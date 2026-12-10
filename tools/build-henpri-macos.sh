#!/usr/bin/env bash
# Build only the HENPRI macOS host. No game data is read or downloaded.
# Compatible with the Bash 3.2 shipped by macOS.
set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
BUILD="$ROOT/build-henpri"
JOBS=4

usage() {
    cat <<'USAGE'
Usage: bash tools/build-henpri-macos.sh [--build-dir DIR] [--jobs N]

Build the Apple Silicon macOS host with Apple audio and FFmpeg video.
The default output is <repository>/build-henpri/artemis-mac.
Relative --build-dir paths are resolved against the current directory.
This script does not install dependencies, read game data, or launch the game.

Prerequisites: Xcode Command Line Tools, CMake, pkg-config, FFmpeg development
libraries. If using Homebrew: brew install cmake pkgconf ffmpeg
USAGE
}

die() { printf 'HENPRI build: %s\n' "$*" >&2; exit 1; }

while [ "$#" -gt 0 ]; do
    case "$1" in
        --build-dir)
            [ "$#" -ge 2 ] && [ -n "$2" ] || die '--build-dir needs a directory.'
            BUILD=$2
            shift 2
            ;;
        --jobs)
            [ "$#" -ge 2 ] || die '--jobs needs a positive integer.'
            JOBS=$2
            shift 2
            ;;
        -h|--help) usage; exit 0 ;;
        *) usage >&2; die "Unknown argument: $1" ;;
    esac
done

case "$JOBS" in ''|*[!0-9]*|0) die '--jobs needs a positive integer.' ;; esac
[ "${#JOBS}" -le 3 ] && [ "$JOBS" -gt 0 ] || die '--jobs must be between 1 and 999.'
[ "$(uname -s)" = Darwin ] || die 'Run this entry point on macOS. Other platforms use the normal CMake build.'
[ "$(uname -m)" = arm64 ] || die 'Use an arm64 terminal on an Apple Silicon Mac (not a Rosetta terminal).'
command -v cmake >/dev/null 2>&1 || die 'CMake is missing; install it first (Homebrew: brew install cmake).'
command -v xcrun >/dev/null 2>&1 || die 'Xcode Command Line Tools are missing; run xcode-select --install first.'
xcrun --find clang++ >/dev/null 2>&1 || die 'The active Xcode Command Line Tools are incomplete; check xcode-select -p.'

# Homebrew may keep FFmpeg headers/libs/.pc files in the formula prefix rather
# than a global search path. Discover an already-installed prefix; never install
# a formula. When pkg-config is absent, CMake's find_path/find_library fallback
# resolves FFmpeg directly.
FFMPEG_PREFIX=""
if command -v brew >/dev/null 2>&1; then
    FFMPEG_PREFIX=$(brew --prefix ffmpeg 2>/dev/null || true)
fi
if [ -z "$FFMPEG_PREFIX" ]; then
    for cand in /opt/homebrew/opt/ffmpeg /usr/local/opt/ffmpeg; do
        if [ -d "$cand/include/libavformat" ]; then
            FFMPEG_PREFIX="$cand"
            break
        fi
    done
fi

HAS_PKG_CONFIG=0
if command -v pkg-config >/dev/null 2>&1; then
    HAS_PKG_CONFIG=1
    if [ -n "$FFMPEG_PREFIX" ] && [ -d "$FFMPEG_PREFIX/lib/pkgconfig" ]; then
        export PKG_CONFIG_PATH="$FFMPEG_PREFIX/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
    fi
    pkg-config --exists libavformat libavcodec libavutil libswresample libswscale ||
        die 'FFmpeg development libraries were not found by pkg-config; install ffmpeg or set PKG_CONFIG_PATH to its lib/pkgconfig directory.'
elif [ -z "$FFMPEG_PREFIX" ] || [ ! -f "$FFMPEG_PREFIX/include/libavformat/avformat.h" ]; then
    die 'FFmpeg development libraries were not found (and pkg-config is absent); install ffmpeg (Homebrew: brew install ffmpeg).'
fi

# Make -B unambiguous when callers pass a relative directory or one with spaces.
case "$BUILD" in /*) ;; *) BUILD="$PWD/$BUILD" ;; esac
printf 'HENPRI macOS build\nSource: %s\nBuild:  %s\n' "$ROOT" "$BUILD"
printf 'Host: arm64, Cocoa/OpenGL; audio: APPLE; video: FFmpeg (required)\n'
if [ "$HAS_PKG_CONFIG" -eq 1 ]; then
    printf 'FFmpeg library versions (format/codec/util/resample/scale):\n'
    pkg-config --modversion libavformat libavcodec libavutil libswresample libswscale
else
    printf 'FFmpeg prefix (direct CMake discovery, no pkg-config): %s\n' "$FFMPEG_PREFIX"
fi

cmake -S "$ROOT" -B "$BUILD" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_OSX_ARCHITECTURES=arm64 \
    -DCMAKE_RUNTIME_OUTPUT_DIRECTORY="$BUILD" \
    -DCMAKE_RUNTIME_OUTPUT_DIRECTORY_RELEASE="$BUILD" \
    -DARTC_BUILD_MAC_HOST=ON \
    -DARTC_BUILD_CLI=OFF \
    -DARTC_BUILD_JNI=OFF \
    -DARTC_BUILD_TESTS=OFF \
    -DARTC_GRAPHICS_BACKEND=HEADLESS \
    -DARTC_AUDIO_BACKEND=APPLE \
    -DARTC_ENABLE_FFMPEG=ON \
    -DARTC_REQUIRE_FFMPEG=ON
cmake --build "$BUILD" --config Release --target artemis-mac --parallel "$JOBS"

# Set both output variables above so Release stays at this documented path,
# including with multi-configuration generators such as Xcode.
BIN="$BUILD/artemis-mac"
[ -x "$BIN" ] || die 'The build ended without an executable artemis-mac; inspect the build output.'
printf '\nBuild complete: %s\n' "$BIN"
printf 'No game was launched. See docs/macos.md for data and save-directory setup.\n'
