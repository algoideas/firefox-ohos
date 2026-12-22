#!/bin/bash
# scripts/env.sh — cross-compilation environment for the OpenHarmony build.
#
# Usage:  source scripts/env.sh
#
# Everything is derived from the location of this script, so the project can
# be cloned anywhere.  Override any of the following before sourcing:
#
#   OHOS_SDK     OpenHarmony native SDK (NDK), i.e. <Sdk>/<api>/native
#   OHOS_ABI     arm64-v8a (default) or x86_64
#   FF_PREFIX    install prefix for the dependency stack
#                (default: build/prefix/<abi>)
#   FF_BUILD     build directory for out-of-tree dependency builds
#                (default: build/obj/<abi>)
#   JOBS         parallel make jobs (default: nproc)
#
# The script also renders native/cross/ohos-<arch>.cross.in into
# build/cross/ and writes the mozconfig for the selected ABI.

# ---- project layout -------------------------------------------------------
FF_OHOS_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
export FF_OHOS_ROOT
export FF_DEPS="${FF_DEPS:-${FF_OHOS_ROOT}/deps/src}"
export FF_PATCHES="${FF_PATCHES:-${FF_OHOS_ROOT}/openharmony/patches}"

# ---- OpenHarmony SDK (NDK) ------------------------------------------------
# Accept either the native directory itself or an SDK root containing one.
if [ -z "${OHOS_SDK:-}" ]; then
    for candidate in \
        "${OHOS_SDK_HOME:-}/18/native" \
        "${OHOS_SDK_HOME:-}/15/native" \
        "${HOME}/tools/openharmony/Sdk/18/native"; do
        if [ -d "${candidate}" ]; then
            OHOS_SDK="${candidate}"
            break
        fi
    done
fi
if [ -z "${OHOS_SDK:-}" ] || [ ! -d "${OHOS_SDK}" ]; then
    echo "[env] OpenHarmony NDK not found." >&2
    echo "[env] Set OHOS_SDK to <Sdk>/<api>/native, e.g." >&2
    echo "[env]   export OHOS_SDK=\$HOME/tools/openharmony/Sdk/18/native" >&2
    return 2 2>/dev/null || exit 2
fi
export OHOS_SDK
export OHOS_SYSROOT="${OHOS_SDK}/sysroot"
export OHOS_LLVM="${OHOS_SDK}/llvm"
export OHOS_LLVM_BIN="${OHOS_LLVM}/bin"

# ---- target ABI -----------------------------------------------------------
export OHOS_ABI="${OHOS_ABI:-arm64-v8a}"
case "${OHOS_ABI}" in
    arm64-v8a)
        export OHOS_ARCH="aarch64"
        export OHOS_HOST="aarch64-linux-ohos"
        export OHOS_CLANG_PREFIX="aarch64-unknown-linux-ohos"
        ;;
    x86_64)
        export OHOS_ARCH="x86_64"
        export OHOS_HOST="x86_64-linux-ohos"
        export OHOS_CLANG_PREFIX="x86_64-unknown-linux-ohos"
        ;;
    *)
        echo "[env] unsupported OHOS_ABI=${OHOS_ABI} (arm64-v8a | x86_64)" >&2
        return 2 2>/dev/null || exit 2
        ;;
esac

# ---- toolchain ------------------------------------------------------------
export CC="${OHOS_LLVM_BIN}/${OHOS_CLANG_PREFIX}-clang"
export CXX="${OHOS_LLVM_BIN}/${OHOS_CLANG_PREFIX}-clang++"
export AR="${OHOS_LLVM_BIN}/llvm-ar"
export NM="${OHOS_LLVM_BIN}/llvm-nm"
export RANLIB="${OHOS_LLVM_BIN}/llvm-ranlib"
export STRIP="${OHOS_LLVM_BIN}/llvm-strip"
export LD="${OHOS_LLVM_BIN}/ld.lld"
export OBJDUMP="${OHOS_LLVM_BIN}/llvm-objdump"
export READELF="${OHOS_LLVM_BIN}/llvm-readelf"

for tool in "${CC}" "${CXX}" "${AR}" "${NM}" "${RANLIB}" "${STRIP}"; do
    if [ ! -x "${tool}" ]; then
        echo "[env] missing toolchain binary: ${tool}" >&2
        return 2 2>/dev/null || exit 2
    fi
done

# ---- output directories ---------------------------------------------------
export FF_PREFIX="${FF_PREFIX:-${FF_OHOS_ROOT}/build/prefix/${OHOS_ABI}}"
export FF_PREFIX_LIB="${FF_PREFIX}/lib"
export FF_PREFIX_INCLUDE="${FF_PREFIX}/include"
export FF_BUILD="${FF_BUILD:-${FF_OHOS_ROOT}/build/obj/${OHOS_ABI}}"
export FF_FFMPEG_PREFIX="${FF_FFMPEG_PREFIX:-${FF_OHOS_ROOT}/build/ffmpeg/${OHOS_ABI}}"
export FF_CROSS_DIR="${FF_OHOS_ROOT}/build/cross"
export FF_JOBS="${JOBS:-$(nproc 2>/dev/null || echo 4)}"
export FF_STAMPS="${FF_BUILD}/.stamps"
export FF_DIST="${FF_OHOS_ROOT}/build/dist"

mkdir -p "${FF_PREFIX_LIB}/pkgconfig" "${FF_PREFIX_INCLUDE}" \
         "${FF_BUILD}" "${FF_CROSS_DIR}" "${FF_STAMPS}"

# ---- pkg-config -----------------------------------------------------------
# Only the cross prefix is searched; the host system must not leak in.
# PKG_CONFIG_SYSROOT_DIR stays unset: the .pc files already carry absolute
# prefix paths, and setting it would double the -I/-L prefixes.
export PKG_CONFIG_LIBDIR="${FF_PREFIX_LIB}/pkgconfig:${FF_PREFIX}/share/pkgconfig:${FF_FFMPEG_PREFIX}/lib/pkgconfig"
export PKG_CONFIG_PATH="${PKG_CONFIG_LIBDIR}"
unset PKG_CONFIG_SYSROOT_DIR
unset PKG_CONFIG_ALLOW_SYSTEM_CFLAGS PKG_CONFIG_ALLOW_SYSTEM_LIBS

# ---- compile and link flags ----------------------------------------------
# CFLAGS/CXXFLAGS deliberately carry no --target/--sysroot: the NDK clang
# wrappers already default to the right target and sysroot, and shell CFLAGS
# leak into cargo host build scripts (which must use the host compiler).
export OHOS_CFLAGS="-DOHOS_PLATFORM -D__OHOS__=1 -fPIC"
export OHOS_CXXFLAGS="${OHOS_CFLAGS}"
export OHOS_LDFLAGS="--target=${OHOS_HOST} --sysroot=${OHOS_SYSROOT} \
-L${FF_PREFIX_LIB} -Wl,-rpath-link,${FF_PREFIX_LIB} \
-Wl,-rpath-link,${OHOS_SYSROOT}/usr/lib/${OHOS_HOST}"

export CFLAGS="${OHOS_CFLAGS} -O2 -g"
export CXXFLAGS="${OHOS_CXXFLAGS} -O2 -g"
export LDFLAGS="${OHOS_LDFLAGS}"

# ---- meson cross file -----------------------------------------------------
# Rendered from the template on every source so the file always matches the
# current SDK and prefix.
render_cross_file() {
    local template="${FF_OHOS_ROOT}/native/cross/ohos-${OHOS_ARCH}.cross.in"
    local output="${FF_CROSS_DIR}/ohos-${OHOS_ARCH}.cross"
    [ -f "${template}" ] || { echo "[env] missing ${template}" >&2; return 1; }
    sed -e "s|@OHOS_SDK@|${OHOS_SDK}|g" \
        -e "s|@SYSROOT@|${OHOS_SYSROOT}|g" \
        -e "s|@PREFIX@|${FF_PREFIX}|g" \
        -e "s|@PKG_CONFIG@|$(command -v pkg-config)|g" \
        "${template}" > "${output}"
    export FF_CROSS_FILE="${output}"
}
render_cross_file

# ---- mozconfig ------------------------------------------------------------
# mozconfig/mozconfig-<abi>.in is rendered with the same substitutions.
render_mozconfig() {
    local template="${FF_OHOS_ROOT}/mozconfig/mozconfig-${OHOS_ABI}.in"
    local output="${FF_CROSS_DIR}/mozconfig-${OHOS_ABI}"
    [ -f "${template}" ] || { echo "[env] missing ${template}" >&2; return 1; }
    sed -e "s|@OHOS_SDK@|${OHOS_SDK}|g" \
        -e "s|@SYSROOT@|${OHOS_SYSROOT}|g" \
        -e "s|@PREFIX@|${FF_PREFIX}|g" \
        -e "s|@CC@|${CC}|g" \
        -e "s|@CXX@|${CXX}|g" \
        -e "s|@SRC@|${FF_DEPS}/firefox|g" \
        -e "s|@ROOT@|${FF_OHOS_ROOT}|g" \
        -e "s|@HOST_CC@|${HOST_CC:-$(command -v clang-10 || command -v clang)}|g" \
        -e "s|@HOST_CXX@|${HOST_CXX:-$(command -v clang++-10 || command -v clang++)}|g" \
        "${template}" > "${output}"
    export MOZCONFIG="${output}"

    # The engine object directory is decided by MOZ_OBJDIR in the mozconfig,
    # which is written relative to $topsrcdir.  Resolve it here so the other
    # scripts never have to guess.
    local objdir_rel
    objdir_rel="$(sed -n 's|^mk_add_options MOZ_OBJDIR=@TOPSRCDIR@/||p' "${output}" | tail -1)"
    export FF_MOZ_OBJDIR="${FF_DEPS}/firefox/${objdir_rel:-objdir-${OHOS_ABI}}"
}
render_mozconfig

# ---- helper: apply one patch series --------------------------------------
# apply_series <series-file> <source-root> <strip-level>
apply_series() {
    local series="$1" root="$2" strip="$3"
    [ -f "${series}" ] || return 0
    local name patch_file
    while IFS= read -r name; do
        case "${name}" in ''|'#'*) continue ;; esac
        patch_file="$(dirname "${series}")/${name}"
        if [ ! -f "${patch_file}" ]; then
            echo "[patch] missing ${patch_file}" >&2
            return 1
        fi
        if ( cd "${root}" && patch -p"${strip}" --forward --batch --dry-run \
                < "${patch_file}" >/dev/null 2>&1 ); then
            ( cd "${root}" && patch -p"${strip}" --forward --batch < "${patch_file}" ) \
                || { echo "[patch] failed: ${name}" >&2; return 1; }
            echo "[patch] applied ${name}"
        elif ( cd "${root}" && patch -p"${strip}" --reverse --batch --dry-run \
                < "${patch_file}" >/dev/null 2>&1 ); then
            echo "[patch] already applied ${name}"
        else
            echo "[patch] cannot apply ${name}" >&2
            return 1
        fi
    done < "${series}"
}

# ---- helper: apply the patches of one dependency -------------------------
# apply_dep_patches <dep-name> [strip-level]
# The series lives in openharmony/patches/deps/<dep>/ and is applied from
# deps/src/<dep>/.  Every hunk is prefixed with the library name, so the
# default strip level is 2.  Libraries without a series are left untouched.
apply_dep_patches() {
    local dep="$1" strip="${2:-2}"
    local series="${FF_PATCHES}/deps/${dep}/series"
    [ -f "${series}" ] || return 0
    apply_series "${series}" "${FF_DEPS}/${dep}" "${strip}"
}

# ---- mach python compatibility ----
# Some hosts only have a Python 3.10 that was built without the _sqlite3
# extension, which mach needs (glean/diskcache import sqlite3).  See
# scripts/pyfix-inject.sh for the details; this covers virtualenvs that already
# exist, and build-firefox.sh injects again after ./mach configure.
bash "${FF_OHOS_ROOT}/scripts/pyfix-inject.sh" || true

echo "[env] root     ${FF_OHOS_ROOT}"
echo "[env] deps     ${FF_DEPS}"
echo "[env] sdk      ${OHOS_SDK}"
echo "[env] target   ${OHOS_HOST}"
echo "[env] prefix   ${FF_PREFIX}"
echo "[env] mozconfig ${MOZCONFIG}"
