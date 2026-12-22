#!/bin/bash
# scripts/build-deps.sh — build the whole dependency stack
#
# Usage:
#   bash scripts/build-deps.sh                 # base stack + FFmpeg + GTK3
#   bash scripts/build-deps.sh base            # base stack only (18 libraries)
#   bash scripts/build-deps.sh base --rebuild  # force a full base rebuild
#   bash scripts/build-deps.sh check           # verify the base stack only
#   bash scripts/build-deps.sh ffmpeg          # FFmpeg only
#   bash scripts/build-deps.sh gtk3            # GTK3 + atk only
#   OHOS_ABI=x86_64 bash scripts/build-deps.sh
#
# Layers, all built from source in deps/src/:
#   1. base stack — 18 libraries (scripts/build-base.sh):
#      zlib, libffi, expat, glib, pixman, libpng, freetype, fontconfig, cairo,
#      fribidi, harfbuzz, pango, libjpeg-turbo, libtiff, gdk-pixbuf, graphene,
#      libepoxy, openssl
#   2. FFmpeg — decode-only subset (scripts/build-ffmpeg.sh)
#   3. GTK3 3.24.38 + atk 2.38.0 with the OpenHarmony backend
#      (scripts/build-gtk3.sh)
#
# Artefacts consumed by scripts/build-hap.sh:
#   ${FF_PREFIX}/lib/*.so                     GTK3 stack and base stack
#   ${FF_FFMPEG_PREFIX}/lib/*.so              versioned FFmpeg libraries

set -e
set -o pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=scripts/env.sh
source "${SCRIPT_DIR}/env.sh"

STAGE="${1:-all}"
EXTRA_ARGS="${2:-}"

# sonames that must exist after a successful base build
BASE_REQUIRED=(
    libglib-2.0.so.0 libgobject-2.0.so.0 libgio-2.0.so.0 libgmodule-2.0.so.0
    libcairo.so.2 libcairo-gobject.so.2
    libpango-1.0.so.0 libpangocairo-1.0.so.0 libpangoft2-1.0.so.0
    libharfbuzz.so.0 libharfbuzz-gobject.so.0 libharfbuzz-cairo.so.0
    libfreetype.so.6 libfontconfig.so.1 libfribidi.so.0
    libepoxy.so.0 libgdk_pixbuf-2.0.so.0
    libpng18.so.18 libffi.so.8 libexpat.so.1
    libcrypto.so.3 libssl.so.3 libgraphene-1.0.so.0
)

check_base() {
    echo "=== [build-deps] [1/3] base stack check (${FF_PREFIX}/lib) ==="
    local missing=0
    for so in "${BASE_REQUIRED[@]}"; do
        if [ ! -e "${FF_PREFIX_LIB}/${so}" ]; then
            echo "  MISSING: ${so}"
            missing=1
        fi
    done
    if [ "$missing" -ne 0 ]; then
        echo "[ERROR] base stack incomplete; run scripts/build-deps.sh base" >&2
        return 1
    fi
    echo "  OK: ${#BASE_REQUIRED[@]} base libraries present"
    return 0
}

build_base() {
    echo "=== [build-deps] [1/3] base stack (18 libraries) ==="
    bash "${SCRIPT_DIR}/build-base.sh" ${EXTRA_ARGS}
}

build_ffmpeg() {
    echo "=== [build-deps] [2/3] FFmpeg ==="
    bash "${SCRIPT_DIR}/build-ffmpeg.sh" ${EXTRA_ARGS}
    echo "  OK: ${FF_FFMPEG_PREFIX}/lib (libavcodec.so.62 / libavutil.so.60 / libswresample.so.6)"
}

build_gtk3() {
    echo "=== [build-deps] [3/3] GTK3 3.24.38 + atk 2.38.0 ==="
    bash "${SCRIPT_DIR}/build-gtk3.sh"
    echo "  OK: libgtk-3.so / libgdk-3.so / libatk-1.0.so -> ${FF_PREFIX_LIB}"
}

echo "============================================================"
echo " Dependency stack"
echo "   OHOS_ABI : ${OHOS_ABI}  (${OHOS_HOST})"
echo "   stage    : ${STAGE}"
echo "============================================================"

case "${STAGE}" in
    check)  check_base ;;
    base)   build_base ;;
    ffmpeg) build_ffmpeg ;;
    gtk3)   check_base; build_gtk3 ;;
    all)    build_base; build_ffmpeg; build_gtk3 ;;
    -h|--help) sed -n '2,26p' "$0"; exit 0 ;;
    *)
        echo "[ERROR] unknown stage: ${STAGE} (base|check|ffmpeg|gtk3|all)" >&2
        exit 1
        ;;
esac

if [ "${STAGE}" = "all" ]; then
    echo ""
    echo "============================================================"
    echo " Dependency stack complete"
    echo "============================================================"
    echo "[${OHOS_ABI}] ${FF_PREFIX_LIB}:"
    ls -1 "${FF_PREFIX_LIB}"/*.so 2>/dev/null | wc -l | xargs echo "  .so entries (including soname links):"
    echo "[${OHOS_ABI}] ${FF_FFMPEG_PREFIX}/lib:"
    ls -1 "${FF_FFMPEG_PREFIX}/lib"/*.so* 2>/dev/null | sed 's|.*/|  |'
fi
