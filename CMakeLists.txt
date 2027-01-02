cmake_minimum_required(VERSION 3.16)

project(PSCordia VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(PSCORDIA_ENABLE_DAVE "Link discord/libdave + mlspp + OpenSSL for DAVE Voice E2EE" OFF)
option(PSCORDIA_BUILD_TESTS "Build host unit tests (non-PS4 builds)" OFF)

set(PSCORDIA_SHARED_SOURCES
    src/core/config.cpp
    src/core/logger.cpp
    src/discord/models.cpp
    src/ipc/ipc_protocol.cpp
)

set(PSCORDIA_RUNTIME_SOURCES
    src/daemon/daemon_runtime.cpp
    src/platform/ps4_notifier.cpp
    src/platform/ps4_video_capture.cpp
    src/platform/ps4_game_tracker.cpp
    src/platform/ps4_random.cpp
    src/discord/auth_profile.cpp
    src/discord/curl_tls.cpp
    src/discord/tls_websocket.cpp
    src/discord/rest_client.cpp
    src/discord/gateway_client.cpp
    src/voice/dave_session.cpp
    src/voice/voice_engine.cpp
    src/voice/stream_engine.cpp
    src/ipc/ipc_server.cpp
    src/ipc/audio_frame_bridge.cpp
    src/ipc/video_frame_bridge.cpp
)

set(PSCORDIA_DAEMON_SOURCES
    src/platform/ps4_audio.cpp
    src/platform/ps4_daemon_system.cpp
    src/daemon/daemon_main.cpp
)

set(PSCORDIA_UI_SOURCES
    src/platform/ps4_audio.cpp
    src/platform/ps4_system.cpp
    src/platform/ps4_daemon_installer.cpp
    src/platform/ps4_pad.cpp
    src/platform/ps4_ime.cpp
    src/ipc/ipc_client.cpp
    src/discord/qrcodegen.cpp
    src/discord/remote_auth.cpp
    src/ui/avatar_cache.cpp
    src/ui/chat_image_util.cpp
    src/ui/chat_image_cache.cpp
    src/ui/video_decoder_client.cpp
    src/ui/app_ui.cpp
    src/ui/ui_main.cpp
)

if(PS4)
    if(DEFINED ENV{OPENORBIS})
        set(OPENORBIS_DIR "$ENV{OPENORBIS}")
    else()
        set(OPENORBIS_DIR "/opt/pacbrew/ps4/openorbis")
    endif()

    # --------------------------------------------------------------------------
    # Librerías compartidas (Core + Runtime del daemon reutilizable en UI)
    # --------------------------------------------------------------------------
    add_library(pscordia_shared STATIC ${PSCORDIA_SHARED_SOURCES})
    target_include_directories(pscordia_shared PUBLIC
        "${CMAKE_SOURCE_DIR}/include"
        "${OPENORBIS_DIR}/usr/include"
    )

    add_library(pscordia_runtime STATIC ${PSCORDIA_RUNTIME_SOURCES})
    target_include_directories(pscordia_runtime PUBLIC
        "${CMAKE_SOURCE_DIR}/include"
        "${OPENORBIS_DIR}/usr/include"
        "${OPENORBIS_DIR}/usr/include/opus"
    )
    target_link_directories(pscordia_runtime PUBLIC
        "${OPENORBIS_DIR}/lib"
        "${OPENORBIS_DIR}/usr/lib"
    )
    target_link_libraries(pscordia_runtime PUBLIC
        pscordia_shared
        curl
        mbedtls
        mbedx509
        mbedcrypto
        opus
        sodium
        z
    )
    target_link_options(pscordia_runtime INTERFACE "--wrap=sysconf")

    if(PSCORDIA_ENABLE_DAVE)
        list(PREPEND CMAKE_PREFIX_PATH "${OPENORBIS_DIR}/usr")
        set(OPENSSL_ROOT_DIR "${OPENORBIS_DIR}/usr")
        set(OPENSSL_USE_STATIC_LIBS TRUE)
        set(OPENSSL_INCLUDE_DIR "${OPENORBIS_DIR}/usr/include")
        set(OPENSSL_CRYPTO_LIBRARY "${OPENORBIS_DIR}/usr/lib/libcrypto.a")
        find_package(OpenSSL REQUIRED)
        find_package(MLSPP REQUIRED)
        if(TARGET Threads::Threads)
            set_target_properties(Threads::Threads PROPERTIES
                INTERFACE_LINK_OPTIONS ""
                INTERFACE_LINK_LIBRARIES ""
            )
        endif()
        if(TARGET OpenSSL::Crypto)
            set_target_properties(OpenSSL::Crypto PROPERTIES
                INTERFACE_LINK_OPTIONS ""
                INTERFACE_LINK_LIBRARIES ""
            )
        endif()
        target_compile_definitions(pscordia_runtime PUBLIC PSCORDIA_ENABLE_DAVE=1 DAVE_STATIC)
        target_link_libraries(pscordia_runtime PUBLIC
            dave
            MLSPP::mlspp
            OpenSSL::Crypto
        )
    else()
        target_compile_definitions(pscordia_runtime PUBLIC PSCORDIA_ENABLE_DAVE=0)
    endif()

    # --------------------------------------------------------------------------
    # Target 1: pscordiad (Daemon independiente: ELF + FSELF)
    # --------------------------------------------------------------------------
    add_executable(pscordiad ${PSCORDIA_DAEMON_SOURCES})
    set_target_properties(pscordiad PROPERTIES OUTPUT_NAME "pscordiad.elf")

    target_compile_definitions(pscordiad PRIVATE PSCORDIA_STATIC_ORBIS_AUDIO=0)
    target_link_libraries(pscordiad PRIVATE
        pscordia_runtime
        SceUserService
        SceSysmodule
        SceNet
        SceNetCtl
        SceSystemService
    )
    target_link_options(pscordiad PRIVATE
        "--wrap=sceKernelReserveVirtualRange"
        "--wrap=sceKernelMapNamedSystemFlexibleMemory"
        "--wrap=sceLibcMspaceCreate"
        "--wrap=sceKernelReleaseFlexibleMemory"
        "--wrap=sceKernelMunmap"
    )

    set(DAEMON_AUTH_INFO "000000000000000000000000001C004000FF000000000080000000000000000000000000000000000000008000400040000000000000008000000000000000080040FFFF000000F000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000")
    # Preparar staging limpio para add_pkg (también usado para empaquetar PSCD00002 dentro del PKG)
    set(PKG_STAGING_DIR "${CMAKE_BINARY_DIR}/pkg_staging")
    file(MAKE_DIRECTORY "${PKG_STAGING_DIR}/sce_sys/about")
    file(MAKE_DIRECTORY "${PKG_STAGING_DIR}/sce_module")
    file(MAKE_DIRECTORY "${PKG_STAGING_DIR}/assets/fonts")
    file(MAKE_DIRECTORY "${PKG_STAGING_DIR}/assets/daemon")
    file(MAKE_DIRECTORY "${PKG_STAGING_DIR}/assets/plugins")
    if(NOT EXISTS "${PKG_STAGING_DIR}/assets/daemon/eboot.bin")
        file(WRITE "${PKG_STAGING_DIR}/assets/daemon/eboot.bin" "")
    endif()
    if(NOT EXISTS "${PKG_STAGING_DIR}/assets/plugins/pscordia_audio.prx")
        file(WRITE "${PKG_STAGING_DIR}/assets/plugins/pscordia_audio.prx" "")
    endif()

    set(PRX_CLANG "${OPENORBIS_DIR}/bin/clang")
    if(NOT EXISTS "${PRX_CLANG}")
        find_program(PRX_CLANG clang)
    endif()
    set(PRX_LD "${OPENORBIS_DIR}/bin/ld.lld")
    if(NOT EXISTS "${PRX_LD}")
        find_program(PRX_LD ld.lld)
    endif()
    set(PRX_LINK_SCRIPT "${OPENORBIS_DIR}/link.x")
    if(NOT EXISTS "${PRX_LINK_SCRIPT}")
        set(PRX_LINK_SCRIPT "${OPENORBIS_DIR}/lib/link.x")
    endif()

    add_custom_command(
        OUTPUT "${CMAKE_BINARY_DIR}/pscordia_audio.prx"
        COMMAND "${PRX_CLANG}"
            --target=x86_64-pc-linux-gnu -ffreestanding -nostdlib -fno-builtin -fPIC -fvisibility=hidden
            -isysroot "${OPENORBIS_DIR}" -isystem "${OPENORBIS_DIR}/include"
            -c "${CMAKE_SOURCE_DIR}/plugin/crtprx.c"
            -o "${CMAKE_BINARY_DIR}/pscordia_crtprx.o"
        COMMAND "${PRX_CLANG}"
            --target=x86_64-pc-freebsd12-elf -ffreestanding -fno-builtin -fPIC -fvisibility=hidden -funwind-tables -O2 -Wall -std=gnu11
            -isysroot "${OPENORBIS_DIR}" -isystem "${OPENORBIS_DIR}/include"
            -c "${CMAKE_SOURCE_DIR}/plugin/pscordia_audio.c"
            -o "${CMAKE_BINARY_DIR}/pscordia_audio.o"
        COMMAND "${PRX_LD}"
            -m elf_x86_64 -pie --script "${PRX_LINK_SCRIPT}" -e _init --eh-frame-hdr
            "-L${OPENORBIS_DIR}/lib"
            -o "${CMAKE_BINARY_DIR}/pscordia_audio.elf"
            "${CMAKE_BINARY_DIR}/pscordia_crtprx.o"
            "${CMAKE_BINARY_DIR}/pscordia_audio.o"
            -lSceLibcInternal -lkernel -lSceAudioOut -lSceUserService -lSceSysmodule
        COMMAND ${CMAKE_COMMAND} -E env "OO_PS4_TOOLCHAIN=${OPENORBIS_DIR}"
            "${OPENORBIS_DIR}/bin/create-fself"
            "-in=${CMAKE_BINARY_DIR}/pscordia_audio.elf"
            "-out=${CMAKE_BINARY_DIR}/pscordia_audio.oelf"
            "--lib=${CMAKE_BINARY_DIR}/pscordia_audio.prx"
            "--paid" "0x3800000000000011"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${PKG_STAGING_DIR}/assets/plugins"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_BINARY_DIR}/pscordia_audio.prx" "${PKG_STAGING_DIR}/assets/plugins/pscordia_audio.prx"
        DEPENDS
            "${CMAKE_SOURCE_DIR}/plugin/crtprx.c"
            "${CMAKE_SOURCE_DIR}/plugin/pscordia_audio.c"
        VERBATIM
    )
    add_custom_target(pscordia_audio_prx ALL DEPENDS "${CMAKE_BINARY_DIR}/pscordia_audio.prx")

    add_custom_command(
        OUTPUT "${CMAKE_BINARY_DIR}/pscordiad.self"
        COMMAND ${CMAKE_COMMAND} -E env "OO_PS4_TOOLCHAIN=${OPENORBIS_DIR}"
            "${OPENORBIS_DIR}/bin/create-fself"
            "-in=${CMAKE_BINARY_DIR}/pscordiad.elf"
            "-out=${CMAKE_BINARY_DIR}/pscordiad.oelf"
            "--eboot" "${CMAKE_BINARY_DIR}/pscordiad.self"
            "--ptype" "fake"
            "--paid" "0x3800000000000011"
            "--authinfo" "${DAEMON_AUTH_INFO}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${PKG_STAGING_DIR}/assets/daemon"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_BINARY_DIR}/pscordiad.self" "${PKG_STAGING_DIR}/assets/daemon/eboot.bin"
        DEPENDS pscordiad
        VERBATIM
    )
    add_custom_target(pscordiad_self ALL DEPENDS "${CMAKE_BINARY_DIR}/pscordiad.self")

    # --------------------------------------------------------------------------
    # Target 2: pscordia_ui (App gráfica SDL2 con fallback DaemonRuntime embebido -> PSCordia.pkg)
    # --------------------------------------------------------------------------
    add_executable(pscordia_ui ${PSCORDIA_UI_SOURCES})

    target_include_directories(pscordia_ui PRIVATE
        "${CMAKE_SOURCE_DIR}/include"
        "${OPENORBIS_DIR}/usr/include"
        "${OPENORBIS_DIR}/usr/include/SDL2"
    )
    target_link_directories(pscordia_ui PRIVATE
        "${OPENORBIS_DIR}/lib"
        "${OPENORBIS_DIR}/usr/lib"
    )

    target_link_libraries(pscordia_ui PRIVATE
        pscordia_runtime
        SDL2_ttf
        freetype
        png
        SDL2
        samplerate
        avcodec
        swresample
        swscale
        avutil
        z
        bz2
        SceVideoOut
        ScePigletv2VSH
        SceSysUtil
        SceAudioOut
        SceAudioIn
        ScePad
        SceImeDialog
        SceCommonDialog
        SceUserService
        SceSysmodule
        SceNet
        SceNetCtl
        SceSystemService
    )
    target_compile_definitions(pscordia_ui PRIVATE PSCORDIA_ENABLE_VIDEO=1 PSCORDIA_STATIC_ORBIS_AUDIO=1)

    if(EXISTS "/opt/pscordia-assets")
        file(COPY "/opt/pscordia-assets/" DESTINATION "${PKG_STAGING_DIR}")
    endif()

    if(EXISTS "${CMAKE_SOURCE_DIR}/assets/ps4")
        file(COPY "${CMAKE_SOURCE_DIR}/assets/ps4/" DESTINATION "${PKG_STAGING_DIR}")
    endif()

    if(NOT EXISTS "${PKG_STAGING_DIR}/sce_sys/icon0.png")
        message(FATAL_ERROR "Missing ${PKG_STAGING_DIR}/sce_sys/icon0.png")
    endif()

    set(PSCORDIA_APP_VER "01.66" CACHE STRING "PS4 param.sfo APP_VER (XX.YY)")
    add_dependencies(pscordia_ui pscordiad_self pscordia_audio_prx)
    add_self(pscordia_ui)
    # ATTRIBUTE bit 1 (0x2): assign Cross (X) as Enter in PS4 Common Dialog / IME keyboard.
    add_pkg(pscordia_ui "${PKG_STAGING_DIR}" "PSCD00001" "PSCordia" "${PSCORDIA_APP_VER}" 2)
else()
    option(PSCORDIA_BUILD_DEMO_RENDER "Build host SDL2 showcase media renderer" OFF)

    # Compilación en host (para verificar lógica compartida, protocolo IPC y tests)
    add_library(pscordia_shared STATIC ${PSCORDIA_SHARED_SOURCES})
    target_include_directories(pscordia_shared PUBLIC "${CMAKE_SOURCE_DIR}/include")

    find_package(nlohmann_json QUIET)
    if(TARGET nlohmann_json::nlohmann_json)
        target_link_libraries(pscordia_shared PUBLIC nlohmann_json::nlohmann_json)
    endif()

    if(PSCORDIA_BUILD_TESTS)
        enable_testing()
        find_package(Threads REQUIRED)
        find_package(PkgConfig REQUIRED)
        pkg_check_modules(SODIUM REQUIRED IMPORTED_TARGET libsodium)
        pkg_check_modules(OPUS REQUIRED IMPORTED_TARGET opus)
        pkg_check_modules(LIBPNG REQUIRED IMPORTED_TARGET libpng)
        pkg_check_modules(SDL2_TEST REQUIRED IMPORTED_TARGET sdl2)
        pkg_check_modules(CURL_TEST REQUIRED IMPORTED_TARGET libcurl)
        pkg_check_modules(AVCODEC_TEST REQUIRED IMPORTED_TARGET libavcodec)
        pkg_check_modules(SWSCALE_TEST REQUIRED IMPORTED_TARGET libswscale)
        pkg_check_modules(AVUTIL_TEST REQUIRED IMPORTED_TARGET libavutil)
        find_path(MBEDTLS_INCLUDE_DIR mbedtls/ssl.h REQUIRED)
        find_library(MBEDTLS_LIBRARY mbedtls REQUIRED)
        find_library(MBEDX509_LIBRARY mbedx509 REQUIRED)
        find_library(MBEDCRYPTO_LIBRARY mbedcrypto REQUIRED)
        add_executable(pscordia_tests
            tests/test_core.cpp
            src/daemon/daemon_runtime.cpp
            src/platform/ps4_audio.cpp
            src/platform/ps4_daemon_installer.cpp
            src/platform/ps4_game_tracker.cpp
            src/platform/ps4_notifier.cpp
            src/platform/ps4_random.cpp
            src/ipc/ipc_server.cpp
            src/ipc/audio_frame_bridge.cpp
            src/ipc/video_frame_bridge.cpp
            src/platform/ps4_video_capture.cpp
            src/discord/auth_profile.cpp
            src/discord/curl_tls.cpp
            src/discord/gateway_client.cpp
            src/discord/rest_client.cpp
            src/discord/tls_websocket.cpp
            src/voice/dave_session.cpp
            src/voice/voice_engine.cpp
            src/voice/stream_engine.cpp
            src/ui/chat_image_util.cpp
            src/ui/chat_image_cache.cpp
            plugin/pscordia_audio.c
        )
        set_source_files_properties(plugin/pscordia_audio.c PROPERTIES LANGUAGE C COMPILE_OPTIONS "-std=c11")
        target_compile_definitions(pscordia_tests PRIVATE PSCORDIA_ENABLE_DAVE=0 PSCORDIA_ENABLE_VIDEO=1 PSC_PRX_HOST_TEST=1)
        target_include_directories(pscordia_tests PRIVATE ${MBEDTLS_INCLUDE_DIR} "${CMAKE_SOURCE_DIR}/plugin")
        target_link_libraries(pscordia_tests PRIVATE
            pscordia_shared
            PkgConfig::SODIUM
            PkgConfig::OPUS
            PkgConfig::LIBPNG
            PkgConfig::SDL2_TEST
            PkgConfig::CURL_TEST
            PkgConfig::AVCODEC_TEST
            PkgConfig::SWSCALE_TEST
            PkgConfig::AVUTIL_TEST
            ${MBEDTLS_LIBRARY}
            ${MBEDX509_LIBRARY}
            ${MBEDCRYPTO_LIBRARY}
            Threads::Threads
        )
        add_test(NAME pscordia_core_tests COMMAND pscordia_tests)
    endif()

    if(PSCORDIA_BUILD_DEMO_RENDER)
        find_package(PkgConfig REQUIRED)
        pkg_check_modules(SDL2 REQUIRED IMPORTED_TARGET sdl2)
        pkg_check_modules(SDL2_TTF REQUIRED IMPORTED_TARGET SDL2_ttf)
        pkg_check_modules(LIBPNG_DEMO REQUIRED IMPORTED_TARGET libpng)
        add_executable(pscordia_demo_render
            tools/demo_render.cpp
            src/ui/app_ui.cpp
            src/ui/chat_image_util.cpp
            src/discord/qrcodegen.cpp
        )
        target_include_directories(pscordia_demo_render PRIVATE "${CMAKE_SOURCE_DIR}/include")
        target_link_libraries(pscordia_demo_render PRIVATE
            pscordia_shared
            PkgConfig::SDL2
            PkgConfig::SDL2_TTF
            PkgConfig::LIBPNG_DEMO
        )
    endif()
endif()
