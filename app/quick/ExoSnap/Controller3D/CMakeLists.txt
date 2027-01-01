find_package(Qt6 6.12 REQUIRED COMPONENTS Quick3D)

qt_add_qml_module(exosnap_controller3d_scene
    STATIC
    URI ExoSnap.Controller3D
    PLUGIN_TARGET exosnap_controller3d_sceneplugin
    CLASS_NAME ExoSnapController3DPlugin
    OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/ExoSnap/Controller3D"
    DEPENDENCIES QtQuick QtQuick3D
    QML_FILES ControllerScene.qml
    RESOURCES ghost_shell.vert ghost_shell.frag
    SOURCES ControllerMechanics.cpp ControllerMechanics.h ControllerGeometry.cpp ControllerGeometry.h
        ControllerModel.cpp ControllerModel.h
        ControllerState.cpp ControllerState.h NativeRenderTarget.cpp NativeRenderTarget.h
        NativeGamepadProducer.cpp NativeGamepadProducer.h
)
target_include_directories(exosnap_controller3d_scene PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/../Quick
    ${PROJECT_SOURCE_DIR}/app ${PROJECT_SOURCE_DIR}/libs/engine/include)
target_link_libraries(exosnap_controller3d_scene
    PUBLIC Qt6::Quick3D exosnap::gamepad
    PRIVATE tomlplusplus::tomlplusplus exosnap::warnings d3d11.lib dxgi.lib runtimeobject.lib)
target_compile_definitions(exosnap_controller3d_scene PUBLIC NOMINMAX)

# Every Controller Lab model ships with the scene; NativeControllerPack decides
# which of them a connected device may use.
set(EXOSNAP_CONTROLLER_3D_PACKS dualsense dualsense_edge dualshock4 gamecube generic
    joycon_grip joycon_left joycon_left_horizontal joycon_pair joycon_right
    joycon_right_horizontal steam_controller_2026 steam_deck_compact steam_deck_full
    switch_pro xbox_360 xbox_elite xbox_one xbox_series)
set(EXOSNAP_CONTROLLER_3D_ASSETS)
foreach(controller IN LISTS EXOSNAP_CONTROLLER_3D_PACKS)
    if(controller STREQUAL "steam_controller_2026")
        continue()
    endif()
    set(pack "${PROJECT_SOURCE_DIR}/app/assets/gamepad/controllers/${controller}")
    list(APPEND EXOSNAP_CONTROLLER_3D_ASSETS "${pack}/pack.json" "${pack}/lab/rig.json")
    list(APPEND EXOSNAP_CONTROLLER_3D_ASSETS "${pack}/lab/model.glb")
endforeach()
# The developer pilot and probe share each pack's 2D press colors with the scene.
set(EXOSNAP_CONTROLLER_3D_ARTWORK)
foreach(controller IN LISTS EXOSNAP_CONTROLLER_3D_PACKS)
    set(pack "${PROJECT_SOURCE_DIR}/app/assets/gamepad/controllers/${controller}")
    if(EXISTS "${pack}/mapping.json")
        list(APPEND EXOSNAP_CONTROLLER_3D_ARTWORK "${pack}/mapping.json" "${pack}/source.svg")
    endif()
endforeach()
qt_add_resources(exosnap_controller3d_scene "controller_3d_packs"
    PREFIX "/gamepad"
    BASE "${PROJECT_SOURCE_DIR}/app/assets/gamepad"
    FILES ${EXOSNAP_CONTROLLER_3D_ASSETS}
)

exosnap_add_gtest(
    NAME controller3d_tests
    TEST_PREFIX controller3d.
    SOURCES ../../tests/test_controller3d.cpp Controller3DPluginImport.cpp
        ${PROJECT_SOURCE_DIR}/libs/engine/src/device_generation.cpp
        ${PROJECT_SOURCE_DIR}/libs/engine/src/gamepad_frame_sampler.cpp
        ${PROJECT_SOURCE_DIR}/libs/engine/src/visual_scene_runtime.cpp
        ${PROJECT_SOURCE_DIR}/libs/engine/src/visual_gpu_lane.cpp
        ${PROJECT_SOURCE_DIR}/libs/engine/src/gpu_timestamp_profiler.cpp
        ${PROJECT_SOURCE_DIR}/libs/engine/src/preview_shared_texture.cpp
        ../Quick/GamepadOverlay.cpp ../Quick/GamepadOverlay.h ../Quick/GamepadSprites.cpp ../Quick/GamepadArtwork.cpp
    LIBRARIES exosnap_controller3d_sceneplugin Qt6::Quick3D Qt6::Svg Qt6::Xml exosnap::gamepad tomlplusplus::tomlplusplus
        d3d11.lib dxgi.lib runtimeobject.lib
)
target_compile_definitions(controller3d_tests PRIVATE
    EXOSNAP_GAMEPAD_ASSET_DIR="${PROJECT_SOURCE_DIR}/app/assets/gamepad")
target_include_directories(controller3d_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ../Quick
    ${PROJECT_SOURCE_DIR}/app ${PROJECT_SOURCE_DIR}/libs/engine/include)

qt_add_executable(exosnap_controller3d WIN32 main.cpp Controller3DPluginImport.cpp)
set_source_files_properties(../../tests/ControllerDepthProbe.qml PROPERTIES QT_RESOURCE_ALIAS ControllerDepthProbe.qml)
qt_add_qml_module(exosnap_controller3d
    URI ExoSnap.Controller3DPilot
    OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/pilot/ExoSnap/Controller3DPilot"
    DEPENDENCIES QtQuick QtQuick3D TARGET exosnap_controller3d_scene
    QML_FILES PilotWindow.qml ../../tests/ControllerDepthProbe.qml
)
target_sources(exosnap_controller3d PRIVATE
    ${PROJECT_SOURCE_DIR}/libs/engine/src/device_generation.cpp
    ${PROJECT_SOURCE_DIR}/libs/engine/src/gamepad_frame_sampler.cpp
    ${PROJECT_SOURCE_DIR}/libs/engine/src/visual_scene_runtime.cpp
    ${PROJECT_SOURCE_DIR}/libs/engine/src/visual_gpu_lane.cpp
    ${PROJECT_SOURCE_DIR}/libs/engine/src/gpu_timestamp_profiler.cpp
    ${PROJECT_SOURCE_DIR}/libs/engine/src/preview_shared_texture.cpp
    ../Quick/GamepadOverlay.cpp ../Quick/GamepadOverlay.h ../Quick/GamepadSprites.cpp ../Quick/GamepadArtwork.cpp)
target_include_directories(exosnap_controller3d PRIVATE ../Quick ${PROJECT_SOURCE_DIR}/app
    ${PROJECT_SOURCE_DIR}/libs/engine/include)
target_link_libraries(exosnap_controller3d PRIVATE exosnap_controller3d_sceneplugin
    Qt6::Quick3D Qt6::QuickControls2 Qt6::Svg Qt6::Xml exosnap::gamepad tomlplusplus::tomlplusplus
    d3d11.lib dxgi.lib runtimeobject.lib)
set_target_properties(exosnap_controller3d PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/controller3d")
qt_add_resources(exosnap_controller3d "pilot_mapping"
    PREFIX "/gamepad"
    BASE "${PROJECT_SOURCE_DIR}/app/assets/gamepad"
    FILES ${EXOSNAP_CONTROLLER_3D_ARTWORK}
)
add_custom_command(TARGET exosnap_controller3d POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:SDL3::SDL3>" "$<TARGET_FILE_DIR:exosnap_controller3d>"
    VERBATIM
)
if(WIN32 AND EXOSNAP_WINDEPLOYQT)
    add_custom_command(TARGET exosnap_controller3d POST_BUILD
        COMMAND "${EXOSNAP_WINDEPLOYQT}" --no-translations --no-compiler-runtime --skip-plugin-types qmltooling
            --qmldir "${CMAKE_CURRENT_SOURCE_DIR}"
            "$<IF:$<CONFIG:Debug>,--debug,--release>" "$<TARGET_FILE:exosnap_controller3d>"
        COMMENT "Staging the Controller3D pilot runtime and Quick3D plugins"
        VERBATIM
    )
endif()

add_test(NAME controller3d.render COMMAND exosnap_controller3d
    --visual-test "${CMAKE_CURRENT_BINARY_DIR}/render-test.png" --visual-test-size 480x320)
set_tests_properties(controller3d.render PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=windows;QT_QUICK_BACKEND=rhi;QSG_RHI_BACKEND=d3d11;QSG_RHI_PREFER_SOFTWARE_RENDERER=1;QSG_RENDER_LOOP=basic;QT_FORCE_STDERR_LOGGING=1"
    TIMEOUT 30
    EXOSNAP_BUILD_TARGET exosnap_controller3d)
exosnap_set_test_phase(controller3d.render gpu)
foreach(mode IN ITEMS normal ghost)
    add_test(NAME controller3d.depth.${mode} COMMAND exosnap_controller3d
        --visual-test "${CMAKE_CURRENT_BINARY_DIR}/depth-${mode}.png" --visual-test-size 320x214)
    set_tests_properties(controller3d.depth.${mode} PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=windows;QT_QUICK_BACKEND=rhi;QSG_RHI_BACKEND=d3d11;QSG_RHI_PREFER_SOFTWARE_RENDERER=1;QSG_RENDER_LOOP=basic;QT_FORCE_STDERR_LOGGING=1;EXOSNAP_VISUAL_CONTROLLER3D=${mode}-depth"
        TIMEOUT 30
        EXOSNAP_BUILD_TARGET exosnap_controller3d)
    exosnap_set_test_phase(controller3d.depth.${mode} gpu)
endforeach()

qt_add_executable(exosnap_controller3d_native NativeRenderProbe.cpp NativeGamepadProducerChecks.cpp
    Controller3DPluginImport.cpp)
qt_add_qml_module(exosnap_controller3d_native
    URI ExoSnap.Controller3DProbe
    OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/native/ExoSnap/Controller3DProbe"
    DEPENDENCIES QtQuick QtQuick3D TARGET exosnap_controller3d_scene
    QML_FILES ../../tests/ControllerDepthProbe.qml
)
target_sources(exosnap_controller3d_native PRIVATE
    ../Quick/GamepadOverlay.cpp ../Quick/GamepadOverlay.h ../Quick/GamepadSprites.cpp ../Quick/GamepadArtwork.cpp
    ${PROJECT_SOURCE_DIR}/libs/engine/src/device_generation.cpp
    ${PROJECT_SOURCE_DIR}/libs/engine/src/gamepad_frame_sampler.cpp
    ${PROJECT_SOURCE_DIR}/libs/engine/src/gpu_compositor.cpp
    ${PROJECT_SOURCE_DIR}/libs/engine/src/visual_scene_runtime.cpp
    ${PROJECT_SOURCE_DIR}/libs/engine/src/visual_gpu_lane.cpp
    ${PROJECT_SOURCE_DIR}/libs/engine/src/gpu_timestamp_profiler.cpp
    ${PROJECT_SOURCE_DIR}/libs/engine/src/preview_shared_texture.cpp)
target_include_directories(exosnap_controller3d_native PRIVATE ../Quick ${PROJECT_SOURCE_DIR}/app
    ${PROJECT_SOURCE_DIR}/libs/engine/include ${PROJECT_SOURCE_DIR}/libs/capability/include)
target_compile_definitions(exosnap_controller3d_native PRIVATE NOMINMAX)
target_link_libraries(exosnap_controller3d_native PRIVATE exosnap_controller3d_sceneplugin Qt6::Quick3D Qt6::Svg Qt6::Xml
    exosnap::gamepad tomlplusplus::tomlplusplus exosnap::warnings d3d11.lib dxgi.lib d3dcompiler.lib runtimeobject.lib)
# The probe deploys a different Qt runtime from the application.
set_target_properties(exosnap_controller3d_native PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/controller3d-native")
add_custom_command(TARGET exosnap_controller3d_native POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:SDL3::SDL3>" "$<TARGET_FILE_DIR:exosnap_controller3d_native>"
    VERBATIM
)
exosnap_stage_asan_runtime(exosnap_controller3d_native)
qt_add_resources(exosnap_controller3d_native "native_mapping"
    PREFIX "/gamepad"
    BASE "${PROJECT_SOURCE_DIR}/app/assets/gamepad"
    FILES ${EXOSNAP_CONTROLLER_3D_ARTWORK}
)
if(WIN32 AND EXOSNAP_WINDEPLOYQT)
    add_custom_command(TARGET exosnap_controller3d_native POST_BUILD
        COMMAND "${EXOSNAP_WINDEPLOYQT}" --no-translations --no-compiler-runtime --skip-plugin-types qmltooling
            --qmldir "${CMAKE_CURRENT_SOURCE_DIR}"
            "$<IF:$<CONFIG:Debug>,--debug,--release>" "$<TARGET_FILE:exosnap_controller3d_native>"
        COMMENT "Staging the native controller render probe runtime"
        VERBATIM
    )
endif()
add_test(NAME controller3d.native.render COMMAND exosnap_controller3d_native
    --warp --output "${CMAKE_CURRENT_BINARY_DIR}/native-evidence")
add_test(NAME controller3d.native.deck COMMAND exosnap_controller3d_native
    --warp --controller-pack steam_deck_full --output "${CMAKE_CURRENT_BINARY_DIR}/native-deck-evidence")
add_test(NAME controller3d.native.pair COMMAND exosnap_controller3d_native
    --warp --controller-pack joycon_pair --output "${CMAKE_CURRENT_BINARY_DIR}/native-pair-evidence")
set_tests_properties(controller3d.native.render controller3d.native.deck controller3d.native.pair PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=windows;QT_QUICK_BACKEND=rhi;QSG_RHI_BACKEND=d3d11;QSG_RENDER_LOOP=basic;QT_FORCE_STDERR_LOGGING=1"
    TIMEOUT 90
    EXOSNAP_BUILD_TARGET exosnap_controller3d_native)
exosnap_set_test_phase(controller3d.native.render gpu)
exosnap_set_test_phase(controller3d.native.deck gpu)
exosnap_set_test_phase(controller3d.native.pair gpu)
