#!/bin/bash
# build.sh — one-click build of Firefox for OpenHarmony
#
# Downloads every pinned upstream source, cross-compiles the dependency stack
# and the Gecko engine, and packages a signed HAP.
#
# Usage:
#   ./build.sh                # fetch + build everything + package
#   ./build.sh --abi both     # build arm64-v8a and x86_64, ship both in the HAP
#   ./build.sh --abi x86_64   # build x86_64 only
#   ./build.sh --fetch-only   # only download and verify the sources
#   ./build.sh --no-fetch     # use the sources already in deps/src
#   ./build.sh --rebuild      # rebuild dependencies from scratch
#   ./build.sh --jobs N       # parallel build jobs (default: nproc)
#   OHOS_ABI=x86_64 ./build.sh
#
# Requirements: see README.md ("Build requirements").

set -e
set -o pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "${SCRIPT_DIR}"

FETCH=1
REBUILD=""
JOBS_ARG=""
ABI_TARGET=""
while [ $# -gt 0 ]; do
    case "$1" in
        --fetch-only) FETCH_ONLY=1 ;;
        --no-fetch)   FETCH=0 ;;
        --rebuild)    REBUILD="--rebuild" ;;
        --jobs)       JOBS_ARG="$2"; shift ;;
        --abi)        ABI_TARGET="$2"; shift ;;
        -h|--help)    sed -n '2,17p' "$0"; exit 0 ;;
        *) echo "unknown option: $1" >&2; exit 1 ;;
    esac
    shift
done
[ -n "${JOBS_ARG}" ] && export JOBS="${JOBS_ARG}"

# Resolve the ABI list.  --abi takes precedence over OHOS_ABI; both accept
# arm64 / x86_64 / both (or the full ABI names).
case "${ABI_TARGET:-${OHOS_ABI:-arm64}}" in
    arm64|arm64-v8a)   ABIS=("arm64-v8a") ;;
    x86_64)            ABIS=("x86_64") ;;
    both|all)          ABIS=("arm64-v8a" "x86_64") ;;
    *) echo "unsupported ABI: ${ABI_TARGET:-${OHOS_ABI}}" >&2; exit 1 ;;
esac

# shellcheck source=scripts/env.sh
source "${SCRIPT_DIR}/scripts/env.sh"

echo "============================================================"
echo " Firefox for OpenHarmony"
echo "   root   : ${FF_OHOS_ROOT}"
echo "   targets: ${ABIS[*]}"
echo "   sdk    : ${OHOS_SDK}"
echo "   jobs   : ${FF_JOBS}"
echo "============================================================"

# ---- 1. sources ----
if [ "${FETCH}" = "1" ]; then
    echo "=== [1/4] fetching sources ==="
    python3 "${SCRIPT_DIR}/scripts/fetch-deps.py"
fi
[ "${FETCH_ONLY:-0}" = "1" ] && { echo "Sources ready."; exit 0; }

for abi in "${ABIS[@]}"; do
    echo ""
    echo "=== [${abi}] dependency stack + Gecko engine ==="
    export OHOS_ABI="${abi}"
    # Re-source env.sh so OHOS_ARCH/HOST/CC/CXX/prefix/mozconfig follow the ABI.
    unset OHOS_ARCH OHOS_HOST OHOS_CLANG_PREFIX CC CXX AR NM RANLIB STRIP LD \
          OBJDUMP READELF FF_PREFIX FF_PREFIX_LIB FF_PREFIX_INCLUDE \
          FF_FFMPEG_PREFIX FF_BUILD FF_MOZ_OBJDIR MOZCONFIG FF_CROSS_FILE
    # shellcheck source=scripts/env.sh
    source "${SCRIPT_DIR}/scripts/env.sh"

    # ---- 2. dependency stack ----
    echo "=== [2/4] dependency stack (${abi}) ==="
    bash "${SCRIPT_DIR}/scripts/build-deps.sh" base ${REBUILD}
    bash "${SCRIPT_DIR}/scripts/build-deps.sh" ffmpeg ${REBUILD}
    bash "${SCRIPT_DIR}/scripts/build-deps.sh" gtk3

    # ---- 3. engine ----
    echo "=== [3/4] Gecko engine (${abi}) ==="
    bash "${SCRIPT_DIR}/scripts/build-firefox.sh"
done

# ---- 4. HAP ----
echo ""
echo "=== [4/4] HAP packaging ==="
HAP_ABI_ARG="both"
[ "${#ABIS[@]}" -eq 1 ] && HAP_ABI_ARG="${ABIS[0]}"
bash "${SCRIPT_DIR}/scripts/build-hap.sh" -a "${HAP_ABI_ARG}"

echo ""
echo "============================================================"
echo " Done."
echo " HAP: ${FF_DIST}/Firefox-158.0.hap"
echo " Install: hdc install ${FF_DIST}/Firefox-158.0.hap"
echo "============================================================"
