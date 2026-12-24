#!/usr/bin/env bash
# Build the native Apple Silicon macOS Artemis runtime host.
# No game data is read or downloaded.
# Compatible with the Bash 3.2 shipped by macOS.
set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
BUILD="$ROOT/build-macos"
JOBS=$(sysctl -n hw.ncpu 2>/dev/null || echo 4)
DEPLOYMENT_TARGET="12.0"
EXPLICIT_FFMPEG_PREFIX=""
WITH_CLI=0

usage() {
    cat <<'USAGE'
Usage: bash tools/build-macos.sh [--build-dir DIR] [--jobs N] [--deployment-target VER] [--ffmpeg-prefix DIR] [--with-cli]

Build the Apple Silicon macOS host (artemis-mac) with Apple audio and FFmpeg video.
The default output is <repository>/build-macos/artemis-mac.
Relative --build-dir paths are resolved against the current directory.
This script does not install dependencies, read game data, or launch any game.

Options:
  --build-dir DIR          Output build directory (default: <repository>/build-macos)
  --jobs N                 Parallel build jobs, 1-999 (default: CPU count)
  --deployment-target VER  macOS deployment target, e.g. 12.0 (default: 12.0)
  --ffmpeg-prefix DIR      Explicit FFmpeg prefix (overrides Homebrew/pkg-config discovery)
  --with-cli               Also build the headless CLI tool (artc)
  -h, --help               Show this help message

Prerequisites: Xcode Command Line Tools, CMake, and FFmpeg development libraries
(pkg-config is optional). If using Homebrew: brew install cmake ffmpeg
USAGE
}

die() { printf 'Artemis macOS build: %s\n' "$*" >&2; exit 1; }

while [ "$#" -gt 0 ]; do
    case "$1" in
        --build-dir)
            [ "$#" -ge 2 ] && [ -n "$2" ] || die '--build-dir needs a directory.'
            BUILD=$2
            shift 2
            ;;
        --build-dir=*)
            BUILD=${1#--build-dir=}
            [ -n "$BUILD" ] || die '--build-dir needs a directory.'
            shift
            ;;
        --jobs)
            [ "$#" -ge 2 ] || die '--jobs needs a positive integer.'
            JOBS=$2
            shift 2
            ;;
        --jobs=*)
            JOBS=${1#--jobs=}
            shift
            ;;
        --deployment-target)
            [ "$#" -ge 2 ] && [ -n "$2" ] || die '--deployment-target needs a macOS version (e.g. 12.0).'
            DEPLOYMENT_TARGET=$2
            shift 2
            ;;
        --deployment-target=*)
            DEPLOYMENT_TARGET=${1#--deployment-target=}
            [ -n "$DEPLOYMENT_TARGET" ] || die '--deployment-target needs a macOS version (e.g. 12.0).'
            shift
            ;;
        --ffmpeg-prefix)
            [ "$#" -ge 2 ] && [ -n "$2" ] || die '--ffmpeg-prefix needs a directory.'
            EXPLICIT_FFMPEG_PREFIX=$2
            shift 2
            ;;
        --ffmpeg-prefix=*)
            EXPLICIT_FFMPEG_PREFIX=${1#--ffmpeg-prefix=}
            [ -n "$EXPLICIT_FFMPEG_PREFIX" ] || die '--ffmpeg-prefix needs a directory.'
            shift
            ;;
        --with-cli)
            WITH_CLI=1
            shift
            ;;
        -h|--help) usage; exit 0 ;;
        *) usage >&2; die "Unknown argument: $1" ;;
    esac
done

case "$JOBS" in ''|*[!0-9]*|0) die '--jobs needs a positive integer.' ;; esac
[ "${#JOBS}" -le 3 ] && [ "$JOBS" -gt 0 ] || die '--jobs must be between 1 and 999.'
case "$DEPLOYMENT_TARGET" in
    ""|*[!0-9.]*|.*|*.|*..*|*.*.*.*|0*)
        die "--deployment-target must be a numeric macOS version (e.g. 12.0 or 13.5.1), got: $DEPLOYMENT_TARGET"
        ;;
esac
DEPLOY_MAJOR=${DEPLOYMENT_TARGET%%.*}
[ -n "$DEPLOY_MAJOR" ] && [ "${#DEPLOY_MAJOR}" -le 3 ] && [ "$DEPLOY_MAJOR" -ge 11 ] ||
    die "--deployment-target must be macOS 11.0 or newer for Apple Silicon, got: $DEPLOYMENT_TARGET"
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
CMAKE_FFMPEG_ARGS=()
if [ -n "$EXPLICIT_FFMPEG_PREFIX" ]; then
    case "$EXPLICIT_FFMPEG_PREFIX" in /*) ;; *) EXPLICIT_FFMPEG_PREFIX="$PWD/$EXPLICIT_FFMPEG_PREFIX" ;; esac
    [ -f "$EXPLICIT_FFMPEG_PREFIX/include/libavformat/avformat.h" ] ||
        die "--ffmpeg-prefix does not contain include/libavformat/avformat.h: $EXPLICIT_FFMPEG_PREFIX"
    FFMPEG_PREFIX="$EXPLICIT_FFMPEG_PREFIX"
    CMAKE_FFMPEG_ARGS+=(-DARTC_FFMPEG_ROOT="$FFMPEG_PREFIX")
else
    if command -v brew >/dev/null 2>&1; then
        FFMPEG_PREFIX=$(brew --prefix ffmpeg 2>/dev/null || true)
    fi
    if [ -z "$FFMPEG_PREFIX" ] || [ ! -f "$FFMPEG_PREFIX/include/libavformat/avformat.h" ]; then
        FFMPEG_PREFIX=""
        for cand in /opt/homebrew/opt/ffmpeg /opt/homebrew /usr/local/opt/ffmpeg /usr/local; do
            if [ -f "$cand/include/libavformat/avformat.h" ]; then
                FFMPEG_PREFIX="$cand"
                break
            fi
        done
    fi
fi

HAS_PKG_CONFIG=0
if [ -n "$EXPLICIT_FFMPEG_PREFIX" ]; then
    # Explicit prefix uses ARTC_FFMPEG_ROOT directly so ambient pkg-config cannot override it.
    if command -v pkg-config >/dev/null 2>&1 && [ -d "$FFMPEG_PREFIX/lib/pkgconfig" ]; then
        HAS_PKG_CONFIG=1
        export PKG_CONFIG_PATH="$FFMPEG_PREFIX/lib/pkgconfig"
    fi
elif command -v pkg-config >/dev/null 2>&1; then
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

BUILD_CLI_FLAG=OFF
TARGETS=(artemis-mac)
if [ "$WITH_CLI" -eq 1 ]; then
    BUILD_CLI_FLAG=ON
    TARGETS+=(artc)
fi

printf 'Artemis macOS build\nSource: %s\nBuild:  %s\n' "$ROOT" "$BUILD"
printf 'Host: arm64, macOS >= %s, Cocoa/OpenGL; audio: APPLE; video: FFmpeg (required); targets: %s\n' "$DEPLOYMENT_TARGET" "${TARGETS[*]}"
if [ "$HAS_PKG_CONFIG" -eq 1 ]; then
    printf 'FFmpeg library versions (format/codec/util/resample/scale):\n'
    pkg-config --modversion libavformat libavcodec libavutil libswresample libswscale
else
    printf 'FFmpeg prefix (direct CMake discovery, no pkg-config): %s\n' "$FFMPEG_PREFIX"
fi

cmake -S "$ROOT" -B "$BUILD" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_OSX_ARCHITECTURES=arm64 \
    -DCMAKE_OSX_DEPLOYMENT_TARGET="$DEPLOYMENT_TARGET" \
    -DCMAKE_RUNTIME_OUTPUT_DIRECTORY="$BUILD" \
    -DCMAKE_RUNTIME_OUTPUT_DIRECTORY_RELEASE="$BUILD" \
    -DARTC_BUILD_MAC_HOST=ON \
    -DARTC_BUILD_CLI="$BUILD_CLI_FLAG" \
    -DARTC_BUILD_JNI=OFF \
    -DARTC_BUILD_TESTS=OFF \
    -DARTC_GRAPHICS_BACKEND=HEADLESS \
    -DARTC_AUDIO_BACKEND=APPLE \
    -DARTC_ENABLE_FFMPEG=ON \
    -DARTC_REQUIRE_FFMPEG=ON \
    "${CMAKE_FFMPEG_ARGS[@]+"${CMAKE_FFMPEG_ARGS[@]}"}"
cmake --build "$BUILD" --config Release --target "${TARGETS[@]}" --parallel "$JOBS"

# Set both output variables above so Release stays at this documented path,
# including with multi-configuration generators such as Xcode.
BIN="$BUILD/artemis-mac"
[ -x "$BIN" ] || die 'The build ended without an executable artemis-mac; inspect the build output.'
if [ "$WITH_CLI" -eq 1 ]; then
    [ -x "$BUILD/artc" ] || die 'The build ended without an executable artc; inspect the build output.'
fi

printf '\nBuild complete: %s\n' "$BIN"
if [ "$WITH_CLI" -eq 1 ]; then
    printf 'CLI binary:     %s\n' "$BUILD/artc"
fi
printf 'No game was launched. Package a .app bundle with: python3 tools/artemis-pack-macos.py <game-dir>\n'
