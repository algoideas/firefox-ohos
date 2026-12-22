#!/bin/bash
# scripts/build-gtk3.sh — cross-compile GTK3 (atk + gtk+-3.24.38) for OpenHarmony
#
# Usage: bash scripts/build-gtk3.sh
#
# Prerequisite: the base stack from scripts/build-base.sh must be installed in
# ${FF_PREFIX} (glib, cairo, pango, gdk-pixbuf, epoxy, freetype, fontconfig).
#
# Output: libatk-1.0.so, libgtk-3.so and libgdk-3.so in ${FF_PREFIX}/lib.

set -e
set -o pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=scripts/env.sh
source "${SCRIPT_DIR}/env.sh"

GTK_SRC="${FF_DEPS}/gtk3"
ATK_SRC="${FF_DEPS}/atk"
BUILD_DIR="${FF_BUILD}"
CROSS="${FF_CROSS_FILE}"
JOBS="${FF_JOBS}"

mkdir -p "${BUILD_DIR}"

# ---- host wrappers for glib code generators ----
# The glib tools installed into the prefix (glib-compile-schemas and friends)
# are OpenHarmony ELF binaries and cannot run on the build host.  They only
# produce C code and data (gschema containers, gresource bundles, marshal and
# enum sources) that is independent of the target architecture, so replace
# them with wrappers that forward to the host tools of the same name.
# meson's gnome module locates them through absolute paths in glib-2.0.pc
# (glib_mkenums, glib_genmarshal, ${bindir}/glib-compile-schemas), so a PATH
# shim is not enough: the files in ${FF_PREFIX}/bin must be replaced.
wrap_glib_host_tools() {
    local tool host_tool tdir="${FF_PREFIX}/bin"
    for tool in glib-compile-resources glib-compile-schemas glib-genmarshal \
                glib-gettextize glib-mkenums gobject-query; do
        host_tool="$(command -v "${tool}" 2>/dev/null || true)"
        [ -n "${host_tool}" ] || continue
        [ -e "${tdir}/${tool}" ] || continue
        # already a wrapper (starts with a shebang) -> keep it
        if [ "$(head -c 2 "${tdir}/${tool}" 2>/dev/null)" = '#!' ]; then
            continue
        fi
        mv -f "${tdir}/${tool}" "${tdir}/${tool}.ohos"
        printf '#!/bin/sh\nexec %s "$@"\n' "${host_tool}" > "${tdir}/${tool}"
        chmod +x "${tdir}/${tool}"
    done
}
wrap_glib_host_tools

# gtk3 carries the OpenHarmony GDK backend; apply its series before building.
apply_dep_patches gtk3 || { echo "[ERROR] gtk3 patches failed" >&2; exit 1; }

# gtk3 declares proxy-libintl as a wrap fallback; stage it locally so meson
# never downloads anything.
stage_subproject() {
    local dep="$1" dest="$2"
    [ -d "${FF_DEPS}/${dep}" ] || { echo "[ERROR] missing deps/src/${dep}" >&2; return 1; }
    rm -rf "${dest}"
    mkdir -p "$(dirname "${dest}")"
    cp -a "${FF_DEPS}/${dep}" "${dest}"
}
stage_subproject proxy-libintl "${GTK_SRC}/subprojects/proxy-libintl-0.5"

echo "=== [build-gtk3] prefix=${FF_PREFIX} ==="
echo "=== [build-gtk3] cross =${CROSS} ==="

meson_cross() {
    local src="$1" bdir="$2"; shift 2
    echo ">>> meson: ${bdir}"
    rm -rf "${BUILD_DIR}/${bdir}"
    meson setup "${BUILD_DIR}/${bdir}" "${src}" \
        --prefix="${FF_PREFIX}" \
        --cross-file="${CROSS}" \
        --default-library=shared \
        --buildtype=debugoptimized \
        --wrap-mode=nodownload \
        "$@" 2>&1 | tail -15
    ninja -C "${BUILD_DIR}/${bdir}" -j"${JOBS}" 2>&1 | tail -10
    ninja -C "${BUILD_DIR}/${bdir}" install 2>&1 | tail -10
}

# ---- 1. atk 2.38.0 ----
[ -d "${ATK_SRC}" ] || { echo "[ERROR] atk sources missing: ${ATK_SRC}" >&2; exit 1; }
echo "=== [1] atk 2.38.0 ==="
meson_cross "${ATK_SRC}" atk \
    -Ddocs=false \
    -Dintrospection=false
echo "[OK] atk -> ${FF_PREFIX}/lib/libatk-1.0.so"

# ---- 2. GTK3 3.24.38 with the OpenHarmony backend ----
[ -d "${GTK_SRC}" ] || { echo "[ERROR] GTK3 sources missing: ${GTK_SRC}" >&2; exit 1; }
echo "=== [2] gtk+-3.24.38 (with OpenHarmony backend) ==="
meson_cross "${GTK_SRC}" gtk3 \
    -Dx11_backend=false \
    -Dwayland_backend=false \
    -Dbroadway_backend=false \
    -Dquartz_backend=false \
    -Dwin32_backend=false \
    -Dohos_backend=true \
    -Dohos_native_include="${OHOS_SYSROOT}/usr/include" \
    -Dprint_backends='file' \
    -Dcolord=no \
    -Dxinerama=no \
    -Dcloudproviders=false \
    -Dprofiler=false \
    -Dtracker3=false \
    -Dintrospection=false \
    -Dgtk_doc=false \
    -Dman=false \
    -Ddemos=false \
    -Dexamples=false \
    -Dtests=false
echo "[OK] gtk+-3.0 -> ${FF_PREFIX}/lib/libgtk-3.so"

# ---- 3. verify ----
echo ""
echo "=== artefacts ==="
for pc in atk gtk+-3.0; do
    f="${FF_PREFIX}/lib/pkgconfig/${pc}.pc"
    [ -f "$f" ] && echo "OK: ${pc}.pc" || { echo "MISSING: ${pc}.pc" >&2; exit 1; }
done
for so in libatk-1.0.so libgtk-3.so libgdk-3.so; do
    f="${FF_PREFIX}/lib/${so}"
    [ -f "$f" ] && echo "OK: ${so}" || { echo "MISSING: ${so}" >&2; exit 1; }
done

echo ""
echo "=== [build-gtk3] done ==="
