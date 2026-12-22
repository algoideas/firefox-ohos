#!/bin/bash
# scripts/rebuild-libxul.sh — relink libxul.so with the mozglue archive
#
# Usage: bash scripts/rebuild-libxul.sh
#
# mach's incremental build of toolkit/library does not pull in libmozglue.a and
# leaves a number of weak undefined symbols (moz_xmalloc, MutexImpl,
# ConditionVariable, ...) unresolved.  In an ELF shared object a weak reference
# does not pull archive members, so those GOT entries stay 0 and the first
# static initialiser that calls one crashes at address 0.
#
# This script:
#   1. rebuilds the object files that the relink depends on
#   2. packs libmozglue.a from the mozglue/memory/mfbt/fmt objects
#   3. adds it to STATIC_LIBS in both backend.mk files that drive the link
#   4. emits a -Wl,-u,<sym> block for every weak undefined symbol that the
#      archive can satisfy
#   5. relinks, verifies that none remain, strips, and installs
#
# The list of forced symbols is cached in the object directory: recomputing it
# from the current libxul.so would come up empty once the fix has taken effect
# and the next relink would silently regress.

set -e
set -o pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=scripts/env.sh
source "${SCRIPT_DIR}/env.sh"

FF_SRC="${FF_DEPS}/firefox"
OBJDIR="${FF_MOZ_OBJDIR}"
cd "${FF_SRC}"

export MOZ_NODE_PATH="${MOZ_NODE_PATH:-$(command -v node || echo /usr/bin/node)}"
export PATH="${OHOS_LLVM_BIN}:${PATH}"

echo "=== [1/6] incremental build ==="
# toolkit/library only relinks; its inputs must be listed explicitly because
# mach does not rebuild them transitively:
#   xpcom/io        nsDirectoryService.cpp (BinaryPath.h)
#   toolkit/xre     nsAppRunner.cpp (BinaryPath.h)
#   widget/gtk      FFXBridgeGlue.cpp
#   gfx/webrender_bindings, gfx/gl   EGL compositor and GL context ownership
#   dom/base, layout/xul             focus manager and popup manager
#   uriloader/exthandler, docshell/base  download handling and modal pickers
# --allow-subdirectory-build is required: without it mach silently does
# nothing for a subdirectory target and reports success.
./mach build xpcom/io mozglue widget/gtk gfx/webrender_bindings gfx/gl \
    toolkit/xre dom/base layout/xul uriloader/exthandler docshell/base \
    toolkit/library --allow-subdirectory-build 2>&1 | tail -5

echo "=== [2/6] packing libmozglue.a ==="
# Both backend.mk files need the archive: toolkit/library/build/backend.mk
# drives the libxul_s.a static library, toolkit/library/backend.mk drives the
# libxul.so link.
BACKEND_MK="${OBJDIR}/toolkit/library/build/backend.mk"
BACKEND_MK_SO="${OBJDIR}/toolkit/library/backend.mk"
MOZGLUE_A="${OBJDIR}/mozglue/build/libmozglue.a"
WORK_DIR=$(mktemp -d)
trap 'rm -rf "${WORK_DIR}"' EXIT

for d in mozglue memory mfbt third_party/fmt; do
    find "${OBJDIR}/${d}" -name "*.o" -exec cp {} "${WORK_DIR}/" \; 2>/dev/null || true
done
cd "${WORK_DIR}"
i=0
for f in Unified_cpp_*.o; do
    [ -f "$f" ] || continue
    mv "$f" "u${i}_${f}"
    i=$((i+1))
done
if ls *.o >/dev/null 2>&1; then
    "${AR}" rcs "${MOZGLUE_A}" *.o
    echo "[OK] libmozglue.a: $(stat -c %s "${MOZGLUE_A}") bytes"
fi
cd "${FF_SRC}"

inject_mozglue() {
    local mk="$1"
    grep -q "mozglue/build/libmozglue.a" "$mk" && return 0
    sed -i '/^STATIC_LIBS += $(DEPTH)\/js\/src\/build\/libjs_static\.a/a STATIC_LIBS += $(DEPTH)/mozglue/build/libmozglue.a' "$mk" 2>/dev/null \
        || sed -i '/STATIC_LIBS.*libjs_static\.a/a STATIC_LIBS += $(DEPTH)/mozglue/build/libmozglue.a' "$mk"
}
inject_mozglue "${BACKEND_MK}"
inject_mozglue "${BACKEND_MK_SO}"
echo "[OK] libmozglue.a added to STATIC_LIBS"

apply_undef_block() {
    local mk
    for mk in "${BACKEND_MK}" "${BACKEND_MK_SO}"; do
        sed -i '/# OHOS-FFX weak-undef force-link BEGIN/,/# OHOS-FFX weak-undef force-link END/d' "${mk}"
        {
            echo "# OHOS-FFX weak-undef force-link BEGIN"
            local flags="" n=0
            while read -r sym; do
                [ -z "${sym}" ] && continue
                flags+=" -Wl,-u,${sym}"
                n=$((n+1))
                if [ $((n % 16)) -eq 0 ]; then
                    echo "COMPUTED_LDFLAGS +=${flags}"
                    flags=""
                fi
            done < "${WORK_DIR}/undef-force.list"
            [ -n "${flags}" ] && echo "COMPUTED_LDFLAGS +=${flags}"
            echo "# OHOS-FFX weak-undef force-link END"
        } >> "${mk}"
    done
    echo "[OK] -Wl,-u for $(grep -c . "${WORK_DIR}/undef-force.list") weak undefined symbols"
}

"${NM}" "${MOZGLUE_A}" 2>/dev/null | awk '$2 ~ /^[A-TV-Za-tv-z]$/ {print $3}' | sort -u \
    > "${WORK_DIR}/archive-defs.txt"

FORCE_LIST="${OBJDIR}/.ohos-weak-undef-force.list"
if [ ! -s "${FORCE_LIST}" ]; then
    XUL_PREV="${OBJDIR}/dist/bin/libxul.so"
    if [ -f "${XUL_PREV}" ]; then
        "${NM}" -D "${XUL_PREV}" 2>/dev/null | awk '$1=="w" {print $2}' | sort \
            > "${WORK_DIR}/weak-undef.txt"
    else
        : > "${WORK_DIR}/weak-undef.txt"
    fi
    comm -12 "${WORK_DIR}/weak-undef.txt" "${WORK_DIR}/archive-defs.txt" > "${FORCE_LIST}"
    echo "[INFO] computed force list: $(wc -l < "${FORCE_LIST}") symbols (cached)"
fi
cp -f "${FORCE_LIST}" "${WORK_DIR}/undef-force.list"
apply_undef_block

echo "=== [3/6] relinking libxul.so ==="
./mach build toolkit/library --allow-subdirectory-build 2>&1 | tail -5
# mach regenerates backend.mk on some builds; reapply and link again if the
# injected blocks disappeared.
if ! grep -q "weak-undef force-link END" "${BACKEND_MK}" \
   || ! grep -q "mozglue/build/libmozglue.a" "${BACKEND_MK}"; then
    echo "[WARN] backend.mk regenerated, reapplying and relinking"
    inject_mozglue "${BACKEND_MK}"
    apply_undef_block
    ./mach build toolkit/library --allow-subdirectory-build 2>&1 | tail -5
fi

echo "=== [4/6] verifying ==="
XUL="${OBJDIR}/dist/bin/libxul.so"
"${NM}" -D "$XUL" 2>/dev/null | grep FirefoxOHOS || true
"${NM}" -D "$XUL" 2>/dev/null | awk '$1=="w" {print $2}' | sort > "${WORK_DIR}/weak-after.txt"
REMAIN=$(comm -12 "${WORK_DIR}/weak-after.txt" "${WORK_DIR}/archive-defs.txt" | wc -l)
if [ "${REMAIN}" -ne 0 ]; then
    echo "[FAIL] ${REMAIN} weak undefined symbols still resolvable from the archive:" >&2
    comm -12 "${WORK_DIR}/weak-after.txt" "${WORK_DIR}/archive-defs.txt" | head -10 >&2
    exit 1
fi
echo "[OK] all archive-resolvable weak undefined symbols are resolved"

echo "=== [5/6] installing ==="
# Keep the unstripped copy for crash symbolisation before stripping in place.
cp -f "$XUL" "${OBJDIR}/dist/bin/libxul.unstripped.so"
"${STRIP}" --strip-debug --strip-unneeded "$XUL" 2>/dev/null || true
cp -f "$XUL" "${FF_PREFIX_LIB}/libxul.so"
echo "[OK] ${FF_PREFIX_LIB}/libxul.so: $(stat -c %s "${FF_PREFIX_LIB}/libxul.so") bytes"

echo "=== [6/6] normalising DT_NEEDED ==="
PATCHELF_BIN="$(command -v patchelf || true)"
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
echo "[OK] ${fixed} DT_NEEDED entries rewritten"

echo "=== relink done ==="
