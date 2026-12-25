cmake_minimum_required(VERSION 3.16)

# Lock a predictable macOS deployment target for standalone Darwin builds
# unless the caller (or MACOSX_DEPLOYMENT_TARGET) explicitly sets one.
# Must run before project() so CMake initializes compiler flags accordingly.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(_artc_target_macos OFF)
    if(DEFINED CMAKE_SYSTEM_NAME)
        if(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
            set(_artc_target_macos ON)
        endif()
    elseif(CMAKE_HOST_SYSTEM_NAME STREQUAL "Darwin" AND NOT CMAKE_TOOLCHAIN_FILE)
        set(_artc_target_macos ON)
    endif()
    if(_artc_target_macos
       AND (NOT DEFINED CMAKE_OSX_DEPLOYMENT_TARGET OR CMAKE_OSX_DEPLOYMENT_TARGET STREQUAL "")
       AND "$ENV{MACOSX_DEPLOYMENT_TARGET}" STREQUAL "")
        set(CMAKE_OSX_DEPLOYMENT_TARGET "12.0" CACHE STRING
            "Minimum macOS deployment target")
    endif()
endif()

project(artemis_runtime VERSION 0.1.0 LANGUAGES C CXX)

# Needed early: the INSTALL_INTERFACE include paths below are expressed with
# these variables, and they must be defined before the targets are created.
include(GNUInstallDirs)

# Preserve standalone defaults without creating windows/tools in consumers.
set(_artc_standalone OFF)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(_artc_standalone ON)
    if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
        set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
    endif()
endif()
option(ARTC_BUILD_CLI "Build host CLI test tool (artc)" ${_artc_standalone})
option(ARTC_BUILD_JNI "Build Android JNI layer (libartemis.so)" OFF)
option(ARTC_BUILD_TESTS "Build the host regression suite" OFF)
option(ARTC_TEST_GLES "Run compositor regressions using EGL/GLES" OFF)
option(ARTC_TEST_CGL "Run compositor regressions on a macOS CGL context" OFF)
set(_artc_mac_default OFF)
if(_artc_standalone AND CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    set(_artc_mac_default ON)
endif()
option(ARTC_BUILD_MAC_HOST "Build the native macOS GL host" ${_artc_mac_default})
if(ARTC_BUILD_MAC_HOST AND NOT CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    message(FATAL_ERROR "The Cocoa macOS host requires a macOS toolchain")
endif()
include(cmake/ArtemisBackends.cmake)

# ---- vendored Lua 5.1.5 (static, no standalone interpreters) ----
file(GLOB LUA_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/third_party/lua-5.1.5/src/*.c)
list(FILTER LUA_SOURCES EXCLUDE REGEX "/lua\\.c$|/luac\\.c$")
add_library(lua51 STATIC ${LUA_SOURCES})
set_target_properties(lua51 PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(lua51 PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/third_party/lua-5.1.5/src>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/artemis-runtime/third_party/lua-5.1.5/src>)
if(UNIX)
    target_compile_definitions(lua51 PRIVATE LUA_USE_POSIX)
endif()
# NDK r28 defaults to _FORTIFY_SOURCE=3, which false-positives inside Lua 5.1's
# GC sweep (strchr FORTIFY abort in luaC_step during luaL_openlibs). Lua 5.1
# predates FORTIFY hardening; disable it for this vendored build on Android.
if(ANDROID)
    target_compile_options(lua51 PRIVATE -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0)
endif()

# ---- shared dependencies (lua, zlib, threads, optional FFmpeg) ----
find_package(ZLIB REQUIRED)
set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)
add_library(artemis_deps INTERFACE)
target_include_directories(artemis_deps INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/artemis-runtime>)
target_link_libraries(artemis_deps INTERFACE lua51 ZLIB::ZLIB Threads::Threads)

# Movie playback uses FFmpeg when the host provides it; the video decoder
# compiles to a stub otherwise.
option(ARTC_ENABLE_FFMPEG "Decode Artemis movies with FFmpeg" ON)
option(ARTC_REQUIRE_FFMPEG "Fail configuration unless movie decoding is enabled" OFF)
set(ARTC_FFMPEG_ROOT "" CACHE PATH "Optional explicit FFmpeg installation prefix")
set(_artc_ffmpeg_enabled OFF)
if(ARTC_ENABLE_FFMPEG)
    if(ARTC_FFMPEG_ROOT)
        find_path(_artc_explicit_ff_inc libavformat/avformat.h
            PATHS "${ARTC_FFMPEG_ROOT}"
            PATH_SUFFIXES include
            NO_DEFAULT_PATH)
        set(_artc_explicit_ff_libs "")
        set(_artc_explicit_ff_ok ON)
        foreach(_lib avformat avcodec avutil swresample swscale)
            unset(_artc_explicit_ff_${_lib} CACHE)
            find_library(_artc_explicit_ff_${_lib} NAMES ${_lib}
                PATHS "${ARTC_FFMPEG_ROOT}"
                PATH_SUFFIXES lib
                NO_DEFAULT_PATH)
            if(_artc_explicit_ff_${_lib})
                list(APPEND _artc_explicit_ff_libs "${_artc_explicit_ff_${_lib}}")
            else()
                set(_artc_explicit_ff_ok OFF)
            endif()
        endforeach()
        if(NOT _artc_explicit_ff_inc OR NOT _artc_explicit_ff_ok)
            message(FATAL_ERROR
                "ARTC_FFMPEG_ROOT='${ARTC_FFMPEG_ROOT}' does not contain a complete "
                "FFmpeg installation (avformat/avcodec/avutil/swresample/swscale).")
        endif()
        target_include_directories(artemis_deps INTERFACE
            $<BUILD_INTERFACE:${_artc_explicit_ff_inc}>)
        target_link_libraries(artemis_deps INTERFACE ${_artc_explicit_ff_libs})
        target_compile_definitions(artemis_deps INTERFACE ARTC_HAS_FFMPEG=1)
        set(_artc_ffmpeg_enabled ON)
    elseif(FFMPEG_FOUND)
        target_include_directories(artemis_deps INTERFACE $<BUILD_INTERFACE:${FFMPEG_INCLUDE_DIRS}>)
        target_link_libraries(artemis_deps INTERFACE ${FFMPEG_LIBRARIES})
        target_compile_definitions(artemis_deps INTERFACE ARTC_HAS_FFMPEG=1)
        set(_artc_ffmpeg_enabled ON)
    elseif(NOT CMAKE_CROSSCOMPILING)
        find_package(PkgConfig QUIET)
        if(PkgConfig_FOUND)
            pkg_check_modules(ARTC_FFMPEG QUIET
                libavformat libavcodec libavutil libswresample libswscale)
            if(ARTC_FFMPEG_FOUND)
                target_include_directories(artemis_deps INTERFACE
                    $<BUILD_INTERFACE:${ARTC_FFMPEG_INCLUDE_DIRS}>)
                if(ARTC_FFMPEG_LINK_LIBRARIES)
                    target_link_libraries(artemis_deps INTERFACE ${ARTC_FFMPEG_LINK_LIBRARIES})
                else()
                    target_link_directories(artemis_deps INTERFACE ${ARTC_FFMPEG_LIBRARY_DIRS})
                    target_link_libraries(artemis_deps INTERFACE ${ARTC_FFMPEG_LIBRARIES})
                endif()
                target_compile_definitions(artemis_deps INTERFACE ARTC_HAS_FFMPEG=1)
                set(_artc_ffmpeg_enabled ON)
            endif()
        endif()
        if(NOT _artc_ffmpeg_enabled)
            # Fallback when pkg-config is absent (e.g. Homebrew ffmpeg without pkgconf).
            set(_artc_ffmpeg_hints
                /opt/homebrew/opt/ffmpeg
                /opt/homebrew
                /usr/local/opt/ffmpeg
                /usr/local)
            find_path(_artc_ffmpeg_inc libavformat/avformat.h
                HINTS ${_artc_ffmpeg_hints}
                PATH_SUFFIXES include)
            set(_artc_ffmpeg_libs "")
            set(_artc_ffmpeg_all_found ON)
            foreach(_lib avformat avcodec avutil swresample swscale)
                find_library(_artc_ff_${_lib} NAMES ${_lib}
                    HINTS ${_artc_ffmpeg_hints}
                    PATH_SUFFIXES lib)
                if(_artc_ff_${_lib})
                    list(APPEND _artc_ffmpeg_libs "${_artc_ff_${_lib}}")
                else()
                    set(_artc_ffmpeg_all_found OFF)
                endif()
            endforeach()
            if(_artc_ffmpeg_inc AND _artc_ffmpeg_all_found)
                target_include_directories(artemis_deps INTERFACE
                    $<BUILD_INTERFACE:${_artc_ffmpeg_inc}>)
                target_link_libraries(artemis_deps INTERFACE ${_artc_ffmpeg_libs})
                target_compile_definitions(artemis_deps INTERFACE ARTC_HAS_FFMPEG=1)
                set(_artc_ffmpeg_enabled ON)
            endif()
        endif()
    endif()
endif()
if(ARTC_REQUIRE_FFMPEG AND NOT _artc_ffmpeg_enabled)
    message(FATAL_ERROR
        "This build requires FFmpeg movie decoding. Enable ARTC_ENABLE_FFMPEG and "
        "install the libavformat/libavcodec/libavutil/libswresample/libswscale "
        "development packages with pkg-config metadata (macOS: brew install pkgconf ffmpeg).")
endif()
if(_artc_ffmpeg_enabled)
    message(STATUS "Artemis video: FFmpeg enabled")
else()
    message(STATUS "Artemis video: disabled (decoder stub)")
endif()

# ---- core engine (portable: pack/config/script/log/render/audio) ----
file(GLOB_RECURSE ARTC_CORE_SOURCES CONFIGURE_DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/src/pack/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/config/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/script/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/log/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/render/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/audio/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/save/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/input/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/util/*.cpp)
# Ensure Phase 0 GL capability and Core VAO/VBO stream units are explicitly wired.
list(APPEND ARTC_CORE_SOURCES
    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/gl_caps.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/render/quad_vertex_stream.cpp")
list(REMOVE_DUPLICATES ARTC_CORE_SOURCES)
# Compile exactly one Audio::Impl. Other backends remain available to hosts.
if(_artc_audio STREQUAL "APPLE")
    enable_language(OBJCXX)
    list(REMOVE_ITEM ARTC_CORE_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/src/audio/audio.cpp")
    list(APPEND ARTC_CORE_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/src/platform/apple/audio_apple.mm")
    set_source_files_properties(
        "${CMAKE_CURRENT_SOURCE_DIR}/src/platform/apple/audio_apple.mm"
        PROPERTIES LANGUAGE OBJCXX)
endif()
add_library(artemis_core STATIC ${ARTC_CORE_SOURCES})
add_library(artemis::core ALIAS artemis_core)
set_target_properties(artemis_core PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_compile_features(artemis_core PUBLIC cxx_std_17)
# Version string for hosts/tools (artc --version); consumers see it too.
target_compile_definitions(artemis_core PUBLIC ARTC_VERSION="${PROJECT_VERSION}")
target_compile_options(artemis_core PRIVATE -Wall -Wextra)
if(_artc_graphics STREQUAL "DESKTOP_GL")
    target_compile_options(artemis_core PRIVATE -Wno-deprecated-declarations)
endif()
target_include_directories(artemis_core PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/render
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party)
target_link_libraries(artemis_core PUBLIC artemis_deps artemis_platform)

# ---- shared desktop-GL core target for macOS host and CGL tests ----
# Deduplicates compilation across artemis-mac, compositor_regressions, and
# emote_preview while keeping -Wall -Wextra and carrying the selected audio
# backend frameworks (e.g. ARTC_AUDIO_BACKEND=APPLE).
set(_artc_desktop_gl_target "")
if(ARTC_BUILD_MAC_HOST OR (ARTC_BUILD_TESTS AND ARTC_TEST_CGL))
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "Darwin")
        message(FATAL_ERROR "Desktop GL macOS targets require a macOS toolchain")
    endif()
    if(_artc_graphics STREQUAL "DESKTOP_GL")
        set(_artc_desktop_gl_target artemis_core)
    else()
        add_library(artemis_core_desktop_gl STATIC ${ARTC_CORE_SOURCES})
        set_target_properties(artemis_core_desktop_gl PROPERTIES POSITION_INDEPENDENT_CODE ON)
        target_compile_features(artemis_core_desktop_gl PUBLIC cxx_std_17)
        target_compile_definitions(artemis_core_desktop_gl PUBLIC
            ARTC_VERSION="${PROJECT_VERSION}"
            ARTC_HAS_GLES=1
            ARTC_USE_DESKTOP_GL=1
            ${_artc_audio_defs})
        target_compile_options(artemis_core_desktop_gl PRIVATE
            -Wall -Wextra -Wno-deprecated-declarations)
        target_include_directories(artemis_core_desktop_gl PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src/render
            ${CMAKE_CURRENT_SOURCE_DIR}/third_party)
        target_link_libraries(artemis_core_desktop_gl PUBLIC
            artemis_deps "-framework OpenGL" ${_artc_audio_libs})
        set(_artc_desktop_gl_target artemis_core_desktop_gl)
    endif()
endif()

# ---- host CLI test tool ----
if(ARTC_BUILD_CLI)
    add_executable(artc
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cli/artc.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cli/host_drive.cpp)
    target_link_libraries(artc PRIVATE artemis_core)
endif()

# ---- Android JNI layer: produces libartemis.so ----
if(ARTC_BUILD_JNI)
    add_library(artemis SHARED
        ${CMAKE_CURRENT_SOURCE_DIR}/src/jni/jni_bridge.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/jni/native_activity.cpp)
    target_link_libraries(artemis PRIVATE artemis::core)
    set_target_properties(artemis PROPERTIES OUTPUT_NAME artemis)
endif()

# ---- host regression suite (synthetic fixtures; see tests/) ----
if(ARTC_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

# ---- native macOS GL host (Cocoa window + OpenGL 4.1 Core context) ----
if(ARTC_BUILD_MAC_HOST)
    enable_language(OBJCXX)
    add_executable(artemis-mac
        ${CMAKE_CURRENT_SOURCE_DIR}/src/host/mac_main.mm
        ${CMAKE_CURRENT_SOURCE_DIR}/src/host/mac_dev_script.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/host/mac_host_bridge.mm
        ${CMAKE_CURRENT_SOURCE_DIR}/src/host/mac_gamepad.mm)
    set_source_files_properties(
        ${CMAKE_CURRENT_SOURCE_DIR}/src/host/mac_main.mm
        ${CMAKE_CURRENT_SOURCE_DIR}/src/host/mac_host_bridge.mm
        ${CMAKE_CURRENT_SOURCE_DIR}/src/host/mac_gamepad.mm
        PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_compile_options(artemis-mac PRIVATE -Wall -Wextra -Wno-deprecated-declarations)
    target_link_libraries(artemis-mac PRIVATE
        ${_artc_desktop_gl_target}
        "-framework Cocoa"
        "-framework GameController"
        "-framework QuartzCore"
        "-framework CoreVideo")
endif()

# ---- install rules (T3-1): downstream integration should not hand-copy so's
# The installed target keeps the short name consumers use: artemis::core.
set_target_properties(artemis_core PROPERTIES EXPORT_NAME core)
install(TARGETS artemis_core lua51 artemis_deps artemis_platform
        EXPORT artemis_runtimeTargets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
if(TARGET artemis)
    install(TARGETS artemis LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR})
endif()
if(TARGET artc)
    install(TARGETS artc RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()
if(TARGET artemis-mac)
    install(TARGETS artemis-mac RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()
install(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/src/
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/artemis-runtime
        FILES_MATCHING
        PATTERN "*.h"
        PATTERN "stb_*.h" EXCLUDE
        PATTERN "hlsl_ast.h" EXCLUDE
        PATTERN "host" EXCLUDE)
# The vendored Lua headers ship too: embedders that drive scripts directly
# need lua.h next to the engine headers.
install(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/third_party/lua-5.1.5/src/
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/artemis-runtime/third_party/lua-5.1.5/src
        FILES_MATCHING PATTERN "*.h")

# ---- release packaging (standalone builds only) ----
# CPack is enabled only when this project is the top-level one, so embedding it
# with add_subdirectory() does not inject packaging targets into the consumer.
if(_artc_standalone)
    set(CPACK_PACKAGE_NAME "artemis-runtime")
    set(CPACK_PACKAGE_VENDOR "artemis-runtime")
    set(CPACK_PACKAGE_DESCRIPTION_SUMMARY
        "Artemis Engine compatible runtime (library + Android JNI + macOS host)")
    set(CPACK_PACKAGE_VERSION ${PROJECT_VERSION})
    set(CPACK_PACKAGE_CONTACT "artemis-runtime developers")
    set(CPACK_RESOURCE_FILE_LICENSE "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE")
    set(CPACK_RESOURCE_FILE_README "${CMAKE_CURRENT_SOURCE_DIR}/README.md")
    set(CPACK_GENERATOR "TGZ")
    set(CPACK_SOURCE_GENERATOR "TGZ")
    # The repository carries no game assets; keep the ignore list as a guard for
    # developer checkouts that still keep captures around locally.
    set(CPACK_IGNORE_FILES "/build[^/]*/;/screenshots/;\\.git/;\\.DS_Store")
    set(CPACK_SOURCE_IGNORE_FILES
        "/build[^/]*/;/\\.git/;/screenshots/;/\\.DS_Store;\\.github/")
    set(CPACK_PACKAGE_FILE_NAME
        "${CPACK_PACKAGE_NAME}-${CPACK_PACKAGE_VERSION}-${CMAKE_SYSTEM_NAME}-${CMAKE_SYSTEM_PROCESSOR}")
    set(CPACK_SOURCE_PACKAGE_FILE_NAME "${CPACK_PACKAGE_NAME}-${CPACK_PACKAGE_VERSION}")
    include(CPack)
endif()

# ---- find_package (artemis_runtime) support ----
include(CMakePackageConfigHelpers)
install(EXPORT artemis_runtimeTargets
        NAMESPACE artemis::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/artemis_runtime)
configure_package_config_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/artemis_runtimeConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/artemis_runtimeConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/artemis_runtime)
write_basic_package_version_file(
    ${CMAKE_CURRENT_BINARY_DIR}/artemis_runtimeConfigVersion.cmake
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion)
install(FILES
        ${CMAKE_CURRENT_BINARY_DIR}/artemis_runtimeConfig.cmake
        ${CMAKE_CURRENT_BINARY_DIR}/artemis_runtimeConfigVersion.cmake
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/artemis_runtime)
