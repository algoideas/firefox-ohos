#!/bin/bash
# build.sh — one-click build of Firefox for OpenHarmony
#
# Downloads every pinned upstream source, cross-compiles the dependency stack
# and the Gecko engine, and packages a signed HAP.
#
# Usage:
#   ./build.sh                # fetch + build everything + package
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
while [ $# -gt 0 ]; do
    case "$1" in
        --fetch-only) FETCH_ONLY=1 ;;
        --no-fetch)   FETCH=0 ;;
        --rebuild)    REBUILD="--rebuild" ;;
        --jobs)       JOBS_ARG="$2"; shift ;;
        -h|--help)    sed -n '2,16p' "$0"; exit 0 ;;
        *) echo "unknown option: $1" >&2; exit 1 ;;
    esac
    shift
done
[ -n "${JOBS_ARG}" ] && export JOBS="${JOBS_ARG}"

# shellcheck source=scripts/env.sh
source "${SCRIPT_DIR}/scripts/env.sh"

echo "============================================================"
echo " Firefox for OpenHarmony"
echo "   root   : ${FF_OHOS_ROOT}"
echo "   target : ${OHOS_HOST} (${OHOS_ABI})"
echo "   sdk    : ${OHOS_SDK}"
echo "   jobs   : ${FF_JOBS}"
echo "============================================================"

# ---- 1. sources ----
if [ "${FETCH}" = "1" ]; then
    echo "=== [1/4] fetching sources ==="
    python3 "${SCRIPT_DIR}/scripts/fetch-deps.py"
fi
[ "${FETCH_ONLY:-0}" = "1" ] && { echo "Sources ready."; exit 0; }

# ---- 2. dependency stack ----
echo "=== [2/4] dependency stack ==="
bash "${SCRIPT_DIR}/scripts/build-deps.sh" base ${REBUILD}
bash "${SCRIPT_DIR}/scripts/build-deps.sh" ffmpeg ${REBUILD}
bash "${SCRIPT_DIR}/scripts/build-deps.sh" gtk3

# ---- 3. engine ----
echo "=== [3/4] Gecko engine ==="
bash "${SCRIPT_DIR}/scripts/build-firefox.sh"

# ---- 4. HAP ----
echo "=== [4/4] HAP packaging ==="
bash "${SCRIPT_DIR}/scripts/build-hap.sh"

echo ""
echo "============================================================"
echo " Done."
echo " HAP: ${FF_DIST}/Firefox-158.0.hap"
echo " Install: hdc install ${FF_DIST}/Firefox-158.0.hap"
echo "============================================================"
