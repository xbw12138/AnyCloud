# cloud: cloud drive client built on top of nxkit_core.
set(CLOUD_LIBS "")
set(CLOUD_INCLUDES "")

# Quark serves its cover art as WebP, which the bundled stb_image cannot
# decode; libwebp is used as a fallback when the texture loader rejects bytes.
find_library(WEBP_LIBRARY webp)
find_path(WEBP_INCLUDE_DIR webp/decode.h)
if(PLATFORM_SWITCH)
    # devkitPro portlibs are not always part of CMake's search roots.
    if(EXISTS ${DEVKITPRO}/portlibs/switch/lib/libwebp.a)
        set(WEBP_LIBRARY ${DEVKITPRO}/portlibs/switch/lib/libwebp.a)
    endif()
    if(EXISTS ${DEVKITPRO}/portlibs/switch/include/webp/decode.h)
        set(WEBP_INCLUDE_DIR ${DEVKITPRO}/portlibs/switch/include)
    endif()
endif()
if(WEBP_LIBRARY AND WEBP_INCLUDE_DIR)
    list(APPEND CLOUD_LIBS ${WEBP_LIBRARY})
    list(APPEND CLOUD_INCLUDES ${WEBP_INCLUDE_DIR})
    set(CLOUD_HAS_WEBP ON)
endif()

# zip extraction (store + deflate) is built on zlib.
find_library(ZLIB_LIBRARY z)
find_path(ZLIB_INCLUDE_DIR zlib.h)
if(PLATFORM_SWITCH)
    if(EXISTS ${DEVKITPRO}/portlibs/switch/lib/libz.a)
        set(ZLIB_LIBRARY ${DEVKITPRO}/portlibs/switch/lib/libz.a)
    endif()
    if(EXISTS ${DEVKITPRO}/portlibs/switch/include/zlib.h)
        set(ZLIB_INCLUDE_DIR ${DEVKITPRO}/portlibs/switch/include)
    endif()
endif()
if(ZLIB_LIBRARY AND ZLIB_INCLUDE_DIR)
    list(APPEND CLOUD_LIBS ${ZLIB_LIBRARY})
    list(APPEND CLOUD_INCLUDES ${ZLIB_INCLUDE_DIR})
endif()

# Unpacking local archives goes through libarchive so zip, 7z, rar / rar5,
# tar, gz, bz2, xz and zst all share one path. Its codecs are static archives
# themselves and have to stay behind it on the command line.
find_library(ARCHIVE_LIBRARY archive)
find_path(ARCHIVE_INCLUDE_DIR archive.h)
if(PLATFORM_SWITCH)
    if(EXISTS ${DEVKITPRO}/portlibs/switch/lib/libarchive.a)
        set(ARCHIVE_LIBRARY ${DEVKITPRO}/portlibs/switch/lib/libarchive.a)
    endif()
    if(EXISTS ${DEVKITPRO}/portlibs/switch/include/archive.h)
        set(ARCHIVE_INCLUDE_DIR ${DEVKITPRO}/portlibs/switch/include)
    endif()
endif()
if(ARCHIVE_LIBRARY AND ARCHIVE_INCLUDE_DIR)
    list(APPEND CLOUD_LIBS ${ARCHIVE_LIBRARY})
    foreach(archive_codec lzma bz2 zstd lz4 z)
        find_library(ARCHIVE_CODEC_${archive_codec} ${archive_codec})
        if(PLATFORM_SWITCH AND
           EXISTS ${DEVKITPRO}/portlibs/switch/lib/lib${archive_codec}.a)
            set(ARCHIVE_CODEC_${archive_codec}
                ${DEVKITPRO}/portlibs/switch/lib/lib${archive_codec}.a)
        endif()
        if(ARCHIVE_CODEC_${archive_codec})
            list(APPEND CLOUD_LIBS ${ARCHIVE_CODEC_${archive_codec}})
        endif()
    endforeach()
    list(APPEND CLOUD_INCLUDES ${ARCHIVE_INCLUDE_DIR})
    set(CLOUD_HAS_ARCHIVE ON)
endif()

# Screenshot thumbnails are re-encoded with libjpeg; without it the gallery
# still lists screenshots but shows no previews.
find_library(JPEG_LIBRARY jpeg)
find_path(JPEG_INCLUDE_DIR jpeglib.h)
if(PLATFORM_SWITCH)
    if(EXISTS ${DEVKITPRO}/portlibs/switch/lib/libjpeg.a)
        set(JPEG_LIBRARY ${DEVKITPRO}/portlibs/switch/lib/libjpeg.a)
    endif()
    if(EXISTS ${DEVKITPRO}/portlibs/switch/include/jpeglib.h)
        set(JPEG_INCLUDE_DIR ${DEVKITPRO}/portlibs/switch/include)
    endif()
endif()
if(JPEG_LIBRARY AND JPEG_INCLUDE_DIR)
    list(APPEND CLOUD_LIBS ${JPEG_LIBRARY})
    set(CLOUD_HAS_JPEG ON)
endif()

# Live video subtitles run Vosk (Kaldi + OpenFST) on the console. The trimmed
# archives under external/vosk are AArch64 Switch builds only, and Kaldi's
# static libraries reference each other in cycles, so they are linked inside
# one --start-group block.
set(CLOUD_VOSK_DIR ${CMAKE_SOURCE_DIR}/external/vosk)
set(CLOUD_HAS_VOSK OFF)
if(PLATFORM_SWITCH AND EXISTS ${CLOUD_VOSK_DIR}/lib/libvosk.a)
    list(APPEND CLOUD_LIBS
        -Wl,--start-group
        ${CLOUD_VOSK_DIR}/lib/libvosk.a
        ${CLOUD_VOSK_DIR}/lib/kaldi-online2.a
        ${CLOUD_VOSK_DIR}/lib/kaldi-decoder.a
        ${CLOUD_VOSK_DIR}/lib/kaldi-ivector.a
        ${CLOUD_VOSK_DIR}/lib/kaldi-gmm.a
        ${CLOUD_VOSK_DIR}/lib/kaldi-tree.a
        ${CLOUD_VOSK_DIR}/lib/kaldi-feat.a
        ${CLOUD_VOSK_DIR}/lib/kaldi-lat.a
        ${CLOUD_VOSK_DIR}/lib/kaldi-lm.a
        ${CLOUD_VOSK_DIR}/lib/kaldi-rnnlm.a
        ${CLOUD_VOSK_DIR}/lib/kaldi-hmm.a
        ${CLOUD_VOSK_DIR}/lib/kaldi-nnet3.a
        ${CLOUD_VOSK_DIR}/lib/kaldi-transform.a
        ${CLOUD_VOSK_DIR}/lib/kaldi-cudamatrix.a
        ${CLOUD_VOSK_DIR}/lib/kaldi-matrix.a
        ${CLOUD_VOSK_DIR}/lib/kaldi-fstext.a
        ${CLOUD_VOSK_DIR}/lib/kaldi-util.a
        ${CLOUD_VOSK_DIR}/lib/kaldi-base.a
        ${CLOUD_VOSK_DIR}/lib/libfst.a
        ${CLOUD_VOSK_DIR}/lib/libfstngram.a
        ${CLOUD_VOSK_DIR}/lib/libneonblas.a
        ${CLOUD_VOSK_DIR}/lib/libcblas.a
        ${CLOUD_VOSK_DIR}/lib/libblas.a
        ${CLOUD_VOSK_DIR}/lib/liblapack.a
        ${CLOUD_VOSK_DIR}/lib/libf2c.a
        -Wl,--end-group)
    list(APPEND CLOUD_INCLUDES ${CLOUD_VOSK_DIR}/include)
    set(CLOUD_HAS_VOSK ON)
endif()

# PDF rendering uses MuPDF when a port is available; without it the download
# page simply reports that PDF viewing is unsupported.
set(CLOUD_PDF_SOURCES "")
set(MUPDF_LIB "")
set(MUPDF_THIRD_LIB "")
set(MUPDF_INCLUDE_DIR "")
option(CLOUD_SLIM_MUPDF "Drop the built-in Source Han Serif CJK font" ON)
if(PLATFORM_SWITCH)
    if(EXISTS ${DEVKITPRO}/portlibs/switch/lib/libmupdf.a AND
       EXISTS ${DEVKITPRO}/portlibs/switch/lib/libmupdf-third.a AND
       EXISTS ${DEVKITPRO}/portlibs/switch/include/mupdf/fitz.h)
        set(MUPDF_LIB ${DEVKITPRO}/portlibs/switch/lib/libmupdf.a)
        set(MUPDF_THIRD_LIB ${DEVKITPRO}/portlibs/switch/lib/libmupdf-third.a)
        set(MUPDF_INCLUDE_DIR ${DEVKITPRO}/portlibs/switch/include)
    endif()
else()
    find_library(MUPDF_LIB mupdf)
    find_library(MUPDF_THIRD_LIB mupdf-third)
    find_path(MUPDF_INCLUDE_DIR mupdf/fitz.h)
endif()
if(MUPDF_LIB AND MUPDF_THIRD_LIB AND MUPDF_INCLUDE_DIR)
    # MuPDF is static and pulls in these codecs, so keep them after the
    # archive on the command line.
    set(MUPDF_DEPS "")
    foreach(dep freetype harfbuzz jpeg png16 bz2 z)
        find_library(MUPDF_DEP_${dep} ${dep})
        if(PLATFORM_SWITCH AND EXISTS
           ${DEVKITPRO}/portlibs/switch/lib/lib${dep}.a)
            set(MUPDF_DEP_${dep}
                ${DEVKITPRO}/portlibs/switch/lib/lib${dep}.a)
        endif()
        if(MUPDF_DEP_${dep})
            list(APPEND MUPDF_DEPS ${MUPDF_DEP_${dep}})
        endif()
    endforeach()
    # Link order matters: libmupdf-third.a bundles a HarfBuzz patched to
    # allocate through MuPDF's fz_* hooks. Listing the portlibs HarfBuzz first
    # keeps libass (mpv's subtitle renderer) on the normal one; otherwise
    # ass_renderer_init crashes in fz_calloc_no_throw with a null context.
    # Most CJK PDFs embed their fonts; MuPDF only needs its built-in CJK
    # fallback for the remaining ones. The bundled Source Han Serif TTC is
    # 24.8 MB, so rebuild noto.c with DroidSansFallbackFull as the fallback
    # and drop the serif collection from the linked image. The non-CJK Noto
    # fallbacks add another 6.4 MB and are only used for fonts that a PDF
    # neither embeds nor names as a Base 14 face, so drop those as well.
    if(PLATFORM_SWITCH AND CLOUD_SLIM_MUPDF AND MUPDF_LIB)
        set(MUPDF_SLIM_DIR ${CMAKE_BINARY_DIR}/mupdf-slim)
        set(MUPDF_SLIM_LIB ${MUPDF_SLIM_DIR}/libmupdf.a)
        file(MAKE_DIRECTORY ${MUPDF_SLIM_DIR})
        execute_process(COMMAND ${CMAKE_COMMAND} -E copy
                        ${MUPDF_LIB} ${MUPDF_SLIM_LIB}
                        RESULT_VARIABLE MUPDF_COPY_RESULT)
        execute_process(
            COMMAND ${CMAKE_C_COMPILER} -c
                    ${CMAKE_SOURCE_DIR}/external/mupdf/noto.c
                    -o ${MUPDF_SLIM_DIR}/noto.o
                    -DTOFU_CJK_LANG -DTOFU_NOTO -D__SWITCH__
                    -I${MUPDF_INCLUDE_DIR}
                    -march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft
                    -fPIC -O2 -ffunction-sections -fdata-sections
            RESULT_VARIABLE MUPDF_NOTO_RESULT)
        if(MUPDF_COPY_RESULT EQUAL 0 AND MUPDF_NOTO_RESULT EQUAL 0)
            execute_process(COMMAND ${CMAKE_AR} r
                            ${MUPDF_SLIM_LIB} ${MUPDF_SLIM_DIR}/noto.o
                            RESULT_VARIABLE MUPDF_AR_RESULT)
            execute_process(COMMAND ${CMAKE_RANLIB} ${MUPDF_SLIM_LIB})
            if(MUPDF_AR_RESULT EQUAL 0)
                set(MUPDF_LIB ${MUPDF_SLIM_LIB})
                message(STATUS "MuPDF: slim fonts (DroidSansFallbackFull only)")
            else()
                message(WARNING "MuPDF: slim archive update failed")
            endif()
        else()
            message(WARNING "MuPDF: slim build failed, keeping full fonts")
        endif()
    endif()

    list(APPEND CLOUD_LIBS ${MUPDF_LIB} ${MUPDF_DEPS} ${MUPDF_THIRD_LIB})
    set(CLOUD_PDF_SOURCES source/pages/pdf_viewer.cpp)
    set(CLOUD_HAS_MUPDF ON)
endif()

if(PLATFORM_SWITCH AND BUILTIN_NSP)
    # nspmini: install the embedded NSP forwarder to the SD card at runtime.
    # Vendored under external/nspmini (lib + headers); install hacbrewpack to
    # build the forwarder itself (scripts/switch-forwarder).
    set(NSPMINI_DIR ${CMAKE_SOURCE_DIR}/external/nspmini)
    list(APPEND CLOUD_LIBS ${NSPMINI_DIR}/lib/libnsp.a)
    list(APPEND CLOUD_INCLUDES ${NSPMINI_DIR}/include)
    add_subdirectory(${CMAKE_SOURCE_DIR}/scripts/switch-forwarder
                     ${CMAKE_BINARY_DIR}/forwarder)
endif()

# SMB drives: libsmb2 speaks the protocol, the app's own socket server serves
# the localhost bridge that hands files to mpv / curl.
list(APPEND CLOUD_LIBS smb2)

# Share address QR in Settings: the generator is exported globally by the
# core library target.
list(APPEND CLOUD_LIBS qrcode)

nxkit_add_app(cloud
        TITLEID "0x010FF000FFFF0102"
        AUTHOR "xbw12138"
        DISPLAY_NAME "AnyCloud"
        ICON "${NXKIT_RESOURCES_DIR}/img/cloud-icon.jpg"
        SOURCES
        source/main.cpp
        source/main_activity.cpp
        source/update_check.cpp
        source/drive/aliyun_drive.cpp
        source/drive/baidu_drive.cpp
        source/drive/connection_store.cpp
        source/drive/ctfile_drive.cpp
        source/drive/ctyun_drive.cpp
        source/drive/drive115.cpp
        source/drive/download_manager.cpp
        source/drive/drive_manager.cpp
        source/drive/drive_provider.cpp
        source/drive/jellyfin_drive.cpp
        source/drive/favorites_store.cpp
        source/drive/listening_store.cpp
        source/drive/music_session.cpp
        source/drive/quark_drive.cpp
        source/drive/recent_store.cpp
        source/drive/playback_store.cpp
        source/drive/smb_bridge.cpp
        source/drive/smb_drive.cpp
        source/drive/smb_session.cpp
        source/drive/thunder_drive.cpp
        source/drive/webdav_drive.cpp
        source/drive/webdav_session.cpp
        source/drive/yun139_drive.cpp
        source/pages/login_page.cpp
        source/pages/jellyfin_login_view.cpp
        source/pages/pairing_login_view.cpp
        source/pages/smb_login_view.cpp
        source/pages/sms_login_view.cpp
        source/pages/webdav_login_view.cpp
        source/pages/file_list_page.cpp
        source/pages/downloads_page.cpp
        source/pages/local_dir_page.cpp
        source/pages/local_file_picker.cpp
        source/pages/pro_code_page.cpp
        source/pages/tip_page.cpp
        source/pages/sd_file_page.cpp
        source/pages/save_backup_page.cpp
        source/pages/screenshot_page.cpp
        source/pages/profile_page.cpp
        source/pages/settings_page.cpp
        source/pages/tv_page.cpp
        source/pages/error_log_page.cpp
        source/pages/http_log_page.cpp
        source/pages/info_page.cpp
        source/pages/player_page.cpp
        source/pages/image_viewer.cpp
        source/pages/text_reader.cpp
        source/pages/bookshelf_page.cpp
        source/pages/recent_page.cpp
        source/pages/comic_reader.cpp
        source/ui/cloud_empty_view.cpp
        source/ui/continue_watching.cpp
        source/ui/cover_image_view.cpp
        source/ui/boot_splash.cpp
        source/ui/status_bar.cpp
        source/ui/now_playing_overlay.cpp
        source/ui/perf_overlay.cpp
        source/ui/popup.cpp
        source/ui/qr_view.cpp
        source/ui/loading_spinner.cpp
        source/util/audio_name.cpp
        source/util/announcement.cpp
        source/util/analytics.cpp
        source/util/archive_extract.cpp
        source/util/book_library.cpp
        source/util/book_text.cpp
        source/util/comic_book.cpp
        source/util/zip_reader.cpp
        source/util/config_backup.cpp
        source/util/crypto.cpp
        source/util/error_log.cpp
        source/util/file_upload.cpp
        source/util/hls_relay.cpp
        source/util/http_headers.cpp
        source/util/iptv_source.cpp
        source/util/live_asr.cpp
        source/util/live_lines.cpp
        source/util/keep_awake.cpp
        source/util/logo_cache.cpp
        source/util/media_order.cpp
        source/util/music_meta.cpp
        source/util/pro_util.cpp
        source/util/range_relay.cpp
        source/util/save_backup.cpp
        source/util/sd_share.cpp
        source/util/sub_search.cpp
        source/util/text_encoding.cpp
        source/util/time_sync.cpp
        source/util/trace_log.cpp
        source/util/video_meta.cpp
        source/util/gbk_table.cpp
        source/util/zip_extract.cpp
        source/util/zip_writer.cpp
        ${CLOUD_PDF_SOURCES}
        LIBS
        ${CLOUD_LIBS}
        )

if(PLATFORM_SWITCH)
    # The libnx DNS resolver is not safe for concurrent lookups; route every
    # reference through the serialising wrappers defined in source/main.cpp.
    target_link_options(cloud PRIVATE
        "-Wl,--wrap=getaddrinfo" "-Wl,--wrap=gethostbyname")
endif()

if(CLOUD_HAS_WEBP)
    target_include_directories(cloud PRIVATE ${WEBP_INCLUDE_DIR})
    target_compile_definitions(cloud PRIVATE CLOUD_HAS_WEBP)
endif()

if(ZLIB_LIBRARY AND ZLIB_INCLUDE_DIR)
    target_include_directories(cloud PRIVATE ${ZLIB_INCLUDE_DIR})
endif()

if(CLOUD_HAS_ARCHIVE)
    target_include_directories(cloud PRIVATE ${ARCHIVE_INCLUDE_DIR})
endif()

if(CLOUD_HAS_JPEG)
    target_include_directories(cloud PRIVATE ${JPEG_INCLUDE_DIR})
    target_compile_definitions(cloud PRIVATE CLOUD_HAS_JPEG)
endif()

if(CLOUD_HAS_MUPDF)
    target_include_directories(cloud PRIVATE ${MUPDF_INCLUDE_DIR})
    target_compile_definitions(cloud PRIVATE CLOUD_HAS_MUPDF)
endif()

if(CLOUD_HAS_VOSK)
    target_include_directories(cloud PRIVATE ${CLOUD_VOSK_DIR}/include)
    target_compile_definitions(cloud PRIVATE CLOUD_HAS_VOSK)
endif()

if(PLATFORM_SWITCH AND BUILTIN_NSP)
    target_include_directories(cloud PRIVATE ${CLOUD_INCLUDES})
    target_compile_definitions(cloud PRIVATE BUILTIN_NSP)
    # Build (and embed) the forwarder NSP before packaging the NRO romfs.
    add_dependencies(cloud.nro nsp_forwarder.nsp)
endif()

if(PLATFORM_SWITCH)
    # 丢弃未被引用的函数/数据段，体积主要来自静态链接的 mpv/ffmpeg/mupdf。
    target_link_options(cloud PRIVATE -Wl,--gc-sections)
endif()

