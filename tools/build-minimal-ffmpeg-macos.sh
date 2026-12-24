#!/usr/bin/env bash
# Build a minimal, pure-LGPLv2.1+ Apple Silicon FFmpeg shared-library prefix
# targeting a locked macOS deployment target (default 12.0) for Artemis Engine
# movie playback and self-contained release archives.
#
# Zero GPL/nonfree codecs or external Homebrew dylibs are linked: the resulting
# 5 dylibs (avformat, avcodec, avutil, swresample, swscale) depend only on
# macOS system frameworks and /usr/lib/libz.1.dylib.
# Compatible with the Bash 3.2 shipped by macOS.
set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
FFMPEG_VERSION="7.1.1"
FFMPEG_SHA256="733984395e0dbbe5c046abda2dc49a5544e7e0e1e2366bba849222ae9e3a03b1"
FFMPEG_URL="https://ffmpeg.org/releases/ffmpeg-${FFMPEG_VERSION}.tar.xz"

PREFIX="$ROOT/build-ffmpeg-macos"
DEPLOYMENT_TARGET="12.0"
JOBS=$(sysctl -n hw.ncpu 2>/dev/null || echo 4)
TARBALL=""

usage() {
    cat <<'USAGE'
Usage: bash tools/build-minimal-ffmpeg-macos.sh [options]

Download (with SHA-256 verification) and build a minimal LGPLv2.1+ Apple Silicon
FFmpeg shared library prefix for Artemis Engine visual novel movie decoding.

Options:
  --prefix DIR             Installation prefix (default: <repository>/build-ffmpeg-macos)
  --deployment-target VER  macOS deployment target, e.g. 12.0 (default: 12.0)
  --jobs N                 Parallel build jobs, 1-999 (default: CPU count)
  --tarball FILE           Use an existing ffmpeg-7.1.1.tar.xz instead of downloading
  -h, --help               Show this help message
USAGE
}

die() { printf 'Artemis minimal FFmpeg build: %s\n' "$*" >&2; exit 1; }

while [ "$#" -gt 0 ]; do
    case "$1" in
        --prefix)
            [ "$#" -ge 2 ] && [ -n "$2" ] || die '--prefix needs a directory.'
            PREFIX=$2
            shift 2
            ;;
        --prefix=*)
            PREFIX=${1#--prefix=}
            [ -n "$PREFIX" ] || die '--prefix needs a directory.'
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
        --jobs)
            [ "$#" -ge 2 ] || die '--jobs needs a positive integer.'
            JOBS=$2
            shift 2
            ;;
        --jobs=*)
            JOBS=${1#--jobs=}
            shift
            ;;
        --tarball)
            [ "$#" -ge 2 ] && [ -n "$2" ] || die '--tarball needs a file path.'
            TARBALL=$2
            shift 2
            ;;
        --tarball=*)
            TARBALL=${1#--tarball=}
            [ -n "$TARBALL" ] || die '--tarball needs a file path.'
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

[ "$(uname -s)" = Darwin ] || die 'Run this script on macOS.'
[ "$(uname -m)" = arm64 ] || die 'Use an arm64 terminal on an Apple Silicon Mac (not Rosetta).'
for tool in xcrun make tar shasum otool; do
    command -v "$tool" >/dev/null 2>&1 || die "Required tool '$tool' is missing."
done
CC_BIN=$(xcrun --find clang) || die 'clang not found via xcrun.'
CXX_BIN=$(xcrun --find clang++) || die 'clang++ not found via xcrun.'
SDK_PATH=$(xcrun --show-sdk-path) || die 'macOS SDK path not found via xcrun --show-sdk-path.'
[ -d "$SDK_PATH" ] || die "macOS SDK directory does not exist: $SDK_PATH"

case "$PREFIX" in /*) ;; *) PREFIX="$PWD/$PREFIX" ;; esac
STAMP_VALUE="ffmpeg=${FFMPEG_VERSION};arch=arm64;deploy=${DEPLOYMENT_TARGET};profile=lgpl-artemis-v1"
STAMP_FILE="$PREFIX/.artemis-ffmpeg-stamp"

have_cached_prefix() {
    [ -f "$STAMP_FILE" ] || return 1
    [ "$(cat "$STAMP_FILE" 2>/dev/null || true)" = "$STAMP_VALUE" ] || return 1
    [ -f "$PREFIX/include/libavformat/avformat.h" ] || return 1
    local lib
    for lib in avformat avcodec avutil swresample swscale; do
        [ -e "$PREFIX/lib/lib${lib}.dylib" ] || return 1
    done
    return 0
}

if have_cached_prefix; then
    printf 'Artemis minimal FFmpeg %s already up to date at %s (macOS >= %s)\n' \
        "$FFMPEG_VERSION" "$PREFIX" "$DEPLOYMENT_TARGET"
    exit 0
fi

WORK_DIR=$(mktemp -d "${TMPDIR:-/tmp}/artemis-ffmpeg-build.XXXXXX")
cleanup() { rm -rf "$WORK_DIR"; }
trap cleanup EXIT

if [ -n "$TARBALL" ]; then
    [ -f "$TARBALL" ] || die "Tarball does not exist: $TARBALL"
    ARCHIVE="$TARBALL"
else
    command -v curl >/dev/null 2>&1 || die 'curl is required when --tarball is not supplied.'
    ARCHIVE="$WORK_DIR/ffmpeg-${FFMPEG_VERSION}.tar.xz"
    printf 'Downloading FFmpeg %s from %s ...\n' "$FFMPEG_VERSION" "$FFMPEG_URL"
    curl -fL --retry 3 --connect-timeout 20 -o "$ARCHIVE" "$FFMPEG_URL"
fi

ACTUAL_SHA=$(shasum -a 256 "$ARCHIVE" | awk '{print $1}')
[ "$ACTUAL_SHA" = "$FFMPEG_SHA256" ] ||
    die "SHA-256 mismatch for $ARCHIVE: expected $FFMPEG_SHA256, got $ACTUAL_SHA"

tar -C "$WORK_DIR" -xf "$ARCHIVE"
SRC_DIR="$WORK_DIR/ffmpeg-${FFMPEG_VERSION}"
[ -d "$SRC_DIR" ] || die 'Unexpected FFmpeg archive directory layout.'

rm -rf "$PREFIX"
mkdir -p "$PREFIX"

CFLAGS_MIN="-arch arm64 -isysroot ${SDK_PATH} -mmacosx-version-min=${DEPLOYMENT_TARGET} -O3"
LDFLAGS_MIN="-arch arm64 -isysroot ${SDK_PATH} -mmacosx-version-min=${DEPLOYMENT_TARGET}"

printf 'Configuring minimal LGPL FFmpeg %s (arm64, macOS >= %s, sdk=%s) -> %s\n' \
    "$FFMPEG_VERSION" "$DEPLOYMENT_TARGET" "$SDK_PATH" "$PREFIX"

(
    cd "$SRC_DIR"
    export SDKROOT="$SDK_PATH"
    export MACOSX_DEPLOYMENT_TARGET="$DEPLOYMENT_TARGET"
    ./configure \
        --prefix="$PREFIX" \
        --arch=arm64 \
        --target-os=darwin \
        --cc="$CC_BIN" \
        --cxx="$CXX_BIN" \
        --extra-cflags="$CFLAGS_MIN" \
        --extra-ldflags="$LDFLAGS_MIN" \
        --enable-shared \
        --disable-static \
        --enable-pic \
        --enable-pthreads \
        --disable-gpl \
        --disable-version3 \
        --disable-nonfree \
        --disable-programs \
        --disable-doc \
        --disable-network \
        --disable-debug \
        --disable-avdevice \
        --disable-avfilter \
        --disable-postproc \
        --disable-everything \
        --disable-autodetect \
        --enable-zlib \
        --enable-audiotoolbox \
        --enable-videotoolbox \
        --enable-swscale \
        --enable-swresample \
        --enable-protocol=file \
        --enable-demuxer=asf,ogg,mov,matroska,nut,avi,mpegps,mpegts,wav,mp3,flac,aac,image2 \
        --enable-muxer=matroska,nut \
        --enable-bsf=h264_mp4toannexb,hevc_mp4toannexb,aac_adtstoasc,vp9_superframe \
        --enable-parser=vc1,vorbis,vp3,vp8,vp9,h264,hevc,mpeg4video,mpegaudio,aac,opus,flac \
        --enable-encoder=mjpeg,rawvideo \
        --enable-decoder=wmv1,wmv2,wmv3,vc1,theora,vp3,vp8,vp9,h264,hevc,mpeg4,mpeg2video,mpeg1video,mjpeg,png,rawvideo,wmav1,wmav2,wmapro,wmalossless,vorbis,opus,aac,mp3,mp2,ac3,flac,pcm_s16le,pcm_s16be,pcm_u8,pcm_f32le,adpcm_ms,adpcm_ima_wav
    make -j"$JOBS"
    make install
)

for lib in avformat avcodec avutil swresample swscale; do
    [ -e "$PREFIX/lib/lib${lib}.dylib" ] || die "Missing installed library lib${lib}.dylib"
    if otool -L "$PREFIX/lib/lib${lib}.dylib" | tail -n +2 | grep -qE '/opt/homebrew|/usr/local'; then
        die "lib${lib}.dylib unexpectedly linked against /opt/homebrew or /usr/local"
    fi
done

printf '%s\n' "$STAMP_VALUE" > "$STAMP_FILE"
printf 'Minimal LGPL FFmpeg %s installed cleanly to %s\n' "$FFMPEG_VERSION" "$PREFIX"
