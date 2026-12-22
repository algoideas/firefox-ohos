#!/bin/bash
# scripts/build-hap.sh — package the HAP and sign it
#
# Usage:
#   bash scripts/build-hap.sh        # build and sign
#   bash scripts/build-hap.sh -c     # clean
#   bash scripts/build-hap.sh -r     # clean, then build
#   bash scripts/build-hap.sh -h     # help
#
# Output: ${FF_DIST}/Firefox-<version>.hap, signed with the OpenHarmony public
# test certificate.
#
# Environment:
#   TOOL_HOME          DevEco command-line tools (default ~/tools/toolchain/command-line-tools)
#   OHOS_BASE_SDK_HOME OpenHarmony SDK root (default ~/tools/openharmony/Sdk)
#   FFX_KEEP_ALL_LIBS  set to 1 to keep libraries that are pruned by default
#   FFX_DEBUG_LIBS     set to 1 to keep debug symbols in the packaged libraries
#
# Prerequisite: scripts/build-firefox.sh has installed the engine into
# ${FF_PREFIX}, and scripts/build-deps.sh has produced the GTK3 stack and FFmpeg.

set -e

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=scripts/env.sh
source "${SCRIPT_DIR}/env.sh"

export TOOL_HOME="${TOOL_HOME:-$HOME/tools/toolchain/command-line-tools}"
export OHOS_BASE_SDK_HOME="${OHOS_BASE_SDK_HOME:-$HOME/tools/openharmony/Sdk}"

HAP_PROJ="${FF_OHOS_ROOT}/openharmony/hap"
LIBS_DIR="${HAP_PROJ}/entry/src/main/cpp/libs/${OHOS_ABI}"
ENGINE_LIBS="${FF_PREFIX}/lib"
GTK_LIBS="${FF_PREFIX}/lib"
FFMPEG_LIBS="${FF_FFMPEG_PREFIX}/lib"
DIST_FIREFOX="${FF_PREFIX}/firefox"
RAW_DIR="${HAP_PROJ}/entry/src/main/resources/rawfile/firefox-distro"
HAP_VERSION="158.0"

if [ ! -d "${TOOL_HOME}" ]; then
    echo "TOOL_HOME does not exist: ${TOOL_HOME}" >&2
    echo "Download the DevEco command-line tools and unpack them there:" >&2
    echo "  https://developer.huawei.com/consumer/cn/download/" >&2
    exit 1
fi
[ -d "${HAP_PROJ}" ] || { echo "HAP project missing: ${HAP_PROJ}" >&2; exit 1; }

export DEVECO_SDK_HOME="${TOOL_HOME}/sdk"
export OHOS_SDK_HOME="${OHOS_BASE_SDK_HOME}"
export PATH="${TOOL_HOME}/bin:${TOOL_HOME}/tool/node/bin:${PATH}"

# hvigor collects native libraries from the CMake object directory.  When the
# native build is up to date the POST_BUILD copy does not run, so mirror
# LIBS_DIR into it before every assembleHap.
sync_third_party_libs() {
    local obj_dir="${HAP_PROJ}/entry/build/default/intermediates/cmake/default/obj/${OHOS_ABI}"
    if [ ! -d "${obj_dir}" ] || [ ! -d "${LIBS_DIR}" ]; then
        echo "[WARN] sync_third_party_libs: object or libs directory missing"
        return 0
    fi
    local removed=0
    for so in "${obj_dir}"/*.so*; do
        [ -e "$so" ] || continue
        local base
        base="$(basename "$so")"
        if [ ! -e "${LIBS_DIR}/${base}" ]; then
            rm -f "$so" && removed=$((removed+1))
        fi
    done
    local synced=0
    for so in "${LIBS_DIR}"/*.so*; do
        [ -e "$so" ] || continue
        cp -P "$so" "${obj_dir}/" 2>/dev/null && synced=$((synced+1))
    done
    echo "[sync_third_party_libs] mirrored ${synced} libraries (removed ${removed} stale)"
}

# ---- collect the runtime libraries ----
collect_libs() {
    if [ ! -f "${ENGINE_LIBS}/libxul.so" ]; then
        echo "The engine has not been built yet (${ENGINE_LIBS}/libxul.so missing)."
        echo "Run scripts/build-deps.sh and scripts/build-firefox.sh first."
        echo "The current build is a bridge-only HAP without the engine."
        return 0
    fi

    rm -rf "${LIBS_DIR}"
    mkdir -p "${LIBS_DIR}"

    # engine libraries (bare-name real files); libxul.so comes from the prefix,
    # where rebuild-libxul.sh already stripped it
    for so in "${ENGINE_LIBS}"/lib*.so; do
        [ -f "$so" ] || continue
        base="$(basename "$so")"
        [ "$base" = "libxul.so" ] && continue
        [ "$base" = "libxul.unstripped.so" ] && continue
        cp -f "$so" "${LIBS_DIR}/${base}"
    done
    cp -f "${ENGINE_LIBS}/libxul.so" "${LIBS_DIR}/libxul.so"

    # GTK stack: the prefix holds bare-name link -> .so.N -> real file chains.
    # Only bare-name real files are packaged; DT_NEEDED and SONAME are
    # normalised to bare names below.
    if [ -d "${GTK_LIBS}" ]; then
        for link in "${GTK_LIBS}"/lib*.so; do
            [ -e "$link" ] || continue
            cp -Lf "$link" "${LIBS_DIR}/$(basename "$link")"
        done
    fi

    # FFmpeg decoder libraries keep their versioned sonames: FFmpegRuntimeLinker
    # dlopen()s them by exact name.
    if [ -d "${FFMPEG_LIBS}" ]; then
        for vso in libavcodec.so.62 libavutil.so.60 libswresample.so.6; do
            [ -e "${FFMPEG_LIBS}/${vso}" ] && cp -Lf "${FFMPEG_LIBS}/${vso}" "${LIBS_DIR}/${vso}"
        done
        echo "[OK] FFmpeg decoder libraries packaged"
    else
        echo "[WARN] FFmpeg libraries missing: ${FFMPEG_LIBS} (H.264 video will not decode)"
    fi

    # OpenHarmony system libraries that libxul.so needs at run time
    local sysroot_dir
    sysroot_dir="$(ls -d "${OHOS_BASE_SDK_HOME}"/*/native/sysroot 2>/dev/null | head -1)"
    for syslib in libtime_service_ndk.so; do
        if [ -n "${sysroot_dir}" ] && [ -f "${sysroot_dir}/usr/lib/${OHOS_HOST}/${syslib}" ]; then
            cp -f "${sysroot_dir}/usr/lib/${OHOS_HOST}/${syslib}" "${LIBS_DIR}/"
        else
            echo "[WARN] system library missing: ${syslib} (sysroot=${sysroot_dir})"
        fi
    done

    # The OpenHarmony loader has no libc.so; drop the DT_NEEDED entry.
    if command -v patchelf >/dev/null 2>&1; then
        for so in "${LIBS_DIR}"/lib*.so; do
            patchelf --remove-needed libc.so "$so" 2>/dev/null || true
        done
    fi

    # Normalise SONAME and DT_NEEDED to bare names.  The HAP installer turns
    # symlinks into separate files and the loader deduplicates by load name,
    # so a mix of libgtk-3.so and libgtk-3.so.0 loads the same library twice
    # and splits the GDK singleton.
    if command -v patchelf >/dev/null 2>&1; then
        local normalized=0
        for so in "${LIBS_DIR}"/lib*.so; do
            [ -f "$so" ] || continue
            base="$(basename "$so")"
            patchelf --set-soname "$base" "$so" 2>/dev/null || true
            while read -r needed; do
                [ -z "$needed" ] && continue
                stripped="$(echo "$needed" | sed -E 's/\.so\.[0-9].*/.so/')"
                if [ "$stripped" != "$needed" ] && [ -f "${LIBS_DIR}/${stripped}" ]; then
                    patchelf --replace-needed "$needed" "$stripped" "$so" 2>/dev/null \
                        && normalized=$((normalized+1))
                fi
            done < <(patchelf --print-needed "$so" 2>/dev/null)
        done
        echo "[OK] SONAME/DT_NEEDED normalised (${normalized} replacements)"
    fi

    # Drop libraries nothing needs: the GTK4 chain (this build uses GTK3 only)
    # and the x264/x265 encoders (FFmpeg is decode-only).
    if [ "${FFX_KEEP_ALL_LIBS:-0}" != "1" ]; then
        local removed=0
        for dead in libgtk-4.so libadwaita-1.so libharfbuzz-subset.so libx264.so libx265.so; do
            [ -f "${LIBS_DIR}/${dead}" ] && rm -f "${LIBS_DIR}/${dead}" && removed=$((removed+1))
        done
        [ "$removed" -gt 0 ] && echo "[OK] removed ${removed} unused libraries"
    fi

    # Strip the libraries: the stack is built with -O2 -g and the symbol tables
    # are large.  --strip-unneeded keeps the dynamic symbols, so dlopen/dlsym
    # and version-script exports are unaffected.
    if [ "${FFX_DEBUG_LIBS:-0}" = "1" ]; then
        echo "[INFO] FFX_DEBUG_LIBS=1: keeping debug symbols"
    else
        local strip_bin="${STRIP}"
        local stripped=0
        for so in "${LIBS_DIR}"/lib*.so*; do
            [ -f "$so" ] || continue
            "$strip_bin" --strip-debug --strip-unneeded "$so" 2>/dev/null && stripped=$((stripped+1))
        done
        echo "[OK] stripped ${stripped} libraries"
    fi

    echo "Collected $(ls "${LIBS_DIR}" | wc -l) engine/GTK/system libraries into LIBS_DIR"
}

# ---- Gecko runtime resources ----
# rawfile only carries resources Gecko needs at run time (omni.ja, chrome,
# defaults, fonts); the libraries are packaged from LIBS_DIR.  Executables and
# shared objects are removed, except gmp-clearkey, which Gecko loads by path
# from the GRE directory rather than through the loader.
sync_dist_resources() {
    [ -d "${DIST_FIREFOX}" ] || return 0
    rm -rf "${RAW_DIR}"
    mkdir -p "${RAW_DIR}"
    cp -af "${DIST_FIREFOX}/." "${RAW_DIR}/"
    find "${RAW_DIR}" \( -name "*.so" -o -name "*.so.*" -o -type f -perm -u+x \) \
        | grep -vE "\.ja$|\.ini$|\.list$|\.conf$|\.xpi$|gmp-clearkey/" \
        | while read -r f; do rm -f "$f"; done
    # All dependencies are preloaded by the bridge before libxul.so is
    # dlopen()ed, so an empty list skips Gecko's install integrity check.
    cat > "${RAW_DIR}/dependentlibs.list" <<'EOF'
# dependentlibs.list — OpenHarmony
# Every dependency is preloaded by libffxbridge.so before libxul.so is opened.
# The empty list skips Gecko's install integrity check.
EOF
    cp -f "${HAP_PROJ}/rawfile-assets/fonts.conf" "${RAW_DIR}/fonts.conf"
    mkdir -p "${RAW_DIR}/fonts"
    cp -f "${DIST_FIREFOX}/fonts/"*.ttf "${RAW_DIR}/fonts/" 2>/dev/null || true
    if [ -d "${HAP_PROJ}/rawfile-assets/fonts" ]; then
        cp -f "${HAP_PROJ}/rawfile-assets/fonts/"*.ttf "${RAW_DIR}/fonts/"
    fi
    # Bundled zh-CN language pack (signed by AMO, valid for 158.*).  The bridge
    # seeds intl.locale.requested=zh-CN on first run; en-US is the built-in
    # app locale and both can be switched in about:config.
    mkdir -p "${RAW_DIR}/distribution/extensions"
    cp -f "${HAP_PROJ}/langpacks/langpack-zh-CN@firefox.mozilla.org.xpi" \
        "${RAW_DIR}/distribution/extensions/" 2>/dev/null || true
    mkdir -p "${RAW_DIR}/test"
    cp -f "${HAP_PROJ}/rawfile-assets/test/"* "${RAW_DIR}/test/" 2>/dev/null || true
    echo "Synced firefox-distro resources ($(find "${RAW_DIR}" -type f | wc -l) files, no shared objects)"
}

build_hap() {
    collect_libs
    sync_dist_resources

    cd "${HAP_PROJ}"
    ohpm install
    sync_third_party_libs
    hvigorw assembleHap

    local unsigned="${HAP_PROJ}/entry/build/default/outputs/default/entry-default-unsigned.hap"
    if [ ! -f "${unsigned}" ]; then
        echo "ERROR: unsigned HAP not produced, build failed" >&2
        exit 1
    fi
    bash "${HAP_PROJ}/sign.sh"
    mkdir -p "${FF_DIST}"
    cp -f "${HAP_PROJ}/entry/build/default/outputs/default/entry-default-signed.hap" \
          "${FF_DIST}/Firefox-${HAP_VERSION}.hap"
    echo "=========================================================="
    echo "Build complete: ${FF_DIST}/Firefox-${HAP_VERSION}.hap"
    echo "Install:        hdc install ${FF_DIST}/Firefox-${HAP_VERSION}.hap"
    echo "=========================================================="
}

build_clean() {
    cd "${HAP_PROJ}"
    hvigorw clean || true
    rm -rf .hvigor oh_modules entry/oh_modules entry/.cxx entry/build
}

helpusage() {
    echo "Usage: $(basename "$0")"
    echo "    (no arguments)  build and sign the HAP"
    echo "    -c              clean"
    echo "    -r              clean, then build"
    echo "    -h              this help"
}

performed_action=false
while getopts ":crh" optargs; do
    case ${optargs} in
        c) build_clean; performed_action=true ;;
        r) build_clean; build_hap; performed_action=true ;;
        h) helpusage; exit 0 ;;
        :) echo "  Option requires an argument: '-$OPTARG'"; helpusage; exit 1 ;;
        \?) echo "  Invalid option: -$OPTARG" >&2; helpusage; exit 1 ;;
    esac
done
[ "$OPTIND" -eq 1 ] && [ "$performed_action" = false ] && build_hap
exit 0
