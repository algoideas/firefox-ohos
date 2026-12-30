# libffxbridge.so — native bridge between the OpenHarmony UI and Gecko
#
# Loaded by XComponent(libraryname='ffxbridge').  It does three things:
#   - dlopen libgdk-3.so    -> dlsym gdk_ohos_*  (GDK OpenHarmony backend)
#   - dlopen libxul.so      -> dlsym XRE_GetBootstrap (Gecko lifecycle)
#   - dlopen libohinputmethod.so lazily (input method)
#
# Third-party libraries are collected by scripts/build-hap.sh into
# entry/src/main/cpp/libs/<abi>/ and packaged with the HAP.  When the engine
# has not been built yet the project still compiles: a placeholder NAPI module
# with the same exported names is used instead.

cmake_minimum_required(VERSION 3.16)
project(ffxbridge LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)

# ===== Project layout =====
# HAP project root is <repo>/openharmony/hap; the Gecko source tree lives in
# <repo>/deps/src/firefox.  Both can be overridden from the environment.
get_filename_component(HAP_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../../.." ABSOLUTE)
set(FIREFOX_ROOT "${HAP_ROOT}" CACHE PATH "Repository root")
if(DEFINED ENV{FF_OHOS_ROOT})
    set(FIREFOX_ROOT "$ENV{FF_OHOS_ROOT}")
endif()

if(DEFINED ENV{FF_SRC})
    set(FIREFOX_SRC "$ENV{FF_SRC}")
else()
    set(FIREFOX_SRC "${FIREFOX_ROOT}/deps/src/firefox")
endif()

# ===== Target ABI =====
# hvigor passes -DOHOS_ARCH=<abi> / -DCMAKE_OHOS_ARCH_ABI=<abi> for each ABI
# in abiFilters; manual cmake runs can override via the OHOS_ABI env var.
if(DEFINED CMAKE_OHOS_ARCH_ABI AND NOT CMAKE_OHOS_ARCH_ABI STREQUAL "")
    set(OHOS_ABI ${CMAKE_OHOS_ARCH_ABI})
elseif(DEFINED OHOS_ARCH AND NOT OHOS_ARCH STREQUAL "")
    set(OHOS_ABI ${OHOS_ARCH})
elseif(DEFINED ENV{OHOS_ABI} AND NOT "$ENV{OHOS_ABI}" STREQUAL "")
    set(OHOS_ABI $ENV{OHOS_ABI})
else()
    set(OHOS_ABI arm64-v8a)
endif()

if(OHOS_ABI STREQUAL "arm64-v8a")
    set(OHOS_ARCH aarch64)
    set(OHOS_TARGET aarch64-linux-ohos)
    set(OHOS_COMPILER_PREFIX aarch64-unknown-linux-ohos)
    set(FIREFOX_OBJDIR_NAME objdir-arm64)
elseif(OHOS_ABI STREQUAL "x86_64")
    set(OHOS_ARCH x86_64)
    set(OHOS_TARGET x86_64-linux-ohos)
    set(OHOS_COMPILER_PREFIX x86_64-unknown-linux-ohos)
    set(FIREFOX_OBJDIR_NAME objdir-x86_64)
else()
    message(FATAL_ERROR "Unsupported OHOS_ABI=${OHOS_ABI}")
endif()

set(FIREFOX_OBJDIR "${FIREFOX_SRC}/${FIREFOX_OBJDIR_NAME}")

message(STATUS "ffxbridge: ABI=${OHOS_ABI} TARGET=${OHOS_TARGET}")

# ===== OpenHarmony NDK =====
set(OHOS_SDK "$ENV{OHOS_SDK}")
if(NOT OHOS_SDK OR OHOS_SDK STREQUAL "")
    message(FATAL_ERROR "OHOS_SDK is not set; source scripts/env.sh first")
endif()
set(OHOS_SYSROOT "${OHOS_SDK}/sysroot")
set(OHOS_LLVM "${OHOS_SDK}/llvm")

set(CMAKE_C_COMPILER "${OHOS_LLVM}/bin/${OHOS_COMPILER_PREFIX}-clang")
set(CMAKE_CXX_COMPILER "${OHOS_LLVM}/bin/${OHOS_COMPILER_PREFIX}-clang++")
set(CMAKE_AR "${OHOS_LLVM}/bin/llvm-ar")
set(CMAKE_RANLIB "${OHOS_LLVM}/bin/llvm-ranlib")

set(CMAKE_SYSROOT ${OHOS_SYSROOT})
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR ${OHOS_ARCH})
set(CMAKE_FIND_ROOT_PATH ${OHOS_SYSROOT})
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)

# ===== Bridge sources =====
# Full bridge once the engine headers exist (mach configure/build), otherwise
# a placeholder NAPI module so that the HAP always builds.
set(GECKO_HEADERS_READY OFF)
if(EXISTS "${FIREFOX_OBJDIR}/dist/include/mozilla/Bootstrap.h")
    set(GECKO_HEADERS_READY ON)
endif()

if(GECKO_HEADERS_READY)
    add_library(ffxbridge SHARED
        src/napi_init.cpp
        src/firefox_bridge.cpp
    )

    # mozalloc shim: a separate .so attached as DT_NEEDED of libnspr4.so so
    # that the weak undefined moz_xmalloc in libxul.so resolves once the
    # bridge dlopens everything with RTLD_GLOBAL.
    add_library(mozalloc_shim SHARED
        src/mozalloc_shim.c
    )
else()
    add_library(ffxbridge SHARED
        src/shell_napi.cpp
    )
    message(STATUS "ffxbridge: engine not built — compiling placeholder napi (libffxbridge.so)")
endif()

# ===== Compile options =====
target_compile_options(ffxbridge PRIVATE
    -DOHOS_PLATFORM
    -D__OHOS__=1
    --target=${OHOS_TARGET}
    -fPIC
    -fvisibility=hidden
    -Wall -Wno-unused-parameter
    -Wno-builtin-macro-redefined
)
if(GECKO_HEADERS_READY)
    target_compile_options(ffxbridge PRIVATE
        -DXP_UNIX -DXP_LINUX -DXP_GCC
        -DNO_NSPR_10_SUPPORT
        -DXPCOM_GLUE=1
        -U_LIBCPP_HAS_C_ATOMIC_IMP -D_LIBCPP_HAS_GCC_ATOMIC_IMP
        -Wno-deprecated-declarations
        -Wno-non-c-typedef-for-linkage
        -Wno-static-assert-within-constexpr
    )
    target_compile_options(mozalloc_shim PRIVATE
        -DOHOS_PLATFORM -D__OHOS__=1
        --target=${OHOS_TARGET} -fPIC
    )
endif()

# ===== Gecko XPCOM headers (full bridge only) =====
if(GECKO_HEADERS_READY)
set(GECKO_INCLUDE_ROOT "${FIREFOX_OBJDIR}/dist/include")
target_include_directories(ffxbridge PRIVATE
    ${GECKO_INCLUDE_ROOT}
    ${GECKO_INCLUDE_ROOT}/mozilla
    ${FIREFOX_SRC}/xpcom/string
    ${FIREFOX_SRC}/xpcom/ds
    ${FIREFOX_SRC}/xpcom/components
    ${FIREFOX_SRC}/xpcom/build
    ${FIREFOX_SRC}/toolkit/xre
)
endif()

# ===== OpenHarmony system libraries =====
find_library(hilog_lib hilog_ndk.z ${OHOS_SDK}/sysroot/usr/lib/${OHOS_ARCH}-linux-ohos)
find_library(ace_ndk_lib ace_ndk.z ${OHOS_SDK}/sysroot/usr/lib/${OHOS_ARCH}-linux-ohos)
find_library(ace_napi_lib ace_napi.z ${OHOS_SDK}/sysroot/usr/lib/${OHOS_ARCH}-linux-ohos)
find_library(native_window_lib native_window ${OHOS_SDK}/sysroot/usr/lib/${OHOS_ARCH}-linux-ohos)

# libxul.so and the GTK stack are dlopen()ed at run time and never linked:
# linking a 130 MB libxul.so into the XComponent library makes the main thread
# miss the lifecycle deadline.
target_link_libraries(ffxbridge PRIVATE
    ${hilog_lib}
    ${ace_ndk_lib}
    ${ace_napi_lib}
    ${native_window_lib}
)

# ===== post-link: patchelf + strip + ELF alignment =====
find_program(PATCHELF_CMD patchelf)
find_program(LLVM_STRIP_CMD llvm-strip PATHS ${OHOS_LLVM}/bin NO_DEFAULT_PATH)

if(PATCHELF_CMD AND LLVM_STRIP_CMD)
    add_custom_command(TARGET ffxbridge POST_BUILD
        COMMAND ${PATCHELF_CMD} --remove-needed libc.so $<TARGET_FILE:ffxbridge> || true
        COMMAND ${PATCHELF_CMD} --remove-rpath $<TARGET_FILE:ffxbridge>
        COMMAND ${LLVM_STRIP_CMD} --strip-all $<TARGET_FILE:ffxbridge>
        COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/src/fix_elf_align.py $<TARGET_FILE:ffxbridge>
        COMMENT "patchelf NEEDED + strip + ELF align fix"
    )
endif()

# ===== Third-party libraries =====
# libs/<abi>/ holds bare-name real files collected by scripts/build-hap.sh;
# the whole directory is copied next to libffxbridge.so inside the HAP.
set(FFX_LIBS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/libs/${OHOS_ABI})
if(EXISTS "${FFX_LIBS_DIR}" AND
   NOT "${FFX_LIBS_DIR}" MATCHES "/firefox-distro$")
    file(GLOB FFX_THIRD_PARTY_LIBS "${FFX_LIBS_DIR}/*.so")
    list(FILTER FFX_THIRD_PARTY_LIBS EXCLUDE REGEX "firefox-distro")
    if(FFX_THIRD_PARTY_LIBS)
        install(FILES ${FFX_THIRD_PARTY_LIBS}
                DESTINATION .)
        add_custom_command(TARGET ffxbridge POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_directory ${FFX_LIBS_DIR} $<TARGET_FILE_DIR:ffxbridge>
            COMMENT "third-party libs -> HAP"
        )
        message(STATUS "ffxbridge: ${FFX_THIRD_PARTY_LIBS} third-party libs will be packaged")
    else()
        message(STATUS "ffxbridge: LIBS_DIR empty (engine not synced) — bridge-only HAP")
    endif()
endif()

# mozalloc_shim goes into the package only with the full bridge; when
# libnspr4.so is already present, build-hap.sh attaches it with patchelf.
if(GECKO_HEADERS_READY)
install(TARGETS mozalloc_shim LIBRARY DESTINATION .)
endif()
