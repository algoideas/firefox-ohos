#!/bin/bash
# scripts/build-base.sh — cross-compile the base dependency stack for OpenHarmony
#
# Usage:
#   bash scripts/build-base.sh                 # build what is missing (idempotent)
#   bash scripts/build-base.sh --rebuild       # rebuild everything
#   bash scripts/build-base.sh glib cairo ...  # only the named libraries
#   OHOS_ABI=x86_64 bash scripts/build-base.sh
#
# Sources come from deps/src/<name>/ (populated by scripts/fetch-deps.py).
# Output goes to ${FF_PREFIX} (default build/prefix/<abi>).
# Build directories live under ${FF_BUILD}/<lib> (default build/obj/<abi>).
#
# Build order (dependencies first):
#   zlib -> libffi -> expat -> glib -> pixman -> libpng -> freetype -> fontconfig
#   -> cairo -> fribidi -> harfbuzz -> pango -> libjpeg-turbo -> libtiff
#   -> gdk-pixbuf (png/jpeg/tiff builtin loaders) -> graphene -> libepoxy -> openssl
#
# GTK3 and atk are built by scripts/build-gtk3.sh; FFmpeg by
# scripts/build-ffmpeg.sh.

set -e
set -o pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=scripts/env.sh
source "${SCRIPT_DIR}/env.sh"

TP="${FF_DEPS}"
PREFIX="${FF_PREFIX}"
BUILD="${FF_BUILD}"
CROSS="${FF_CROSS_FILE}"
JOBS="${FF_JOBS}"

# ---- cross-compilation environment ----
# autotools' config.sub does not know *-linux-ohos, so the canonical
# aarch64-linux is used for --host; the real target is decided by CC, __OHOS__
# and the sysroot.
case "${OHOS_ARCH}" in
    aarch64) AUTOTOOLS_HOST="aarch64-linux"; OPENSSL_TARGET="linux-aarch64" ;;
    x86_64)  AUTOTOOLS_HOST="x86_64-linux";  OPENSSL_TARGET="linux-x86_64" ;;
    *) echo "[ERROR] unsupported OHOS_ARCH=${OHOS_ARCH}" >&2; exit 1 ;;
esac

export CFLAGS="-DOHOS_PLATFORM -D__OHOS__=1 --target=${OHOS_HOST} -fPIC --sysroot=${OHOS_SYSROOT} -O2 -g"
export CXXFLAGS="${CFLAGS}"
export LDFLAGS="--target=${OHOS_HOST} --sysroot=${OHOS_SYSROOT} -L${PREFIX}/lib -Wl,-rpath-link,${PREFIX}/lib -Wl,-rpath-link,${OHOS_SYSROOT}/usr/lib/${OHOS_HOST}"

mkdir -p "${PREFIX}/lib/pkgconfig" "${BUILD}"

# ---- meson subprojects ----
# glib and gtk3 declare build-time dependencies through meson wrap files.
# The tarballs are fetched separately (see deps/manifest.toml); copy them into
# the subprojects/ directory so meson never has to reach the network.
stage_subproject() {
    local dep="$1" dest="$2"
    [ -d "${TP}/${dep}" ] || { echo "[ERROR] missing deps/src/${dep}" >&2; return 1; }
    mkdir -p "$(dirname "${dest}")"
    rm -rf "${dest}"
    cp -a "${TP}/${dep}" "${dest}"
}

stage_glib_subprojects() {
    local sp="${TP}/glib/subprojects"
    stage_subproject pcre2 "${sp}/pcre2-10.46"
    # the upstream tarball ships no meson.build; the wrapdb patch supplies it
    cp -f "${TP}/pcre2-meson-patch/meson.build" \
          "${TP}/pcre2-meson-patch/meson_options.txt" \
          "${TP}/pcre2-meson-patch/LICENSE.build" \
          "${sp}/pcre2-10.46/"
    stage_subproject proxy-libintl "${sp}/proxy-libintl-0.5"
    # gvdb is already bundled inside the glib tarball (subprojects/gvdb)
}

stage_gtk3_subprojects() {
    local sp="${TP}/gtk3/subprojects"
    stage_subproject proxy-libintl "${sp}/proxy-libintl-0.5"
}

# ---- source tree hygiene ----
# Remove in-tree build leftovers so they cannot leak into out-of-tree builds.
# Only generic artefacts are removed; distribution files stay untouched.
for d in "${TP}"/*/; do
    [ -d "${d}" ] || continue
    ( cd "${d}" && rm -rf .libs .deps config.log config.status \
        && find . -maxdepth 1 \( -name '*.o' -o -name '*.lo' -o -name '*.la' \) -exec rm -f {} + ) 2>/dev/null || true
done

# ---- idempotency: one stamp per built library ----
STAMP_DIR="${BUILD}/.base-stamps"
mkdir -p "${STAMP_DIR}"
REBUILD=""
WANT=()
for a in "$@"; do
    if [ "$a" = "--rebuild" ]; then REBUILD="--rebuild"; else WANT+=("$a"); fi
done
[ ${#WANT[@]} -eq 0 ] && WANT=(zlib libffi expat glib pixman libpng freetype fontconfig \
    cairo fribidi harfbuzz pango libjpeg libtiff gdk-pixbuf graphene epoxy openssl)
for lib in "${WANT[@]}"; do
    [ "${REBUILD}" = "--rebuild" ] && rm -f "${STAMP_DIR}/${lib}.stamp"
done
lib_done()  { [ -f "${STAMP_DIR}/$1.stamp" ]; }
mark_done() { date +%s > "${STAMP_DIR}/$1.stamp"; }

# ---- builders (all out-of-tree) ----
meson_build() {
    local src="$1" bdir="$2"; shift 2
    echo ">>> meson: ${bdir}"
    # The build directory must be wiped: meson setup on an already configured
    # directory is a no-op, so dependency paths baked into an old plan (for
    # example a previous PREFIX in a .pc file) would keep taking effect.
    rm -rf "${BUILD}/${bdir}"
    meson setup "${BUILD}/${bdir}" "${TP}/${src}" \
        --prefix="${PREFIX}" \
        --cross-file="${CROSS}" \
        --default-library=shared \
        --buildtype=debugoptimized \
        --wrap-mode=nodownload \
        "$@" 2>&1 | tail -8
    ninja -C "${BUILD}/${bdir}" -j"${JOBS}" 2>&1 | tail -5
    ninja -C "${BUILD}/${bdir}" install 2>&1 | tail -5
}

cmake_build() {
    local src="$1" bdir="$2"; shift 2
    echo ">>> cmake: ${bdir}"
    rm -rf "${BUILD}/${bdir}"
    cmake -B "${BUILD}/${bdir}" -S "${TP}/${src}" \
        -DCMAKE_SYSTEM_NAME=Linux \
        -DCMAKE_SYSTEM_PROCESSOR="${OHOS_ARCH}" \
        -DCMAKE_C_COMPILER="${CC}" \
        -DCMAKE_CXX_COMPILER="${CXX}" \
        -DCMAKE_AR="${AR}" -DCMAKE_RANLIB="${RANLIB}" \
        -DCMAKE_SYSROOT="${OHOS_SYSROOT}" \
        -DCMAKE_INSTALL_PREFIX="${PREFIX}" \
        -DCMAKE_C_FLAGS="${CFLAGS}" -DCMAKE_CXX_FLAGS="${CXXFLAGS}" \
        -DCMAKE_FIND_ROOT_PATH="${PREFIX};${OHOS_SYSROOT}" \
        -DCMAKE_FIND_ROOT_PATH_MODE_PROGRAM=NEVER \
        -DCMAKE_FIND_ROOT_PATH_MODE_LIBRARY=ONLY \
        -DCMAKE_FIND_ROOT_PATH_MODE_INCLUDE=ONLY \
        -DBUILD_SHARED_LIBS=ON \
        "$@" 2>&1 | tail -5
    cmake --build "${BUILD}/${bdir}" -j"${JOBS}" 2>&1 | tail -5
    cmake --install "${BUILD}/${bdir}" 2>&1 | tail -3
}

autotools_build() {
    local src="$1" bdir="$2"; shift 2
    echo ">>> autotools: ${bdir} (out-of-tree -> ${BUILD}/${bdir})"
    rm -rf "${BUILD}/${bdir}"
    mkdir -p "${BUILD}/${bdir}"
    cd "${BUILD}/${bdir}"
    # libpng's link rule references the version scripts by relative path
    # (libpng.vers / libpng.sym); copy them into the build directory.
    [ -f "${TP}/${src}/libpng.vers" ] && \
        cp -f "${TP}/${src}/libpng.vers" "${TP}/${src}/libpng.sym" . 2>/dev/null
    if [ -f "${TP}/${src}/autogen.sh" ] && [ ! -f "${TP}/${src}/configure" ]; then
        ( cd "${TP}/${src}" && NOCONFIGURE=1 ./autogen.sh 2>&1 | tail -3 )
    fi
    # These functions are called as `f || FAILED+=(lib)`, which disables
    # `set -e` inside them, so every step has to be checked explicitly.
    "${TP}/${src}/configure" \
        --host="${AUTOTOOLS_HOST}" \
        --prefix="${PREFIX}" \
        --enable-shared --disable-static \
        CC="${CC}" CXX="${CXX}" AR="${AR}" RANLIB="${RANLIB}" STRIP="${STRIP}" \
        PKG_CONFIG="$(command -v pkg-config)" \
        PKG_CONFIG_PATH="${PREFIX}/lib/pkgconfig" \
        CPPFLAGS="${CFLAGS} -I${PREFIX}/include" \
        CFLAGS="${CFLAGS} -I${PREFIX}/include" \
        CXXFLAGS="${CXXFLAGS} -I${PREFIX}/include" \
        LDFLAGS="${LDFLAGS} -L${PREFIX}/lib" \
        "$@" 2>&1 | tail -8 || { echo "[ERROR] ${bdir} configure failed" >&2; return 1; }
    # recursive Makefiles (fontconfig) race under high parallelism: use -j1
    make -j1 2>&1 | tail -5 || { echo "[ERROR] ${bdir} make failed" >&2; return 1; }
    make install 2>&1 | tail -5 || { echo "[ERROR] ${bdir} make install failed" >&2; return 1; }
    cd - >/dev/null
    return 0
}

# ===== 1. zlib =====
build_zlib() {
    lib_done zlib && { echo "[skip] zlib"; return; }
    echo "=== [1/18] zlib ==="
    local bdir="${BUILD}/zlib"
    rm -rf "${bdir}" "${PREFIX}/lib/libz.so.1" "${PREFIX}/lib/libz.so"
    mkdir -p "${bdir}"
    (
        set -e
        cd "${bdir}"
        # The motley configure script does not recognise an OHOS host and
        # silently ignores --shared (SHAREDLIB stays empty, only libz.a is
        # produced), so the shared library is linked from the archive members.
        "${TP}/zlib/configure" --prefix="${PREFIX}" --static \
            CC="${CC}" CFLAGS="${CFLAGS}" AR="${AR}" RANLIB="${RANLIB}" 2>&1 | tail -2
        make -j"${JOBS}" 2>&1 | tail -3
        make install 2>&1 | tail -2
        # Link libz.so.1 from the archive members.  A *.o glob over the build
        # directory would pull in the example/minigzip main() and fail with
        # duplicate symbols, so extract into a clean directory first.
        rm -rf zobj && mkdir zobj
        ( cd zobj && "${AR}" x ../libz.a )
        "${CC}" ${CFLAGS} -shared -Wl,-soname,libz.so.1 -o libz.so.1 zobj/*.o \
            || { echo "[ERROR] libz shared link failed" >&2; exit 1; }
        cp -f libz.so.1 "${PREFIX}/lib/libz.so.1"
        ln -sf libz.so.1 "${PREFIX}/lib/libz.so"
    ) || { echo "[ERROR] zlib build failed" >&2; return 1; }
    cat > "${PREFIX}/lib/pkgconfig/zlib.pc" <<EOF
prefix=${PREFIX}
exec_prefix=\${prefix}
libdir=\${exec_prefix}/lib
includedir=\${prefix}/include

Name: zlib
Description: zlib compression library
Version: 1.3.2
Requires:
Libs: -L\${libdir} -lz
Cflags: -I\${includedir}
EOF
    mark_done zlib
    echo "[OK] zlib"
}

# ===== 2. libffi (glib dependency) =====
build_libffi() {
    lib_done libffi && { echo "[skip] libffi"; return; }
    apply_dep_patches libffi || { echo "[ERROR] libffi patches failed" >&2; return 1; }
    echo "=== [2/18] libffi ==="
    # Remove generated headers left in the source tree: libffi's AM_CPPFLAGS
    # lists top_srcdir/include before top_builddir/include, so a stale
    # ffitarget.h would shadow the one configure generates for this target.
    rm -f "${TP}/libffi/include/ffitarget.h" "${TP}/libffi/include/ffi.h"
    autotools_build libffi libffi \
        --disable-builddir --disable-docs --enable-purify-safety \
        || { echo "[ERROR] libffi build failed" >&2; return 1; }
    mark_done libffi
    echo "[OK] libffi"
}

# ===== 3. expat (glib/gio dependency; CMakeLists lives in expat/) =====
build_expat() {
    lib_done expat && { echo "[skip] expat"; return; }
    echo "=== [3/18] expat ==="
    cmake_build expat/expat expat \
        -DEXPAT_BUILD_TESTS=OFF -DEXPAT_BUILD_EXAMPLES=OFF \
        -DEXPAT_BUILD_TOOLS=OFF -DEXPAT_SHARED_LIBS=ON \
        || { echo "[ERROR] expat build failed" >&2; return 1; }
    mark_done expat
    echo "[OK] expat"
}

# ===== 4. glib =====
build_glib() {
    lib_done glib && { echo "[skip] glib"; return; }
    apply_dep_patches glib || { echo "[ERROR] glib patches failed" >&2; return 1; }
    echo "=== [4/18] glib ==="
    stage_glib_subprojects
    meson_build glib glib \
        -Dtests=false -Dglib_assert=false -Dglib_checks=false \
        -Dselinux=disabled -Dxattr=false \
        -Dlibmount=disabled -Dlibelf=disabled \
        -Dnls=disabled -Doss_fuzz=disabled \
        -Ddocumentation=false -Dman=false \
        -Dsysprof=disabled \
        || { echo "[ERROR] glib build failed" >&2; return 1; }
    mark_done glib
    echo "[OK] glib"
}

# ===== 5. pixman (cairo dependency) =====
build_pixman() {
    lib_done pixman && { echo "[skip] pixman"; return; }
    echo "=== [5/18] pixman ==="
    meson_build pixman pixman \
        -Dtests=disabled -Ddemos=disabled -Dgtk=disabled -Dlibpng=disabled \
        || { echo "[ERROR] pixman build failed" >&2; return 1; }
    mark_done pixman
    echo "[OK] pixman"
}

# ===== 6. libpng (freetype/gdk-pixbuf dependency) =====
build_libpng() {
    lib_done libpng && { echo "[skip] libpng"; return; }
    apply_dep_patches libpng || { echo "[ERROR] libpng patches failed" >&2; return 1; }
    echo "=== [6/18] libpng ==="
    autotools_build libpng libpng \
        --disable-tools \
        || { echo "[ERROR] libpng build failed" >&2; return 1; }
    mark_done libpng
    echo "[OK] libpng"
}

# ===== 7. freetype (with PNG and zlib support) =====
build_freetype() {
    lib_done freetype && { echo "[skip] freetype"; return; }
    echo "=== [7/18] freetype ==="
    # Clear in-tree build leftovers: a config.mk from an earlier in-tree build
    # embeds the old compiler and PREFIX and would poison the out-of-tree
    # build.  The top-level Makefile is a distribution file and must stay.
    ( cd "${TP}/freetype" && rm -rf config.mk config.h config.log \
        config.status ftconfig.h ftoptions.h ftmodule.h .libs .deps *.o *.lo *.la )
    autotools_build freetype freetype \
        --with-harfbuzz=no --with-bzip2=no --with-png=yes --with-zlib=yes \
        --without-docs \
        || { echo "[ERROR] freetype build failed" >&2; return 1; }
    mark_done freetype
    echo "[OK] freetype"
}

# ===== 8. fontconfig =====
build_fontconfig() {
    lib_done fontconfig && { echo "[skip] fontconfig"; return; }
    echo "=== [8/18] fontconfig ==="
    # fontconfig 2.18 ships a meson build that cross-compiles cleanly; the
    # autotools one needs a locally generated test/Makefile.in.
    meson_build fontconfig fontconfig \
        -Ddoc=disabled -Dnls=disabled -Dtests=disabled -Dtools=disabled \
        -Dcache-build=disabled -Dxml-backend=expat \
        || { echo "[ERROR] fontconfig build failed" >&2; return 1; }
    mark_done fontconfig
    echo "[OK] fontconfig"
}

# ===== 9. cairo (with gobject bindings; no X11/Wayland) =====
build_cairo() {
    lib_done cairo && { echo "[skip] cairo"; return; }
    echo "=== [9/18] cairo ==="
    meson_build cairo cairo \
        -Dtests=disabled -Dxcb=disabled -Dxlib=disabled \
        -Dtee=disabled \
        -Dzlib=enabled -Dpng=enabled -Dfreetype=enabled -Dfontconfig=enabled \
        -Dglib=enabled \
        || { echo "[ERROR] cairo build failed" >&2; return 1; }
    mark_done cairo
    echo "[OK] cairo"
}

# ===== 10. fribidi (pango dependency) =====
build_fribidi() {
    lib_done fribidi && { echo "[skip] fribidi"; return; }
    apply_dep_patches fribidi || { echo "[ERROR] fribidi patches failed" >&2; return 1; }
    echo "=== [10/18] fribidi ==="
    meson_build fribidi fribidi \
        -Dtests=false -Ddocs=false -Dbin=false \
        || { echo "[ERROR] fribidi build failed" >&2; return 1; }
    mark_done fribidi
    echo "[OK] fribidi"
}

# ===== 11. harfbuzz (14.x ships core/vector/raster/gpu/subset libraries) =====
build_harfbuzz() {
    lib_done harfbuzz && { echo "[skip] harfbuzz"; return; }
    apply_dep_patches harfbuzz || { echo "[ERROR] harfbuzz patches failed" >&2; return 1; }
    echo "=== [11/18] harfbuzz ==="
    meson_build harfbuzz harfbuzz \
        -Dtests=disabled -Ddocs=disabled -Dbenchmark=disabled \
        -Dcairo=enabled -Dfreetype=enabled \
        -Dicu=disabled -Dgobject=enabled -Dintrospection=disabled \
        -Dgraphite2=disabled -Dglib=enabled -Dchafa=disabled \
        || { echo "[ERROR] harfbuzz build failed" >&2; return 1; }
    mark_done harfbuzz
    echo "[OK] harfbuzz"
}

# ===== 12. pango =====
build_pango() {
    lib_done pango && { echo "[skip] pango"; return; }
    apply_dep_patches pango || { echo "[ERROR] pango patches failed" >&2; return 1; }
    echo "=== [12/18] pango ==="
    meson_build pango pango \
        -Dbuild-testsuite=false -Dbuild-examples=false -Dgtk_doc=false \
        -Dfreetype=enabled -Dfontconfig=enabled -Dcairo=enabled \
        -Dintrospection=disabled -Ddocumentation=false -Dman-pages=false \
        || { echo "[ERROR] pango build failed" >&2; return 1; }
    mark_done pango
    echo "[OK] pango"
}

# ===== 13. libjpeg-turbo (gdk-pixbuf jpeg loader) =====
build_libjpeg() {
    lib_done libjpeg && { echo "[skip] libjpeg"; return; }
    echo "=== [13/18] libjpeg-turbo ==="
    cmake_build libjpeg-turbo libjpeg \
        -DENABLE_STATIC=OFF -DBUILD_TESTING=OFF -DENABLE_SHARED=ON \
        || { echo "[ERROR] libjpeg build failed" >&2; return 1; }
    mark_done libjpeg
    echo "[OK] libjpeg"
}

# ===== 14. libtiff (gdk-pixbuf tiff loader) =====
build_libtiff() {
    lib_done libtiff && { echo "[skip] libtiff"; return; }
    echo "=== [14/18] libtiff ==="
    cmake_build libtiff libtiff \
        -DTIFF_BUILD_TESTS=OFF -DTIFF_BUILD_TOOLS=OFF \
        -DTIFF_ENABLE_JPEG=ON -DTIFF_ENABLE_ZLIB=ON \
        || { echo "[ERROR] libtiff build failed" >&2; return 1; }
    mark_done libtiff
    echo "[OK] libtiff"
}

# ===== 15. gdk-pixbuf (png/jpeg/tiff loaders built into the library) =====
build_gdk_pixbuf() {
    lib_done gdk-pixbuf && { echo "[skip] gdk-pixbuf"; return; }
    apply_dep_patches gdk-pixbuf || { echo "[ERROR] gdk-pixbuf patches failed" >&2; return 1; }
    echo "=== [15/18] gdk-pixbuf ==="
    meson_build gdk-pixbuf gdk-pixbuf \
        -Dtests=false -Dinstalled_tests=false -Dintrospection=disabled \
        -Dman=false -Drelocatable=false -Dgio_sniffing=false \
        -Dbuiltin_loaders=png,jpeg,tiff \
        || { echo "[ERROR] gdk-pixbuf build failed" >&2; return 1; }
    mark_done gdk-pixbuf
    echo "[OK] gdk-pixbuf"
}

# ===== 16. graphene (GTK3 3.24 dependency) =====
build_graphene() {
    lib_done graphene && { echo "[skip] graphene"; return; }
    echo "=== [16/18] graphene ==="
    meson_build graphene graphene \
        -Dtests=false -Dintrospection=disabled -Dgtk_doc=false \
        || { echo "[ERROR] graphene build failed" >&2; return 1; }
    mark_done graphene
    echo "[OK] graphene"
}

# ===== 17. libepoxy (GTK3 EGL path) =====
build_epoxy() {
    lib_done epoxy && { echo "[skip] epoxy"; return; }
    echo "=== [17/18] libepoxy ==="
    meson_build libepoxy libepoxy \
        -Dtests=false -Dglx=no -Degl=yes -Dx11=false \
        || { echo "[ERROR] epoxy build failed" >&2; return 1; }
    mark_done epoxy
    echo "[OK] epoxy"
}

# ===== 18. openssl (libcrypto + libssl only) =====
build_openssl() {
    lib_done openssl && { echo "[skip] openssl"; return; }
    echo "=== [18/18] openssl ==="
    local bdir="${BUILD}/openssl"
    rm -rf "${bdir}" "${PREFIX}/lib64"
    mkdir -p "${bdir}"
    (
        cd "${bdir}"
        # OpenHarmony is Linux-based, so linux-<arch> is the right target.
        # The cross compiler has to be passed through the environment or
        # Configure falls back to the host gcc.  Do not add
        # -fvisibility=hidden: OpenSSL controls exports with version scripts.
        CC="${CC}" AR="${AR}" RANLIB="${RANLIB}" LD="${LD}" \
        CFLAGS="${CFLAGS} -fPIC" LDFLAGS="${LDFLAGS}" \
        "${TP}/openssl/Configure" "${OPENSSL_TARGET}" \
            --prefix="${PREFIX}" \
            --libdir="${PREFIX}/lib" \
            --openssldir="${PREFIX}/ssl" \
            -D__OHOS__=1 \
            --sysroot="${OHOS_SYSROOT}" \
            -fPIC \
            shared no-tests no-ssl3 no-comp 2>&1 | tail -3
        # providers/legacy.so races with libcrypto under high parallelism
        make build_libs 2>&1 | tail -3
        make install_sw || true
        make install_ssldirs || true
        # x86_64 targets install into lib64 by default; fold it into lib
        if [ -d "${PREFIX}/lib64" ]; then
            cp -af "${PREFIX}/lib64/." "${PREFIX}/lib/" 2>/dev/null || true
            rm -rf "${PREFIX}/lib64"
        fi
    )
    # OpenSSL generates .pc files pointing at /usr/local; rewrite them.
    PC_DIR="${PREFIX}/lib/pkgconfig"
    mkdir -p "${PC_DIR}"
    cat > "${PC_DIR}/openssl.pc" <<EOF
prefix=${PREFIX}
exec_prefix=\${prefix}
libdir=\${prefix}/lib
includedir=\${prefix}/include

Name: OpenSSL
Description: Secure Sockets Layer and cryptography libraries and tools
Version: 3.4.3
Requires: libssl libcrypto
EOF
    cat > "${PC_DIR}/libssl.pc" <<EOF
prefix=${PREFIX}
exec_prefix=\${prefix}
libdir=\${prefix}/lib
includedir=\${prefix}/include

Name: OpenSSL-libssl
Description: OpenSSL library (libssl)
Version: 3.4.3
Requires.private: libcrypto
Libs: -L\${libdir} -lssl
Cflags: -I\${includedir}
EOF
    cat > "${PC_DIR}/libcrypto.pc" <<EOF
prefix=${PREFIX}
exec_prefix=\${prefix}
libdir=\${prefix}/lib
includedir=\${prefix}/include
modulesdir=\${libdir}/ossl-modules

Name: OpenSSL-libcrypto
Description: OpenSSL library (libcrypto)
Version: 3.4.3
Libs: -L\${libdir} -lcrypto
Cflags: -I\${includedir}
EOF
    mark_done openssl
    echo "[OK] openssl"
}

# ---- dispatch (fixed dependency order, filtered by WANT) ----
declare -A BUILDERS=(
    [zlib]=build_zlib [libffi]=build_libffi [expat]=build_expat
    [glib]=build_glib [pixman]=build_pixman [libpng]=build_libpng
    [freetype]=build_freetype [fontconfig]=build_fontconfig
    [cairo]=build_cairo [fribidi]=build_fribidi [harfbuzz]=build_harfbuzz
    [pango]=build_pango [libjpeg]=build_libjpeg [libtiff]=build_libtiff
    [gdk-pixbuf]=build_gdk_pixbuf [graphene]=build_graphene
    [epoxy]=build_epoxy [openssl]=build_openssl
)

echo "============================================================"
echo " Base dependency stack"
echo "   OHOS_ABI : ${OHOS_ABI}  (${OHOS_HOST})"
echo "   sources  : ${TP}"
echo "   prefix   : ${PREFIX}"
echo "   targets  : ${WANT[*]}"
echo "============================================================"

FAILED=()
for lib in zlib libffi expat glib pixman libpng freetype fontconfig \
           cairo fribidi harfbuzz pango libjpeg libtiff gdk-pixbuf \
           graphene epoxy openssl; do
    case " ${WANT[*]} " in *" ${lib} "*) ;; *) continue ;; esac
    if [ -z "${BUILDERS[$lib]}" ]; then
        echo "[ERROR] unknown library: ${lib}" >&2; exit 1
    fi
    "${BUILDERS[$lib]}" || FAILED+=("$lib")
done

echo ""
echo "============================================================"
if [ ${#FAILED[@]} -eq 0 ]; then
    echo " Base stack complete — ${#WANT[@]}/18 libraries"
    echo "============================================================"
    ls -1 "${PREFIX}/lib"/*.so.[0-9]* 2>/dev/null | sed 's|.*/|  |' | head -40
else
    echo " [ERROR] build failed: ${FAILED[*]}" >&2
    echo "============================================================" >&2
    exit 1
fi
