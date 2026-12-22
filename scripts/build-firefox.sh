#!/bin/bash
# scripts/build-firefox.sh — cross-compile Gecko and install it into the prefix
#
# Usage: bash scripts/build-firefox.sh
#
# Steps:
#   1. source scripts/env.sh (toolchain, sysroot, prefix, mozconfig)
#   2. apply openharmony/patches/firefox/series to deps/src/firefox (idempotent)
#   3. ./mach configure
#   4. install the source_location shim into the object directory
#   5. ./mach build && ./mach package
#   6. relink libxul.so with the mozglue archive (scripts/rebuild-libxul.sh)
#   7. copy the engine libraries and the dist tree into ${FF_PREFIX}
#   8. strip version suffixes from DT_NEEDED entries
#
# Prerequisite: scripts/build-deps.sh has produced the GTK3 stack and FFmpeg.
#
# Output:
#   ${FF_PREFIX}/lib/libxul.so, libmozgtk.so, libnss3.so, ...
#   ${FF_PREFIX}/firefox/            (dist tree: omni.ja, defaults, fonts, ...)

set -e
set -o pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=scripts/env.sh
source "${SCRIPT_DIR}/env.sh"

FF_SRC="${FF_DEPS}/firefox"
OBJDIR="${FF_MOZ_OBJDIR}"
DIST_DIR="${OBJDIR}/dist/firefox"

echo "=== [build-firefox] OHOS_ABI=${OHOS_ABI} OHOS_HOST=${OHOS_HOST} ==="
echo "=== [build-firefox] source=${FF_SRC} ==="
echo "=== [build-firefox] objdir=${OBJDIR} ==="
echo "=== [build-firefox] MOZCONFIG=${MOZCONFIG} ==="

[ -f "${FF_SRC}/mach" ] || {
    echo "[ERROR] Gecko sources missing: ${FF_SRC}" >&2
    echo "        run scripts/fetch-deps.py first" >&2
    exit 1
}

# ---- 1. patches ----
echo "[STEP 1] applying openharmony/patches/firefox/series"
apply_series "${FF_PATCHES}/firefox/series" "${FF_SRC}" 1

# ---- 2. mozconfig sanity check ----
echo "[STEP 2] checking mozconfig"
[ -f "${MOZCONFIG}" ] || { echo "[ERROR] missing mozconfig: ${MOZCONFIG}" >&2; exit 1; }
head -5 "${MOZCONFIG}"

# ---- 3. mach configure ----
cd "${FF_SRC}"
export MOZ_NODE_PATH="${MOZ_NODE_PATH:-$(command -v node || echo /usr/bin/node)}"
export PATH="${OHOS_LLVM_BIN}:${PATH}"

# A virtualenv left over from an earlier run of this checkout gets the shim
# here; the one created by this very run is covered by the injection below.
bash "${SCRIPT_DIR}/pyfix-inject.sh" || true

echo "[STEP 3] ./mach configure"
./mach configure 2>&1 | tail -30 || { echo "[ERROR] mach configure failed" >&2; exit 1; }

# ---- 4. source_location shim ----
# The NDK libc++ has no <source_location>; rust glue code includes it through
# dist/include, which is always on the include path.
echo "[STEP 4] installing source_location shim"
mkdir -p "${OBJDIR}/dist/include"
cp -f "${FF_OHOS_ROOT}/host-include/source_location" \
      "${OBJDIR}/dist/include/source_location"

# The first mach run creates the virtualenv, so inject the sqlite3 shim again.
bash "${SCRIPT_DIR}/pyfix-inject.sh" || true

# ---- 5. mach build / package ----
echo "[STEP 5] ./mach build"
./mach build 2>&1 | tail -30 || { echo "[ERROR] mach build failed" >&2; exit 1; }

echo "[STEP 5] ./mach package"
./mach package 2>&1 | tail -30 || echo "[WARN] mach package failed (continuing)"

# ---- 6. relink libxul.so ----
echo "[STEP 6] relinking libxul.so"
bash "${SCRIPT_DIR}/rebuild-libxul.sh" || { echo "[ERROR] libxul relink failed" >&2; exit 1; }

# ---- 7. install into the prefix ----
echo "[STEP 7] installing into ${FF_PREFIX}"
[ -d "${DIST_DIR}" ] || { echo "[ERROR] dist tree missing: ${DIST_DIR}" >&2; exit 1; }

mkdir -p "${FF_PREFIX_LIB}"
cp -f "${DIST_DIR}"/lib*.so "${FF_PREFIX_LIB}/" 2>/dev/null || true
cp -f "${DIST_DIR}"/dependentlibs.list "${FF_PREFIX_LIB}/" 2>/dev/null || true

# rebuild-libxul.sh produced the authoritative libxul.so in dist/bin; the copy
# in dist/firefox was made before the relink.
RELINKED_XUL="${OBJDIR}/dist/bin/libxul.so"
if [ -f "${RELINKED_XUL}" ]; then
    cp -f "${RELINKED_XUL}" "${FF_PREFIX_LIB}/libxul.so"
    echo "    libxul.so updated ($(stat -c %s "${FF_PREFIX_LIB}/libxul.so") bytes)"
else
    echo "[WARN] relinked libxul.so not found: ${RELINKED_XUL}"
fi

rm -rf "${FF_PREFIX}/firefox"
cp -a "${DIST_DIR}" "${FF_PREFIX}/firefox"

# ---- 8. strip version suffixes from DT_NEEDED ----
# The HAP ships bare-name libraries only, and the loader resolves DT_NEEDED
# verbatim, so libfreetype.so.6 has to become libfreetype.so.
echo "[STEP 8] normalising DT_NEEDED"
PATCHELF_BIN="$(command -v patchelf || true)"
if [ -z "${PATCHELF_BIN}" ]; then
    echo "[WARN] patchelf not installed; DT_NEEDED left unchanged"
else
    fixed=0
    for so in "${FF_PREFIX_LIB}"/*.so; do
        [ -f "$so" ] || continue
        while read -r soname; do
            [ -z "$soname" ] && continue
            stripped="$(echo "$soname" | sed -E 's/\.so\.[0-9].*/.so/')"
            if [ "$stripped" != "$soname" ]; then
                "${PATCHELF_BIN}" --replace-needed "$soname" "$stripped" "$so" 2>/dev/null \
                    && fixed=$((fixed+1))
            fi
        done < <("${OHOS_LLVM_BIN}/llvm-readelf" -d "$so" 2>/dev/null \
                 | grep NEEDED | awk -F'[' '{print $2}' | awk -F']' '{print $1}' \
                 | grep -E '\.so\.[0-9]')
        "${PATCHELF_BIN}" --remove-needed libc.so "$so" 2>/dev/null || true
    done
    echo "[OK] ${fixed} versioned DT_NEEDED entries rewritten"
fi

echo "=== [build-firefox] ${OHOS_ABI} done ==="
