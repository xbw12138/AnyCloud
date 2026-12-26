cmake_minimum_required(VERSION 3.13)

if (NOT DEFINED ENV{DEVKITPRO})
    message(FATAL_ERROR "Please set DEVKITPRO in your environment. export DEVKITPRO=<path to>/devkitpro")
endif ()
set(DEVKITPRO $ENV{DEVKITPRO} CACHE BOOL "DEVKITPRO")
include(${DEVKITPRO}/cmake/Switch.cmake REQUIRED)
set(ARCH "-march=armv8-a -mtune=cortex-a57 -mtp=soft -fPIE")
set(CMAKE_C_FLAGS "${ARCH} -g -Wall -O2 -ffunction-sections")
set(CMAKE_ASM_FLAGS "-g ${ARCH}")
set(CMAKE_EXE_LINKER_FLAGS "-L${DEVKITPRO}/libnx/lib -specs=${DEVKITPRO}/libnx/switch.specs -g ${ARCH}")
enable_language(ASM)

# devkitPro 容器里的 hacbrewpack 是 Linux 版本，必须优先使用：仓库 external/bin
# 下的是 macOS Mach-O，在容器内执行会报 Exec format error。
if (EXISTS /opt/devkitpro/tools/bin/hacbrewpack)
    set(HACBREWPACK_EXE /opt/devkitpro/tools/bin/hacbrewpack)
else()
    find_program(HACBREWPACK_EXE NAMES hacbrewpack
        HINTS "${CMAKE_SOURCE_DIR}/external/bin")
endif()
if (NOT HACBREWPACK_EXE)
    message(FATAL_ERROR "Could not find hacbrewpack: place a binary in external/bin/ or install https://github.com/The-4n/hacBrewPack")
endif()

project(nsp_forwarder)

# The NSP is dropped into the app's resource tree so it gets embedded in the
# NRO romfs and installed at runtime via mini::InstallSD.
set(FORWARDER_OUTPUT "${CMAKE_SOURCE_DIR}/resources/nsp_forwarder.nsp")
set(FORWARDER_ICON "${CMAKE_SOURCE_DIR}/resources/img/cloud-icon.jpg")

# Reuse a forwarder NSP only while it is still newer than everything it is built
# from (icon and forwarder sources), so a CI-produced NSP does not get rebuilt
# on every run. hacbrewpack only exists in the Linux devkitPro container, so the
# NSP is regenerated only when one of those inputs actually changed.
if (EXISTS "${FORWARDER_OUTPUT}")
    file(GLOB _forwarder_inputs
        "${CMAKE_CURRENT_SOURCE_DIR}/source/*"
        "${CMAKE_CURRENT_SOURCE_DIR}/forwarder.json")
    set(_forwarder_stale FALSE)
    foreach(_input ${FORWARDER_ICON} ${_forwarder_inputs})
        if (_input IS_NEWER_THAN "${FORWARDER_OUTPUT}")
            set(_forwarder_stale TRUE)
        endif()
    endforeach()
    if (NOT _forwarder_stale)
        add_custom_target(nsp_forwarder.nsp)
        return()
    endif()
endif()

# 0101-0104 已被 Switch小程序/应用商店 等项目占用，AnyCloud 使用独立段避免冲突。
set(FORWARDER_TITLEID "010FF000FFFF01A0")
set(FORWARDER_NAME "AnyCloud")
set(FORWARDER_AUTHOR "xbw12138")
set(FORWARDER_VERSION "1.0.1")
set(FORWARDER_NPDM "${CMAKE_CURRENT_SOURCE_DIR}/forwarder.json")

set(FORWARDER_SRC
    "${PROJECT_SOURCE_DIR}/source/main.c"
    "${PROJECT_SOURCE_DIR}/source/trampoline.s")

add_executable(${PROJECT_NAME} ${FORWARDER_SRC})
target_link_libraries(${PROJECT_NAME} PRIVATE nx)
target_compile_definitions(${PROJECT_NAME} PRIVATE VERSION="1.0.0")

if (NOT PROJECT_KEYSET)
    SET(PROJECT_KEYSET "${PROJECT_BINARY_DIR}/prod.keys")

    # 这份 keyset 只在缺的时候才去下：下载写在 configure 里，而 configure 每次构建
    # 都跑，于是本地已经备好的一份好钥匙也会被上游顶掉。上游那份是会变的
    # —— 2026-12 那次把 keyblob_mac_key_source 截成了 6 字节，hacBrewPack 直接
    # 报 "Key (...) must be 32 hex digits!" 把整个 cloud.nro 编译带崩。
    set(_keyset_ok FALSE)
    if (EXISTS "${PROJECT_KEYSET}")
        file(STRINGS "${PROJECT_KEYSET}" _keyset_probe
            REGEX "^keyblob_mac_key_source[ \t]*=[ \t]*[0-9a-fA-F]{32}$")
        if (_keyset_probe)
            set(_keyset_ok TRUE)
        endif()
    endif()

    if (NOT _keyset_ok)
    # Prefer curl (CMake's file(DOWNLOAD) can fail silently on some macOS setups)
    find_program(CURL_EXE NAMES curl)
    if (CURL_EXE)
        execute_process(COMMAND ${CURL_EXE} -sL -o "${PROJECT_KEYSET}"
            "https://raw.githubusercontent.com/externalEmu/s/master/prod.keys"
            RESULT_VARIABLE _curl_result)
    else()
        file(DOWNLOAD https://raw.githubusercontent.com/externalEmu/s/master/prod.keys ${PROJECT_KEYSET}
            STATUS _dl_status)
    endif()
    if (EXISTS "${PROJECT_KEYSET}")
        file(SIZE "${PROJECT_KEYSET}" _keys_size)
        if (_keys_size EQUAL 0)
            message(FATAL_ERROR "Failed to download prod.keys (empty file). Download manually from https://raw.githubusercontent.com/externalEmu/s/master/prod.keys and set -DPROJECT_KEYSET=/path/to/prod.keys")
        endif()
    else()
        message(FATAL_ERROR "Failed to download prod.keys. Download manually from https://raw.githubusercontent.com/externalEmu/s/master/prod.keys and set -DPROJECT_KEYSET=/path/to/prod.keys")
    endif()
    endif()
endif ()

add_custom_target(${PROJECT_NAME}.pfs0 DEPENDS ${PROJECT_NAME}
    COMMAND ${CMAKE_COMMAND} -E make_directory "exefs"
    COMMAND ${NX_ELF2NSO_EXE} "${PROJECT_NAME}.elf" "exefs/main"
    COMMAND ${NX_NPDMTOOL_EXE} "${FORWARDER_NPDM}" "exefs/main.npdm"
)

add_custom_target(${PROJECT_NAME}.nsp DEPENDS ${PROJECT_NAME}.pfs0
    COMMAND ${CMAKE_COMMAND} -E make_directory "control"
    COMMAND ${NX_NACPTOOL_EXE} --create "${FORWARDER_NAME}" "${FORWARDER_AUTHOR}" "${FORWARDER_VERSION}" "control/control.nacp"
    COMMAND ${CMAKE_COMMAND} -E copy "${FORWARDER_ICON}" "control/icon_AmericanEnglish.dat"
    COMMAND ${HACBREWPACK_EXE} -k "${PROJECT_KEYSET}" --titleid ${FORWARDER_TITLEID} --titlename "${FORWARDER_NAME}" --noromfs --nologo --nostartupuser
    # hacbrewpack 3.05 输出的 NSP 文件名是全小写，Linux 区分大小写，
    # 按大写 titleid 重命名会报 No such file or directory。
    COMMAND ${CMAKE_COMMAND} -E rename "hacbrewpack_nsp/010ff000ffff01a0.nsp" "${FORWARDER_OUTPUT}"
)
