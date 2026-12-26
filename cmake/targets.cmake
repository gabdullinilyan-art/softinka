# ---------------- Cheat DLL ----------------
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/asm")
set(SO2_SOURCES
    app/dllmain.cpp
    core/common.cpp
    core/elf.cpp
    core/scanner.cpp
    core/il2cpp_api.cpp
    game/game_data.cpp
    game/entity_tracker.cpp
    game/entity_finder.cpp
    game/guest_bridge.cpp
    features/aim/silent_bridge.cpp
    features/aim/auto_fire.cpp
    mics/feedback/damage_bridge.cpp
    visuals/visibility/visibility_bridge.cpp
    visuals/chams/chams_bridge.cpp
    mics/cosmetics/skin_bridge.cpp
    mics/cosmetics/glove_bridge.cpp
    game/pool_scan.cpp
    game/hp_array.cpp
    game/world_finder.cpp
    core/memory/bstk_vmm.cpp
    visuals/ui/plutonium_ui.cpp
    visuals/ui/skeet_background.cpp
    visuals/render/renderer.cpp
    visuals/chams/unity_chams.cpp
    visuals/world/sky_color.cpp
    game/nerest_engine.cpp
    mics/feedback/hit_hooks.cpp
    mics/feedback/feedback_bridge.cpp
    features/features.cpp
    mics/feedback/hit_feedback.cpp
    mics/feedback/hitsound_assets.cpp
    mics/movement/bunnyhop.cpp
    features/anti_aim/anti_aim.cpp
    mics/assets/asset_bundles.cpp
    visuals/world/fog_bundles.cpp
    visuals/world/sky_bundles.cpp
    visuals/world/world_lighting.cpp
    visuals/grenades/grenade_prediction.cpp
    mics/cosmetics/local_model.cpp
    mics/cosmetics/knife_bundle.cpp
)
if(MSVC)
    enable_language(ASM_MASM)
    # MASM требует копию с уникальным именем объекта
    configure_file(core/sysv_msvc.asm "${CMAKE_BINARY_DIR}/asm/sysv_shim.asm" COPYONLY)
    list(APPEND SO2_SOURCES "${CMAKE_BINARY_DIR}/asm/sysv_shim.asm")
    set_source_files_properties("${CMAKE_BINARY_DIR}/asm/sysv_shim.asm" PROPERTIES LANGUAGE ASM_MASM)
else()
    list(APPEND SO2_SOURCES core/sysv_gnu.S)
endif()

add_library(so2_cheat SHARED ${SO2_SOURCES})
target_compile_definitions(so2_cheat PRIVATE SO2_DX_BACKEND=1 WIN32_LEAN_AND_MEAN NOMINMAX
                                             UNICODE _UNICODE)
target_include_directories(so2_cheat PRIVATE "${PROJECT_SOURCE_DIR}")
if(MSVC)
    target_compile_options(so2_cheat PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/utf-8>)
endif()
target_link_libraries(so2_cheat PRIVATE imgui minhook ws2_32 winmm comdlg32 ole32 windowscodecs)
foreach(bundle IN ITEMS rain model fog sky)
    set(bundle_path "${PROJECT_SOURCE_DIR}/assets/android/${bundle}.bundle")
    if(NOT EXISTS "${bundle_path}")
        message(FATAL_ERROR "Required AssetBundle is missing: ${bundle_path}")
    endif()
    add_custom_command(TARGET so2_cheat POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${bundle_path}" "$<TARGET_FILE_DIR:so2_cheat>/${bundle}.bundle"
        COMMENT "Package ${bundle}.bundle beside the DLL"
        VERBATIM)
endforeach()

if(MSVC)
    target_link_options(so2_cheat PRIVATE /MACHINE:X64 "/MAP:${CMAKE_CURRENT_BINARY_DIR}/so2_v136.map")
else()
    target_link_options(so2_cheat PRIVATE -static -static-libgcc -static-libstdc++)
endif()

# ---------------- Injector ----------------
if(WIN32)
    add_executable(so2_loader WIN32 loader/main.cpp loader/backend.cpp)
    target_link_libraries(so2_loader PRIVATE imgui d3d11 dxgi comdlg32 shell32 ole32 windowscodecs)
    target_compile_definitions(so2_loader PRIVATE UNICODE _UNICODE)
    if(MSVC)
        target_compile_options(so2_loader PRIVATE /utf-8)
    endif()
endif()

add_executable(so2_injector inject/main.cpp)
target_link_libraries(so2_injector PRIVATE advapi32)
if(NOT MSVC)
    target_link_options(so2_injector PRIVATE -static -static-libgcc -static-libstdc++)
endif()
target_compile_definitions(so2_injector PRIVATE WIN32_LEAN_AND_MEAN)


# Standalone input helper; does not link the injected DLL or its memory backend.
add_executable(so2_bunnyhop tools/bunnyhop/main.cpp)
target_link_libraries(so2_bunnyhop PRIVATE user32 winmm)
if(MSVC)
    target_compile_options(so2_bunnyhop PRIVATE /W4 /utf-8)
else()
    target_link_options(so2_bunnyhop PRIVATE -static -static-libgcc -static-libstdc++)
endif()

