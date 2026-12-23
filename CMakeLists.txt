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
    src/platform/ps4_audio.cpp
    src/platform/ps4_video_capture.cpp
    src/platform/ps4_game_tracker.cpp
    src/platform/ps4_random.cpp
    src/discord/auth_profile.cpp
    src/discord/tls_websocket.cpp
    src/discord/rest_client.cpp
    src/discord/gateway_client.cpp
    src/voice/dave_session.cpp
    src/voice/voice_engine.cpp
    src/voice/stream_engine.cpp
    src/ipc/ipc_server.cpp
    src/ipc/video_frame_bridge.cpp
)

set(PSCORDIA_DAEMON_SOURCES
    src/platform/ps4_daemon_system.cpp
    src/daemon/daemon_main.cpp
)

set(PSCORDIA_UI_SOURCES
    src/platform/ps4_system.cpp
    src/platform/ps4_daemon_installer.cpp
    src/platform/ps4_pad.cpp
    src/platform/ps4_ime.cpp
    src/ipc/ipc_client.cpp
    src/discord/qrcodegen.cpp
    src/discord/remote_auth.cpp
    src/ui/avatar_cache.cpp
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
    )

    set(DAEMON_AUTH_INFO "000000000000000000000000001C004000FF000000000080000000000000000000000000000000000000008000400040000000000000008000000000000000080040FFFF000000F000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000")
    # Preparar staging limpio para add_pkg (también usado para empaquetar PSCD00002 dentro del PKG)
    set(PKG_STAGING_DIR "${CMAKE_BINARY_DIR}/pkg_staging")
    file(MAKE_DIRECTORY "${PKG_STAGING_DIR}/sce_sys/about")
    file(MAKE_DIRECTORY "${PKG_STAGING_DIR}/sce_module")
    file(MAKE_DIRECTORY "${PKG_STAGING_DIR}/assets/fonts")
    file(MAKE_DIRECTORY "${PKG_STAGING_DIR}/assets/daemon")
    if(NOT EXISTS "${PKG_STAGING_DIR}/assets/daemon/eboot.bin")
        file(WRITE "${PKG_STAGING_DIR}/assets/daemon/eboot.bin" "")
    endif()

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
    target_compile_definitions(pscordia_ui PRIVATE PSCORDIA_ENABLE_VIDEO=1)

    if(EXISTS "/opt/pscordia-assets")
        file(COPY "/opt/pscordia-assets/" DESTINATION "${PKG_STAGING_DIR}")
    endif()

    if(EXISTS "${CMAKE_SOURCE_DIR}/assets/ps4")
        file(COPY "${CMAKE_SOURCE_DIR}/assets/ps4/" DESTINATION "${PKG_STAGING_DIR}")
    endif()

    if(NOT EXISTS "${PKG_STAGING_DIR}/sce_sys/icon0.png")
        message(FATAL_ERROR "Missing ${PKG_STAGING_DIR}/sce_sys/icon0.png")
    endif()

    add_dependencies(pscordia_ui pscordiad_self)
    add_self(pscordia_ui)
    add_pkg(pscordia_ui "${PKG_STAGING_DIR}" "PSCD00001" "PSCordia" "01.00")
else()
    # Compilación en host (para verificar lógica compartida, protocolo IPC y tests)
    add_library(pscordia_shared STATIC ${PSCORDIA_SHARED_SOURCES})
    target_include_directories(pscordia_shared PUBLIC "${CMAKE_SOURCE_DIR}/include")

    find_package(nlohmann_json QUIET)
    if(TARGET nlohmann_json::nlohmann_json)
        target_link_libraries(pscordia_shared PUBLIC nlohmann_json::nlohmann_json)
    endif()

    if(PSCORDIA_BUILD_TESTS)
        enable_testing()
        add_executable(pscordia_tests tests/test_core.cpp)
        target_link_libraries(pscordia_tests PRIVATE pscordia_shared)
        add_test(NAME pscordia_core_tests COMMAND pscordia_tests)
    endif()
endif()
