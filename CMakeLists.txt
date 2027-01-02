cmake_minimum_required(VERSION 3.27)

# Canonical BASE version source of truth for the whole project. project(VERSION)
# only accepts numeric X.Y.Z, so prerelease identity cannot live here. Every
# other version form is derived from PROJECT_VERSION plus EXOSNAP_RELEASE_VERSION
# below — do not duplicate either elsewhere.
project(exosnap VERSION 0.11.0 LANGUAGES C CXX)

# Full release identity. Official release builds pass the complete release
# version (e.g. -DEXOSNAP_RELEASE_VERSION=0.9.0-rc4), derived from the validated
# git tag in CI. Developer builds leave it empty and get an honest
# "<PROJECT_VERSION>-dev" identity so they can never impersonate a release.
set(EXOSNAP_RELEASE_VERSION "" CACHE STRING
    "Full release version for official builds (e.g. 0.9.0-rc4). Empty = dev build (<PROJECT_VERSION>-dev).")
if(EXOSNAP_RELEASE_VERSION STREQUAL "")
    if(EXOSNAP_OFFICIAL_BUILD)
        message(FATAL_ERROR
            "EXOSNAP_OFFICIAL_BUILD=ON requires EXOSNAP_RELEASE_VERSION to be set "
            "(e.g. 0.9.0-rc4); an official build must declare its full release identity.")
    endif()
    set(EXOSNAP_FULL_VERSION "${PROJECT_VERSION}-dev")
else()
    if(NOT EXOSNAP_RELEASE_VERSION MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+(-[0-9A-Za-z.-]+)?$")
        message(FATAL_ERROR
            "EXOSNAP_RELEASE_VERSION '${EXOSNAP_RELEASE_VERSION}' is not a valid "
            "SemVer release version (expected X.Y.Z or X.Y.Z-<prerelease>).")
    endif()
    string(REGEX REPLACE "^([0-9]+\\.[0-9]+\\.[0-9]+).*$" "\\1"
        _exosnap_release_base "${EXOSNAP_RELEASE_VERSION}")
    if(NOT _exosnap_release_base STREQUAL PROJECT_VERSION)
        message(FATAL_ERROR
            "EXOSNAP_RELEASE_VERSION '${EXOSNAP_RELEASE_VERSION}' does not match the "
            "canonical base version '${PROJECT_VERSION}' from project(VERSION). "
            "Bump project(VERSION) or fix the release version input.")
    endif()
    if(EXOSNAP_RELEASE_VERSION STREQUAL "${PROJECT_VERSION}-dev")
        message(FATAL_ERROR
            "EXOSNAP_RELEASE_VERSION must not use the reserved '-dev' prerelease label; "
            "it is the marker for unofficial developer builds.")
    endif()
    set(EXOSNAP_FULL_VERSION "${EXOSNAP_RELEASE_VERSION}")
endif()
message(STATUS "ExoSnap release identity: ${EXOSNAP_FULL_VERSION} (base ${PROJECT_VERSION})")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)

# Debug info is always EMBEDDED (/Z7), never a compiler-written PDB (/Zi).
#
# /Zi makes every cl.exe invocation write to one shared program database. Parallel
# builds then collide (fatal error C1041), and sccache cannot cache such an object
# at all, because the debug info lives outside it. /Z7 puts the debug info in the
# .obj, which keeps the cache working and the build parallel.
#
# The Release link still passes /DEBUG, so the LINKER produces exosnap.pdb from
# those embedded records. That is what symbolicates a crash minidump — and a minidump without symbols is a list of addresses, not a
# diagnosis. The install tree never ships a .pdb (install(TARGETS) deploys RUNTIME
# only), so nothing leaks to end users.
if(MSVC)
    set(CMAKE_MSVC_DEBUG_INFORMATION_FORMAT "$<$<CONFIG:Debug,RelWithDebInfo,Release>:Embedded>")
    add_link_options("$<$<CONFIG:Release>:/DEBUG>" "$<$<CONFIG:Release>:/OPT:REF>" "$<$<CONFIG:Release>:/OPT:ICF>")
endif()

# Worktree-shared local sccache may replay MSVC /showIncludes paths from the
# producer checkout into the consumer's Ninja deps. With both worktrees present,
# changing a header in the consumer can leave its object and tests stale.
# Keep local caching opt-in. A managed local launcher scopes cache keys to
# the build tree, while hosted CI keeps its stable checkout layout.
option(EXOSNAP_USE_SCCACHE "Use sccache as the C++ compiler launcher when it is available." OFF)
# A cache and server of its own per build tree cannot replay another checkout's
# include paths. It also cannot share objects with another worktree, which is
# the trade-off a local cache stays correct with.
option(EXOSNAP_SCCACHE_ISOLATED
    "Give this build tree its own sccache cache directory and server port." OFF)
set(EXOSNAP_SCCACHE_PORT "" CACHE STRING
    "Fixed sccache server port for this build tree. Empty derives one from the build directory; set it explicitly when two build trees derive the same port.")
set(EXOSNAP_COMPILER_LAUNCHER "" CACHE STRING "Optional C++ compiler launcher executable, such as sccache.")
set(_exosnap_local_msvc_ninja OFF)
if(WIN32 AND MSVC AND CMAKE_GENERATOR MATCHES "^Ninja" AND NOT "$ENV{GITHUB_ACTIONS}" STREQUAL "true")
    set(_exosnap_local_msvc_ninja ON)
endif()
unset(EXOSNAP_SCCACHE_SCOPED CACHE)

include(cmake/exosnap_sccache.cmake)

if(EXOSNAP_COMPILER_LAUNCHER)
    set(CMAKE_CXX_COMPILER_LAUNCHER "${EXOSNAP_COMPILER_LAUNCHER}")
    string(TOLOWER "${EXOSNAP_COMPILER_LAUNCHER}" _exosnap_launcher_lower)
    if(_exosnap_launcher_lower MATCHES "sccache")
        exosnap_record_sccache_history("compiler launcher ${EXOSNAP_COMPILER_LAUNCHER}")
    endif()
elseif(EXOSNAP_USE_SCCACHE)
    find_program(EXOSNAP_SCCACHE_EXE NAMES sccache)
    if(EXOSNAP_SCCACHE_EXE)
        exosnap_record_sccache_history("sccache option")
        if(EXOSNAP_SCCACHE_ISOLATED)
            # The launcher itself carries the isolation, so it applies to every
            # compile regardless of how ninja or the IDE was started.
            set(EXOSNAP_SCCACHE_LOCAL_DIR "${CMAKE_BINARY_DIR}/sccache")
            if(EXOSNAP_SCCACHE_PORT)
                set(_exosnap_sccache_port "${EXOSNAP_SCCACHE_PORT}")
            else()
                # Derived from the build directory, not the source directory, so
                # Debug and Release of one worktree are separate servers. The
                # range stays below the Windows dynamic range (49152-65535).
                string(SHA256 _exosnap_sccache_id "${CMAKE_BINARY_DIR}")
                string(SUBSTRING "${_exosnap_sccache_id}" 0 8 _exosnap_sccache_hex)
                math(EXPR _exosnap_sccache_port "0x${_exosnap_sccache_hex} % 8000 + 41000")
            endif()
            # A client that finds another server on its port uses that server's
            # cache and ignores SCCACHE_DIR, so the pairing is proven here before
            # any compile can rely on it. A foreign listener blocks the query, and
            # a foreign sccache answers with its own cache location; both fail.
            execute_process(
                COMMAND "${CMAKE_COMMAND}" -E env
                    "SCCACHE_DIR=${EXOSNAP_SCCACHE_LOCAL_DIR}"
                    "SCCACHE_SERVER_PORT=${_exosnap_sccache_port}"
                    "${EXOSNAP_SCCACHE_EXE}" --show-stats --stats-format=json
                TIMEOUT 15
                RESULT_VARIABLE _exosnap_sccache_query
                OUTPUT_VARIABLE _exosnap_sccache_stats
                ERROR_VARIABLE _exosnap_sccache_query_error
                OUTPUT_STRIP_TRAILING_WHITESPACE)
            if(NOT _exosnap_sccache_query MATCHES "^0$")
                message(FATAL_ERROR
                    "sccache on port ${_exosnap_sccache_port} did not answer: ${_exosnap_sccache_query} ${_exosnap_sccache_query_error}\n"
                    "Port ${_exosnap_sccache_port} may be in use. Refusing to configure a compiler cache that another process would serve. "
                    "Re-run with -DEXOSNAP_SCCACHE_PORT=<free port> or configure a different build directory.")
            endif()
            exosnap_sccache_location(_exosnap_sccache_reported "${_exosnap_sccache_stats}")
            exosnap_sccache_normalized_path(_exosnap_sccache_reported_lower "${_exosnap_sccache_reported}")
            exosnap_sccache_normalized_path(_exosnap_sccache_local_lower "${EXOSNAP_SCCACHE_LOCAL_DIR}")
            if(_exosnap_sccache_reported STREQUAL "")
                message(FATAL_ERROR "sccache did not report a cache location: ${_exosnap_sccache_stats}")
            endif()
            if(NOT _exosnap_sccache_reported_lower STREQUAL _exosnap_sccache_local_lower)
                message(FATAL_ERROR
                    "sccache on port ${_exosnap_sccache_port} serves cache '${_exosnap_sccache_reported}' instead of '${EXOSNAP_SCCACHE_LOCAL_DIR}'. "
                    "Another build tree derived the same port. Refusing to share a compiler cache between build trees; "
                    "re-run with -DEXOSNAP_SCCACHE_PORT=<free port>.")
            endif()
            set(CMAKE_CXX_COMPILER_LAUNCHER
                "${CMAKE_COMMAND};-E;env;SCCACHE_DIR=${EXOSNAP_SCCACHE_LOCAL_DIR};SCCACHE_SERVER_PORT=${_exosnap_sccache_port};${EXOSNAP_SCCACHE_EXE}")
            message(STATUS
                "Compiler launcher: sccache ${EXOSNAP_SCCACHE_EXE}, isolated cache ${EXOSNAP_SCCACHE_LOCAL_DIR} on port ${_exosnap_sccache_port}")
        else()
            set(CMAKE_CXX_COMPILER_LAUNCHER "${EXOSNAP_SCCACHE_EXE}")
            message(STATUS "Compiler launcher: sccache (${EXOSNAP_SCCACHE_EXE})")
        endif()
        if(_exosnap_local_msvc_ninja)
            exosnap_scope_sccache_launcher()
        endif()
    else()
        message(WARNING "EXOSNAP_USE_SCCACHE is ON, but sccache was not found. Configure continues without a compiler launcher.")
    endif()
endif()
if(_exosnap_local_msvc_ninja)
    string(TOLOWER "${CMAKE_C_COMPILER_LAUNCHER}" _exosnap_c_launcher_lower)
    string(TOLOWER "${CMAKE_CXX_COMPILER_LAUNCHER}" _exosnap_cxx_launcher_lower)
    if(_exosnap_c_launcher_lower MATCHES "sccache"
       OR (NOT EXOSNAP_SCCACHE_SCOPED AND _exosnap_cxx_launcher_lower MATCHES "sccache"))
        message(FATAL_ERROR
            "An explicit sccache launcher can replay another worktree's /showIncludes paths. "
            "Clear the launcher override and use EXOSNAP_USE_SCCACHE=ON to scope the cache keys.")
    endif()
endif()
enable_testing()

# Must come before any add_subdirectory(): it edits the global compile/link flags
# so every translation unit — third_party included — is instrumented.
include(cmake/exosnap_asan.cmake)

include(cmake/exosnap_warnings.cmake)
option(EXOSNAP_TEST_USE_SDK_RUNTIME "Run eligible Windows Ninja GoogleTests with Qt from the SDK" OFF)
if(EXOSNAP_TEST_USE_SDK_RUNTIME)
    if(NOT WIN32 OR NOT CMAKE_GENERATOR MATCHES "^Ninja")
        message(FATAL_ERROR "EXOSNAP_TEST_USE_SDK_RUNTIME requires a Windows Ninja build.")
    endif()
    if(EXISTS "${CMAKE_BINARY_DIR}/build.ninja" AND NOT EXOSNAP_TEST_SDK_RUNTIME_CONFIGURED)
        message(FATAL_ERROR "Enable EXOSNAP_TEST_USE_SDK_RUNTIME in a fresh build directory. Windows loads DLLs next to the executable before searching PATH.")
    endif()
endif()
set(EXOSNAP_TEST_SDK_RUNTIME_CONFIGURED "${EXOSNAP_TEST_USE_SDK_RUNTIME}" CACHE INTERNAL "Recorded test runtime layout")
include(cmake/exosnap_testing.cmake)

# Pins the sccache 0.19 `cache_location` shape the isolation check relies on.
add_test(NAME build.sccache_location_parse
    COMMAND ${CMAKE_COMMAND}
        -P ${CMAKE_SOURCE_DIR}/cmake/tests/assert_sccache_location_parse.cmake)
set_tests_properties(build.sccache_location_parse PROPERTIES
    LABELS "phase.hermetic"
    TIMEOUT 60)
include(cmake/exosnap_layering.cmake)

# libebml/libmatroska ship cmake_minimum_required() floors below CMake's
# current minimum. Setting the policy version minimum lets FetchContent configure
# them without per-developer command-line flags. Applies to all presets/generators.
if(NOT DEFINED CMAKE_POLICY_VERSION_MINIMUM)
    set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
endif()

# These FetchContent dependencies are statically linked into exosnap and must
# not leak development files (headers, static libs, cmake config) into the
# runtime install tree.  The libraries have unconditional install() rules that
# cannot be disabled through upstream options.  This install CODE overwrites
# their cmake_install.cmake scripts before the subdirectory includes run,
# so the install graph produces the correct tree directly.
set(_exosnap_suppressed_deps
    libopus-build
    ebml-build
    libmatroska-build
)
install(CODE "
  foreach(_d IN ITEMS ${_exosnap_suppressed_deps})
    set(_p \"${PROJECT_BINARY_DIR}/_deps/\${_d}/cmake_install.cmake\")
    if(EXISTS \"\${_p}\")
      file(WRITE \"\${_p}\" \"# Install rules suppressed by exosnap — dependency is statically linked.\\n\")
    endif()
  endforeach()
")

# Present/tearing diagnostics use the real PresentMon ETW consumer when built.
# Without it the provider reports Unavailable rather than fabricating readings.
# The flag gates the in-process ETW consumer vendored in third_party/CMakeLists.txt;
# it must be declared BEFORE add_subdirectory(third_party) so the guarded FetchContent
# block there can see the value on a clean configure (before the option lands in cache).
option(EXOSNAP_WITH_PRESENTMON "Build the PresentMon ETW present-diagnostics provider" ON)

# third_party must come before static analysis so its targets are not analyzed.
add_subdirectory(third_party)

# FFmpeg lgpl-shared prebuilt, built and pinned from our own
# Exoridus/exosnap-ffmpeg-build repository (FFmpeg 8.1.1, LGPL-only, release r7).
# Provides FFmpeg::avformat, FFmpeg::avcodec, FFmpeg::avutil, FFmpeg::swresample,
# and the convenience bundle FFmpeg::mux.
include(cmake/VendorFFmpeg.cmake)

# sentry-native crash capture (optional; off by default).
# Set EXOSNAP_ENABLE_CRASH_CAPTURE=ON to fetch and link sentry-native.
# Set EXOSNAP_OFFICIAL_BUILD=ON (release pipeline only) to compile in the DSN.
# See cmake/VendorSentry.cmake for license audit, spike verdict, and usage notes.
include(cmake/VendorSentry.cmake)

# Sets CMAKE_CXX_CLANG_TIDY / CMAKE_CXX_CPPCHECK for all subsequent targets.
# Only active when EXOSNAP_CLANG_TIDY / EXOSNAP_CPPCHECK are ON (lint preset).
include(cmake/exosnap_static_analysis.cmake)

# Auto-configure the git hooks path so pre-commit and pre-push are picked up
# automatically after every fresh clone, without a separate install step.
# pull.ff is set here for the same reason: it is per-clone local config that
# cannot be committed, so configure is the only place that can carry it. With
# "only", a pull that would need a merge fails loudly instead of quietly
# recording one — which is how a stale local main goes unnoticed.
find_package(Git QUIET)
if(Git_FOUND AND EXISTS "${PROJECT_SOURCE_DIR}/.git")
    execute_process(
        COMMAND ${GIT_EXECUTABLE} config core.hooksPath .githooks
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
        RESULT_VARIABLE _exosnap_git_hooks_result
        ERROR_QUIET
    )
    if(NOT _exosnap_git_hooks_result EQUAL 0)
        message(STATUS "Git hooks path was not updated during configure; continuing.")
    endif()
    execute_process(
        COMMAND ${GIT_EXECUTABLE} config pull.ff only
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
        RESULT_VARIABLE _exosnap_git_pull_ff_result
        ERROR_QUIET
    )
    if(NOT _exosnap_git_pull_ff_result EQUAL 0)
        message(STATUS "pull.ff was not updated during configure; continuing.")
    endif()
endif()

# Qt's deployment API is set up ONCE, by whichever directory first calls
# find_package(Qt6), and the set of deploy helpers it makes available is read
# off the Qt6::Core target in that directory's scope. Imported targets are
# directory-scoped by default, so a sibling directory that later asks for the
# Qml component registers Qt6QmlDeploySupport.cmake on a DIFFERENT Qt6::Core and
# the generated QtDeploySupport-<CONFIG>.cmake never learns about it — the
# install step then dies on "qt6_deploy_qml_imports: Unknown CMake command".
# That is exactly what libs/control (the first find_package(Qt6) in the tree,
# Core-only) did to app/'s Qt Quick deployment. Promoting imported targets to
# global scope makes all of them the same Qt6::Core regardless of which
# subdirectory finds Qt first, so the ordering below stays a readability
# decision rather than a packaging contract.
set(CMAKE_FIND_PACKAGE_TARGETS_GLOBAL ON)

# The local Qt hint belongs HERE, not in app/, for the same reason the paragraph
# above exists: libs/control is the first directory to call find_package(Qt6), and
# it runs two add_subdirectory() lines before app/. A hint that arrives later is a
# hint that arrives after the decision it was meant to inform -- libs/control then
# takes its "Qt6 not found" branch, exosnap::control is never defined, and the
# configure dies further down on an alias nobody declared. It stayed invisible for
# as long as every tree had Qt6_DIR in its cache from an earlier configure, and on
# CI, where the Qt action exports the path into the environment; the first genuinely
# clean local configure is what surfaced it.
#
# Overridable as before: an explicit Qt6_DIR or CMAKE_PREFIX_PATH wins, because this
# only fills in when nothing else has.
if(NOT Qt6_DIR)
    list(APPEND CMAKE_PREFIX_PATH "C:/Qt/6.12.0/msvc2022_64")
endif()

add_subdirectory(libs/engine)
add_subdirectory(libs/capability)
add_subdirectory(libs/crash_capture)
add_subdirectory(libs/update)
add_subdirectory(libs/gamepad)
# Before app/ and apps/updater/: both link the shared control-channel layer and
# the shared update-handoff document (one schema, two processes).
add_subdirectory(libs/control)
add_subdirectory(libs/update_handoff)
if(EXOSNAP_WITH_PRESENTMON)
    add_subdirectory(apps/diagnostics)
endif()
add_subdirectory(app)
add_subdirectory(apps/updater)
add_subdirectory(apps/setup)
if(EXOSNAP_WITH_PRESENTMON)
    add_dependencies(exosnap exosnap_diagnostics)
endif()
add_subdirectory(packaging/msi)
add_subdirectory(tests)

# crashpad_handler.exe staging lives in app/CMakeLists.txt, where the exosnap
# target is defined (correct POST_BUILD scope) and the crashpad_handler target
# is reachable via $<TARGET_FILE:crashpad_handler>.

# Two probes are release-gate instruments rather than developer tools. Without
# them REL-CAP-STALL-001, REL-CAP-QUIET-001 and REL-CAP-FSE-001 fall back to
# asking a person to freeze a window or drive a fullscreen application by hand --
# work their automated path already does, without synthesising input. Each is a
# single translation unit against system libraries, so there is nothing here worth
# gating behind a flag nobody remembers to set.
add_subdirectory(tools/probes/probe_stall_window)
add_subdirectory(tools/probes/probe_fullscreen_present)

option(EXOSNAP_BUILD_PROBES "Build ExoSnap developer probe executables" OFF)
if(EXOSNAP_BUILD_PROBES)
    add_subdirectory(tools/probes)
endif()

# Reliability soak tooling. The subdirectory always builds the pure analysis
# library + its CI test; the GPU-driving `exosnap-soak` executable is gated
# inside on EXOSNAP_BUILD_SOAK (developer machine only).
add_subdirectory(tools/soak)

# TEST-ONLY Windows environment orchestrator (display/audio state for release
# verification). Unconditional like tools/soak so the PURE transaction library
# and its tests build on the headless CI runner; the WinAPI provider and the
# `exosnap-envctl` host are guarded by if(WIN32) inside. Nothing here is linked
# into exosnap.exe or exosnap-updater.exe, and nothing here is installed.
add_subdirectory(tools/envctl)

# ---------------------------------------------------------------------------
# Layering, checked last on purpose.
#
# A target's link closure is only final once every add_subdirectory() above has
# run. Asserting inside a library's own CMakeLists.txt looked tidier and was
# wrong: it sees the state at that line, so a target_link_libraries() further
# down the same file walks straight past it. That was caught by making the check
# fail on purpose -- the first attempt reported success while Qt6::Gui was
# linked into exosnap_capability.
#
# The engine knows how to capture, encode, mux and play back. It does not know
# that a user interface exists. Everything that draws is an adapter above this
# line, and adapters depend downward only.
# ---------------------------------------------------------------------------
exosnap_assert_no_ui_dependency(exosnap_engine)
exosnap_assert_no_ui_dependency(exosnap_capability)
exosnap_assert_no_private_engine_headers(exosnap_gamepad)

if(TARGET exosnap_updater)
    find_package(Qt6 6.12 REQUIRED COMPONENTS Core LinguistTools)
    exosnap_add_gtest(
        NAME translation_tests
        TEST_PREFIX i18n.
        SOURCES app/tests/test_translation.cpp
        LIBRARIES Qt6::Core
    )
    target_include_directories(translation_tests PRIVATE "${PROJECT_SOURCE_DIR}/app"
        "${PROJECT_SOURCE_DIR}/libs/engine/include")
    exosnap_add_gtest(
        NAME language_fallback_tests
        TEST_PREFIX i18n.
        SOURCES app/tests/test_language_fallback.cpp
        LIBRARIES Qt6::Core
    )
    target_include_directories(language_fallback_tests PRIVATE "${PROJECT_SOURCE_DIR}/app")
    qt_add_resources(translation_tests translation_source
        PREFIX /exosnap/i18n
        BASE "${PROJECT_SOURCE_DIR}/app/i18n"
        FILES app/i18n/exosnap_de.ts
    )
    set(_translation_targets exosnap_updater translation_tests)
    set(_translation_sources exosnap_updater exosnap_updater_logic)
    if(TARGET exosnap_setup_ui)
        list(APPEND _translation_targets exosnap_setup_ui)
        list(APPEND _translation_sources exosnap_setup_ui exosnap_setup_logic)
    endif()
    if(TARGET exosnap)
        list(APPEND _translation_targets exosnap)
        list(APPEND _translation_sources exosnap)
    endif()
    if(TARGET record_controls_qml_tests)
        list(APPEND _translation_targets record_controls_qml_tests)
    endif()
    qt_add_translations(
        TARGETS ${_translation_targets}
        SOURCE_TARGETS ${_translation_sources}
        TS_FILES app/i18n/exosnap_de.ts
        RESOURCE_PREFIX /exosnap/i18n
        LUPDATE_TARGET exosnap_lupdate
        LRELEASE_TARGET exosnap_lrelease
        LUPDATE_OPTIONS -no-obsolete -locations relative
            -tr-function-alias QT_TRANSLATE_NOOP+=EXOSNAP_TRANSLATABLE
        SOURCES
            libs/capability/src/capability_builder.cpp
            libs/capability/src/container_compat_registry.cpp
            libs/capability/src/encoder_device_resolver.cpp
            libs/engine/src/edit_timeline_reader.cpp
            libs/engine/src/render_audio_manifest.cpp
            libs/engine/src/edit_timeline_export.cpp
            libs/engine/src/edit_export_plan.cpp
            app/diagnostics/RecommendationEngine.cpp
            app/extensions/BuiltinVisualSettings.cpp
            app/diagnostics/DiagnosticsController.cpp
            app/quick/ExoSnap/Quick/EditRenderText.h
            app/quick/ExoSnap/Quick/EditExportText.h
            app/models/OutputSettingsModel.cpp
            app/models/OutputPathPolicy.cpp
            app/models/OutputPathValidator.cpp
            app/ui/theme/ExoSnapThemes.h
        LRELEASE_OPTIONS -fail-on-unfinished
    )
endif()
