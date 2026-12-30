#!/bin/bash
# scripts/build-hap.sh — package the HAP and sign it
#
# Usage:
#   bash scripts/build-hap.sh              # build and sign (default: arm64-v8a + x86_64)
#   bash scripts/build-hap.sh -a arm64     # arm64-v8a only
#   bash scripts/build-hap.sh -a x86_64    # x86_64 only
#   bash scripts/build-hap.sh -a both      # arm64-v8a + x86_64
#   bash scripts/build-hap.sh -c           # clean
#   bash scripts/build-hap.sh -r           # clean, then build
#   bash scripts/build-hap.sh -h           # help
#
# Output: ${FF_DIST}/Firefox-<version>.hap, signed with the OpenHarmony public
# test certificate.
#
# Environment:
#   TOOL_HOME          DevEco command-line tools (default ~/tools/toolchain/command-line-tools)
#   OHOS_BASE_SDK_HOME OpenHarmony SDK root (default ~/tools/openharmony/Sdk)
#   FFX_KEEP_ALL_LIBS  set to 1 to keep libraries that are pruned by default
#   FFX_DEBUG_LIBS     set to 1 to keep debug symbols in the packaged libraries
#   OHOS_ABIS          override the ABI list (e.g. "arm64-v8a x86_64")
#
# Prerequisite: scripts/build-firefox.sh has installed the engine into the
# per-ABI prefix (build/prefix/<abi>), and scripts/build-deps.sh has produced
# the GTK3 stack and FFmpeg.

set -e

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=scripts/env.sh
source "${SCRIPT_DIR}/env.sh"

export TOOL_HOME="${TOOL_HOME:-$HOME/tools/toolchain/command-line-tools}"
export OHOS_BASE_SDK_HOME="${OHOS_BASE_SDK_HOME:-$HOME/tools/openharmony/Sdk}"

HAP_PROJ="${FF_OHOS_ROOT}/openharmony/hap"
# Per-ABI prefixes: env.sh sets FF_PREFIX/FF_FFMPEG_PREFIX to .../<OHOS_ABI>;
# strip the ABI component so every requested ABI can be located.
FF_PREFIX_BASE="$(dirname "${FF_PREFIX}")"
FF_FFMPEG_BASE="$(dirname "${FF_FFMPEG_PREFIX}")"
RAW_DIR="${HAP_PROJ}/entry/src/main/resources/rawfile/firefox-distro"
HAP_VERSION="158.0.8"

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

# ---- ABI helpers ----
abi_arch() {
    case "$1" in
        arm64-v8a) echo "aarch64" ;;
        x86_64)    echo "x86_64" ;;
        *)         echo "$1" ;;
    esac
}

REQUESTED_ABIS="${OHOS_ABIS:-arm64-v8a x86_64}"

# hvigor collects native libraries from the CMake object directory.  When the
# native build is up to date the POST_BUILD copy does not run, so mirror
# LIBS_DIR into it before every assembleHap.
sync_third_party_libs() {
    local abi="$1"
    local obj_dir="${HAP_PROJ}/entry/build/default/intermediates/cmake/default/obj/${abi}"
    local libs_dir="${HAP_PROJ}/entry/src/main/cpp/libs/${abi}"
    if [ ! -d "${obj_dir}" ] || [ ! -d "${libs_dir}" ]; then
        echo "[WARN] sync_third_party_libs(${abi}): object or libs directory missing"
        return 0
    fi
    local removed=0
    for so in "${obj_dir}"/*.so*; do
        [ -e "$so" ] || continue
        local base
        base="$(basename "$so")"
        if [ ! -e "${libs_dir}/${base}" ]; then
            rm -f "$so" && removed=$((removed+1))
        fi
    done
    local synced=0
    for so in "${libs_dir}"/*.so*; do
        [ -e "$so" ] || continue
        cp -P "$so" "${obj_dir}/" 2>/dev/null && synced=$((synced+1))
    done
    echo "[sync_third_party_libs] ${abi}: mirrored ${synced} libraries (removed ${removed} stale)"
}

# ---- collect the runtime libraries for one ABI ----
collect_libs() {
    local abi="$1"
    local arch
    arch="$(abi_arch "${abi}")"
    local libs_dir="${HAP_PROJ}/entry/src/main/cpp/libs/${abi}"
    local engine_libs="${FF_PREFIX_BASE}/${abi}/lib"
    local gtk_libs="${FF_PREFIX_BASE}/${abi}/lib"
    local ffmpeg_libs="${FF_FFMPEG_BASE}/${abi}/lib"

    if [ ! -f "${engine_libs}/libxul.so" ]; then
        echo "The engine has not been built yet (${engine_libs}/libxul.so missing)."
        echo "Run scripts/build-deps.sh and scripts/build-firefox.sh first."
        echo "The current build is a bridge-only HAP without the engine."
        return 0
    fi

    rm -rf "${libs_dir}"
    mkdir -p "${libs_dir}"

    # engine libraries (bare-name real files); libxul.so comes from the prefix,
    # where rebuild-libxul.sh already stripped it
    for so in "${engine_libs}"/lib*.so; do
        [ -f "$so" ] || continue
        base="$(basename "$so")"
        [ "$base" = "libxul.so" ] && continue
        [ "$base" = "libxul.unstripped.so" ] && continue
        cp -f "$so" "${libs_dir}/${base}"
    done
    cp -f "${engine_libs}/libxul.so" "${libs_dir}/libxul.so"

    # GTK stack: the prefix holds bare-name link -> .so.N -> real file chains.
    # Only bare-name real files are packaged; DT_NEEDED and SONAME are
    # normalised to bare names below.
    if [ -d "${gtk_libs}" ]; then
        for link in "${gtk_libs}"/lib*.so; do
            [ -e "$link" ] || continue
            cp -Lf "$link" "${libs_dir}/$(basename "$link")"
        done
    fi

    # FFmpeg decoder libraries keep their versioned sonames: FFmpegRuntimeLinker
    # dlopen()s them by exact name.
    if [ -d "${ffmpeg_libs}" ]; then
        for vso in libavcodec.so.62 libavutil.so.60 libswresample.so.6; do
            [ -e "${ffmpeg_libs}/${vso}" ] && cp -Lf "${ffmpeg_libs}/${vso}" "${libs_dir}/${vso}"
        done
        echo "[OK] ${abi}: FFmpeg decoder libraries packaged"
    else
        echo "[WARN] ${abi}: FFmpeg libraries missing: ${ffmpeg_libs} (H.264 video will not decode)"
    fi

    # OpenHarmony system libraries that libxul.so needs at run time
    local sysroot_dir
    sysroot_dir="$(ls -d "${OHOS_BASE_SDK_HOME}"/*/native/sysroot 2>/dev/null | head -1)"
    for syslib in libtime_service_ndk.so; do
        if [ -n "${sysroot_dir}" ] && [ -f "${sysroot_dir}/usr/lib/${arch}-linux-ohos/${syslib}" ]; then
            cp -f "${sysroot_dir}/usr/lib/${arch}-linux-ohos/${syslib}" "${libs_dir}/"
        else
            echo "[WARN] ${abi}: system library missing: ${syslib} (sysroot=${sysroot_dir})"
        fi
    done

    # The OpenHarmony loader has no libc.so; drop the DT_NEEDED entry.
    if command -v patchelf >/dev/null 2>&1; then
        for so in "${libs_dir}"/lib*.so; do
            patchelf --remove-needed libc.so "$so" 2>/dev/null || true
        done
    fi

    # Normalise SONAME and DT_NEEDED to bare names.  The HAP installer turns
    # symlinks into separate files and the loader deduplicates by load name,
    # so a mix of libgtk-3.so and libgtk-3.so.0 loads the same library twice
    # and splits the GDK singleton.
    if command -v patchelf >/dev/null 2>&1; then
        local normalized=0
        for so in "${libs_dir}"/lib*.so; do
            [ -f "$so" ] || continue
            base="$(basename "$so")"
            patchelf --set-soname "$base" "$so" 2>/dev/null || true
            while read -r needed; do
                [ -z "$needed" ] && continue
                stripped="$(echo "$needed" | sed -E 's/\.so\.[0-9].*/.so/')"
                if [ "$stripped" != "$needed" ] && [ -f "${libs_dir}/${stripped}" ]; then
                    patchelf --replace-needed "$needed" "$stripped" "$so" 2>/dev/null \
                        && normalized=$((normalized+1))
                fi
            done < <(patchelf --print-needed "$so" 2>/dev/null)
        done
        echo "[OK] ${abi}: SONAME/DT_NEEDED normalised (${normalized} replacements)"
    fi

    # Drop libraries nothing needs: the GTK4 chain (this build uses GTK3 only)
    # and the x264/x265 encoders (FFmpeg is decode-only).
    if [ "${FFX_KEEP_ALL_LIBS:-0}" != "1" ]; then
        local removed=0
        for dead in libgtk-4.so libadwaita-1.so libharfbuzz-subset.so libx264.so libx265.so; do
            [ -f "${libs_dir}/${dead}" ] && rm -f "${libs_dir}/${dead}" && removed=$((removed+1))
        done
        [ "$removed" -gt 0 ] && echo "[OK] ${abi}: removed ${removed} unused libraries"
    fi

    # Strip the libraries: the stack is built with -O2 -g and the symbol tables
    # are large.  --strip-unneeded keeps the dynamic symbols, so dlopen/dlsym
    # and version-script exports are unaffected.
    if [ "${FFX_DEBUG_LIBS:-0}" = "1" ]; then
        echo "[INFO] ${abi}: FFX_DEBUG_LIBS=1: keeping debug symbols"
    else
        local strip_bin="${STRIP}"
        local stripped=0
        for so in "${libs_dir}"/lib*.so*; do
            [ -f "$so" ] || continue
            "$strip_bin" --strip-debug --strip-unneeded "$so" 2>/dev/null && stripped=$((stripped+1))
        done
        echo "[OK] ${abi}: stripped ${stripped} libraries"
    fi

    echo "Collected $(ls "${libs_dir}" | wc -l) engine/GTK/system libraries into ${libs_dir}"
}

# ---- Gecko runtime resources (architecture independent) ----
# rawfile only carries resources Gecko needs at run time (omni.ja, chrome,
# defaults, fonts); the libraries are packaged from LIBS_DIR.  Executables and
# shared objects are removed, except gmp-clearkey, which Gecko loads by path
# from the GRE directory rather than through the loader.
sync_dist_resources() {
    local dist_firefox=""
    local abi
    for abi in "$@"; do
        if [ -d "${FF_PREFIX_BASE}/${abi}/firefox" ]; then
            dist_firefox="${FF_PREFIX_BASE}/${abi}/firefox"
            break
        fi
    done
    [ -n "${dist_firefox}" ] || return 0
    rm -rf "${RAW_DIR}"
    mkdir -p "${RAW_DIR}"
    cp -af "${dist_firefox}/." "${RAW_DIR}/"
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
    cp -f "${dist_firefox}/fonts/"*.ttf "${RAW_DIR}/fonts/" 2>/dev/null || true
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

# Rewrite abiFilters in build-profile.json5 to the selected ABIs for the
# duration of the hvigor build, then restore the original file.
ORIG_PROFILE=""
set_abi_filters() {
    local profile="${HAP_PROJ}/entry/build-profile.json5"
    ORIG_PROFILE="$(mktemp)"
    cp -f "${profile}" "${ORIG_PROFILE}"
    python3 - "${profile}" "$@" <<'PYEOF'
import re, sys
path, abis = sys.argv[1], sys.argv[2:]
s = open(path, encoding="utf-8").read()
arr = ",\n".join('        "%s"' % a for a in abis)
new = '"abiFilters": [\n%s\n      ]' % arr
s2, n = re.subn(r'"abiFilters"\s*:\s*\[[^\]]*\]', new, s, count=1)
if n != 1:
    sys.stderr.write("abiFilters not found in %s\n" % path)
    sys.exit(1)
open(path, "w", encoding="utf-8").write(s2)
PYEOF
    trap 'restore_abi_filters' EXIT
}
restore_abi_filters() {
    if [ -n "${ORIG_PROFILE}" ] && [ -f "${ORIG_PROFILE}" ]; then
        cp -f "${ORIG_PROFILE}" "${HAP_PROJ}/entry/build-profile.json5"
        rm -f "${ORIG_PROFILE}"
        ORIG_PROFILE=""
    fi
}

build_hap() {
    # ---- resolve / validate the ABI list ----
    local abis=()
    local abi
    for abi in ${REQUESTED_ABIS}; do
        case "${abi}" in
            arm64-v8a|x86_64) ;;
            arm64) abi="arm64-v8a" ;;
            both|all) abis+=("arm64-v8a" "x86_64"); continue ;;
            *) echo "[ERROR] unsupported ABI: ${abi} (arm64-v8a / x86_64 / both)" >&2; exit 1 ;;
        esac
        abis+=("${abi}")
    done
    local uniq=()
    local seen
    for abi in "${abis[@]}"; do
        seen=0
        for u in "${uniq[@]}"; do [ "${u}" = "${abi}" ] && seen=1 && break; done
        [ "${seen}" -eq 0 ] && uniq+=("${abi}")
    done
    abis=("${uniq[@]}")

    # Skip an ABI whose engine has not been built yet (warn instead of failing
    # so a single-ABI build still produces a working HAP).
    local final_abis=()
    for abi in "${abis[@]}"; do
        if [ -f "${FF_PREFIX_BASE}/${abi}/lib/libxul.so" ]; then
            final_abis+=("${abi}")
        else
            echo "[WARN] ${abi} engine not built (${FF_PREFIX_BASE}/${abi}/lib/libxul.so missing), skipping ${abi}"
        fi
    done
    if [ "${#final_abis[@]}" -eq 0 ]; then
        echo "[ERROR] no ABI available to package (requested: ${abis[*]})" >&2
        exit 1
    fi
    abis=("${final_abis[@]}")
    echo "[build-hap] packaging ABIs: ${abis[*]}"

    for abi in "${abis[@]}"; do
        echo "---- [${abi}] collecting runtime libraries ----"
        collect_libs "${abi}"
    done

    sync_dist_resources "${abis[@]}"

    cd "${HAP_PROJ}"
    ohpm install
    set_abi_filters "${abis[@]}"
    for abi in "${abis[@]}"; do
        sync_third_party_libs "${abi}"
    done
    hvigorw assembleHap
    restore_abi_filters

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
    echo "Build complete: ${FF_DIST}/Firefox-${HAP_VERSION}.hap (ABI: ${abis[*]})"
    echo "Install:        hdc install ${FF_DIST}/Firefox-${HAP_VERSION}.hap"
    echo "=========================================================="
}

build_clean() {
    cd "${HAP_PROJ}"
    hvigorw clean || true
    rm -rf .hvigor oh_modules entry/oh_modules entry/.cxx entry/build
}

helpusage() {
    echo "Usage: $(basename "$0") [-a arm64|x86_64|both]"
    echo "    (no arguments)  build and sign the HAP (default: arm64-v8a + x86_64)"
    echo "    -a <abi>        select ABI: arm64 | x86_64 | both"
    echo "    -c              clean"
    echo "    -r              clean, then build"
    echo "    -h              this help"
}

performed_action=false
while getopts ":a:crh" optargs; do
    case ${optargs} in
        a) case "${OPTARG}" in
               arm64) REQUESTED_ABIS="arm64-v8a" ;;
               x86_64) REQUESTED_ABIS="x86_64" ;;
               both|all) REQUESTED_ABIS="arm64-v8a x86_64" ;;
               *) echo "  Invalid ABI: ${OPTARG}" >&2; helpusage; exit 1 ;;
           esac ;;
        c) build_clean; performed_action=true ;;
        r) build_clean; build_hap; performed_action=true ;;
        h) helpusage; exit 0 ;;
        :) echo "  Option requires an argument: '-$OPTARG'"; helpusage; exit 1 ;;
        \?) echo "  Invalid option: -$OPTARG" >&2; helpusage; exit 1 ;;
    esac
done
[ "$OPTIND" -eq 1 ] && [ "$performed_action" = false ] && build_hap
exit 0
