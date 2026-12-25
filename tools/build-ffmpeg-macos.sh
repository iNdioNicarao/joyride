#!/usr/bin/env bash
# Build minimal static LGPLv2.1+ decode-only FFmpeg archives for macOS arm64.
# Eliminates Homebrew FFmpeg's GPL (x264/x265) and transitive dylib chain while
# keeping GTA 1 Smacker (MOVIE.SMK), MJPEG backdrops, and GTA 2 Bink decoding.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
FFMPEG_VERSION="${FFMPEG_VERSION:-7.1.1}"
DEPS_DIR="${ROOT}/build-deps"
SRC_CACHE="${DEPS_DIR}/ffmpeg-src"
PREFIX="${DEPS_DIR}/ffmpeg-macos-arm64"
FORCE=0

for arg in "$@"; do
    case "$arg" in
        --force) FORCE=1 ;;
        -h|--help)
            echo "usage: $0 [--force]"
            exit 0
            ;;
        *)
            echo "error: unknown option: $arg" >&2
            exit 64
            ;;
    esac
done

if [[ "$FORCE" -eq 0 \
   && -f "$PREFIX/lib/libavformat.a" \
   && -f "$PREFIX/lib/libavcodec.a" \
   && -f "$PREFIX/lib/libavutil.a" \
   && -f "$PREFIX/lib/libswresample.a" \
   && -f "$PREFIX/include/libavformat/avformat.h" ]]; then
    echo "[ffmpeg] Static LGPLv2.1+ FFmpeg already built at $PREFIX"
    exit 0
fi

mkdir -p "$SRC_CACHE" "$PREFIX"

TARBALL_XZ="${DEPS_DIR}/ffmpeg-${FFMPEG_VERSION}.tar.xz"
TARBALL_GZ="${DEPS_DIR}/ffmpeg-${FFMPEG_VERSION}.tar.gz"
SRC_DIR="${SRC_CACHE}/ffmpeg-${FFMPEG_VERSION}"

if [[ ! -f "$SRC_DIR/configure" ]]; then
    if [[ ! -s "$TARBALL_XZ" && ! -s "$TARBALL_GZ" ]]; then
        echo "[ffmpeg] Downloading FFmpeg ${FFMPEG_VERSION}..."
        if ! curl -fsSL --retry 3 -o "$TARBALL_XZ.tmp" "https://ffmpeg.org/releases/ffmpeg-${FFMPEG_VERSION}.tar.xz"; then
            rm -f "$TARBALL_XZ.tmp"
            echo "[ffmpeg] ffmpeg.org unavailable, falling back to GitHub release tag n${FFMPEG_VERSION}..."
            curl -fsSL --retry 3 -o "$TARBALL_GZ.tmp" "https://github.com/FFmpeg/FFmpeg/archive/refs/tags/n${FFMPEG_VERSION}.tar.gz"
            mv "$TARBALL_GZ.tmp" "$TARBALL_GZ"
        else
            mv "$TARBALL_XZ.tmp" "$TARBALL_XZ"
        fi
    fi

    rm -rf "$SRC_DIR"
    mkdir -p "$SRC_DIR"
    if [[ -s "$TARBALL_XZ" ]]; then
        echo "[ffmpeg] Extracting $(basename "$TARBALL_XZ")..."
        tar -xJf "$TARBALL_XZ" --strip-components=1 -C "$SRC_DIR"
    else
        echo "[ffmpeg] Extracting $(basename "$TARBALL_GZ")..."
        tar -xzf "$TARBALL_GZ" --strip-components=1 -C "$SRC_DIR"
    fi
fi

BUILD_DIR="${DEPS_DIR}/ffmpeg-build-arm64"
rm -rf "$BUILD_DIR" "$PREFIX"
mkdir -p "$BUILD_DIR" "$PREFIX"

export MACOSX_DEPLOYMENT_TARGET="${MACOSX_DEPLOYMENT_TARGET:-12.0}"
unset PKG_CONFIG_PATH PKG_CONFIG_LIBDIR CPATH C_INCLUDE_PATH LIBRARY_PATH || true

echo "[ffmpeg] Configuring minimal LGPLv2.1+ static FFmpeg ${FFMPEG_VERSION} (arm64, minOS ${MACOSX_DEPLOYMENT_TARGET})..."
(
    cd "$BUILD_DIR"
    "$SRC_DIR/configure" \
        --prefix="$PREFIX" \
        --arch=arm64 \
        --target-os=darwin \
        --cc=/usr/bin/clang \
        --extra-cflags="-arch arm64 -mmacosx-version-min=${MACOSX_DEPLOYMENT_TARGET} -O3 -mcpu=apple-m1" \
        --extra-ldflags="-arch arm64 -mmacosx-version-min=${MACOSX_DEPLOYMENT_TARGET}" \
        --disable-everything \
        --disable-programs \
        --disable-doc \
        --disable-network \
        --disable-autodetect \
        --disable-gpl \
        --disable-nonfree \
        --enable-static \
        --disable-shared \
        --enable-pic \
        --enable-avutil \
        --enable-avcodec \
        --enable-avformat \
        --enable-swresample \
        --enable-demuxer=smacker,bink,image2,wav \
        --enable-decoder=smackvid,smackaud,bink,binkaudio_dct,binkaudio_rdft,mjpeg,pcm_s16le,pcm_u8 \
        --enable-parser=mjpeg \
        --enable-protocol=file

    if grep -q '^CONFIG_GPL=yes' ffbuild/config.mak || grep -q '^CONFIG_NONFREE=yes' ffbuild/config.mak; then
        echo "[ffmpeg] ERROR: GPL or nonfree components enabled unexpectedly!" >&2
        exit 1
    fi

    JOBS="$(sysctl -n hw.ncpu 2>/dev/null || echo 4)"
    echo "[ffmpeg] Building static archives with ${JOBS} jobs..."
    make -j"$JOBS"
    make install
)

for lib in libavformat.a libavcodec.a libswresample.a libavutil.a; do
    if [[ ! -f "$PREFIX/lib/$lib" ]]; then
        echo "[ffmpeg] ERROR: missing expected static archive $PREFIX/lib/$lib" >&2
        exit 1
    fi
done

echo "[ffmpeg] Static LGPLv2.1+ FFmpeg ready at $PREFIX:"
ls -lh "$PREFIX/lib"/lib*.a
