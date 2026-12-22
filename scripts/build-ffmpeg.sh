#!/bin/bash
# scripts/build-ffmpeg.sh — cross-compile FFmpeg for OpenHarmony (decode-only)
#
# Usage:
#   bash scripts/build-ffmpeg.sh            # skip when the artefacts exist
#   bash scripts/build-ffmpeg.sh --rebuild  # force a rebuild
#
# The build is a decode-only subset: 15 decoders and 10 parsers, no demuxers.
# Firefox demuxes by itself and FFmpegRuntimeLinker only dlopen()s the codec
# libraries by their versioned soname to decode raw frames.
#
#   - no swscale/avformat/avfilter/avdevice/postproc/network/autodetect
#   - shared libraries with versioned sonames:
#       libavcodec.so.62  libavutil.so.60  libswresample.so.6
#     (FFmpegRuntimeLinker probes libavcodec.so.59..62, so these names are
#      matched directly; never normalise them to bare names)
#   - NEEDED lists only libc.so and the sibling FFmpeg libraries
#
# Output: ${FF_FFMPEG_PREFIX}/lib + include + pkgconfig
# Build directory: ${FF_BUILD}/ffmpeg (out-of-tree)

set -e
set -o pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=scripts/env.sh
source "${SCRIPT_DIR}/env.sh"

FFMPEG_SRC="${FF_DEPS}/ffmpeg"
FFMPEG_BUILD="${FF_BUILD}/ffmpeg"
FFMPEG_PREFIX="${FF_FFMPEG_PREFIX}"
JOBS="${FF_JOBS}"

VSONAME_AVCODEC="libavcodec.so.62"
VSONAME_AVUTIL="libavutil.so.60"
VSONAME_SWSR="libswresample.so.6"

DECODERS="h263,h264,hevc,mpeg2video,mpeg4,vp8,vp9,aac,ac3,flac,mp3,opus,vorbis,pcm_s16le,av1"
PARSERS="aac,ac3,h263,h264,hevc,mpeg4video,mpegvideo,opus,vorbis,vp9"

deps_complete() {
    local ok=1
    for v in "${VSONAME_AVCODEC}" "${VSONAME_AVUTIL}" "${VSONAME_SWSR}"; do
        [ -f "${FFMPEG_PREFIX}/lib/${v}" ] || { echo "  missing: ${FFMPEG_PREFIX}/lib/${v}"; ok=0; }
    done
    [ -f "${FFMPEG_PREFIX}/include/libavcodec/avcodec.h" ] || { echo "  missing headers"; ok=0; }
    return $((1 - ok))
}

REBUILD="${1:-}"
if [ "${REBUILD}" != "--rebuild" ] && deps_complete; then
    echo "[build-ffmpeg] ${OHOS_ABI}: artefacts present, skipping (use --rebuild to force)"
    exit 0
fi

[ -d "${FFMPEG_SRC}" ] || { echo "[ERROR] FFmpeg sources missing: ${FFMPEG_SRC}" >&2; exit 1; }

echo "=== [build-ffmpeg] FFmpeg -> ${FFMPEG_PREFIX} (${OHOS_HOST}) ==="
echo "    decoders: ${DECODERS}"
echo "    parsers : ${PARSERS}"

mkdir -p "${FFMPEG_BUILD}"
cd "${FFMPEG_BUILD}"

# Out-of-tree build; configure is idempotent on an existing directory.
# --enable-cross-compile is required: FFmpeg has no automatic cross detection
# and its compiler sanity check runs the test binary, which cannot execute on
# the host (the OHOS dynamic loader is absent) and fails with
# "C compiler test failed."
"${FFMPEG_SRC}/configure" \
    --prefix="${FFMPEG_PREFIX}" \
    --pkg-config-flags=--static \
    --arch="${OHOS_ARCH}" \
    --target-os=linux \
    --enable-cross-compile \
    --cc="${CC}" \
    --extra-cflags="-isystem ${OHOS_SYSROOT}/usr/include" \
    --extra-ldflags="-L${OHOS_SYSROOT}/usr/lib/${OHOS_HOST}" \
    --disable-everything \
    --enable-decoder="${DECODERS}" \
    --enable-parser="${PARSERS}" \
    --disable-avformat \
    --disable-avfilter \
    --disable-avdevice \
    --disable-swscale \
    --disable-network \
    --disable-autodetect \
    --enable-shared \
    --disable-static \
    2>&1 | tail -5

# make install calls the host strip, which does not understand OpenHarmony
# ELF files; put the NDK llvm-strip first on PATH.
STRIP_SHIM="$(mktemp -d)"
ln -sf "${OHOS_LLVM_BIN}/llvm-strip" "${STRIP_SHIM}/strip"
export PATH="${STRIP_SHIM}:${PATH}"

echo "=== [build-ffmpeg] make -j${JOBS} ==="
make -j"${JOBS}" 2>&1 | tail -3
echo "=== [build-ffmpeg] make install ==="
make install 2>&1 | tail -3

echo ""
echo "=== artefacts ==="
deps_complete || { echo "[ERROR] incomplete artefacts" >&2; exit 1; }
for v in "${VSONAME_AVCODEC}" "${VSONAME_AVUTIL}" "${VSONAME_SWSR}"; do
    "${OHOS_LLVM_BIN}/llvm-readelf" -d "${FFMPEG_PREFIX}/lib/${v}" 2>/dev/null \
        | grep -E 'SONAME' | sed "s|^|  [${v}] |"
done
echo "=== [build-ffmpeg] ${OHOS_ABI} done ==="
